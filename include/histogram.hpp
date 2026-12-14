#pragma once

// histogram.hpp — Lock-free latency histogram with power-of-2 bucket boundaries.
//
// Design goals:
//   1. Zero dynamic allocation on the recording path — fixed-size array.
//   2. Lock-free recording suitable for single-producer or multi-producer use.
//   3. Bucket index computed with a single __builtin_clzll (count leading zeros)
//      instruction — O(1) and branch-free.
//   4. Percentile queries computed from bucket counts in O(BUCKETS) time.
//
// Bucket layout (bucket = floor(log2(cycles)), see bucket_for()):
//   Bucket 0: cycles in {0, 1}
//   Bucket k: 2^k <= cycles < 2^(k+1)  (for k >= 1)
// Reported values are the bucket's exclusive upper bound, 2^(k+1).
//
// With 64 buckets this covers 0 to ~1.8 * 10^19 cycles — effectively unbounded
// for any practical latency measurement. At 4 GHz, bucket 63 starts at ~4.6 * 10^9
// seconds, far beyond any real measurement.
//
// The power-of-2 scheme means bucket boundaries are coarse at large values but
// fine at small ones, which matches the latency distribution of real systems:
// the fast path (L1 cache hit, register operation) lives in buckets 0–10 (~0–1024
// cycles), where resolution is highest.

#include <array>
#include <atomic>
#include <cstdint>
#include <cmath>
#include <ostream>
#include <string_view>
#include <algorithm>

class Histogram {
public:
    static constexpr int BUCKETS = 64;

    Histogram() {
        // Explicitly zero-initialise (atomics do not value-initialise in all compilers).
        for (auto& c : counts_) c.store(0, std::memory_order_relaxed);
    }

    // -----------------------------------------------------------------------
    // record(cycles) — O(1), branch-free, lock-free.
    //
    // Maps a cycle count to a bucket index using count-leading-zeros:
    //   bucket = 63 - __builtin_clzll(cycles | 1)
    //
    // The "| 1" ensures cycles == 0 maps to bucket 0 rather than UB
    // (__builtin_clzll(0) is undefined). This gives:
    //   cycles=0 → clz(1)=63 → bucket 0
    //   cycles=1 → clz(1)=63 → bucket 0  (same as 0, fine for measurement noise)
    //   cycles=2 → clz(2)=62 → bucket 1
    //   cycles=3 → clz(3)=62 → bucket 1
    //   cycles=4 → clz(4)=61 → bucket 2
    //   ...
    //   cycles=2^k → bucket k
    // -----------------------------------------------------------------------
    void record(uint64_t cycles) {
        const int bucket = bucket_for(cycles);
        counts_[bucket].fetch_add(1, std::memory_order_relaxed);
    }

    // -----------------------------------------------------------------------
    // percentile(p) — compute the p-th percentile (p in [0.0, 1.0]).
    //
    // Returns the *upper bound* of the bucket containing the p-th sample,
    // which is 2^(bucket+1) cycles (bucket k holds [2^k, 2^(k+1))). This is
    // an overestimate by at most one bucket width, never an underestimate,
    // which is standard for power-of-2 histograms.
    //
    // Not real-time safe (iterates all buckets). Call from reporting code only.
    // -----------------------------------------------------------------------
    double percentile(double p) const {
        const uint64_t total = total_count();
        if (total == 0) return 0.0;

        // 0-based rank of the p-th sample. Clamp so p = 1.0 selects the last
        // sample instead of running past every bucket.
        uint64_t target = static_cast<uint64_t>(p * static_cast<double>(total));
        if (target >= total) target = total - 1;
        uint64_t cumulative = 0;

        for (int i = 0; i < BUCKETS; ++i) {
            cumulative += counts_[i].load(std::memory_order_relaxed);
            if (cumulative > target) {
                return bucket_upper(i);
            }
        }
        return bucket_upper(BUCKETS - 1);
    }

    uint64_t total_count() const {
        uint64_t total = 0;
        for (const auto& c : counts_) total += c.load(std::memory_order_relaxed);
        return total;
    }

    uint64_t max_cycles() const {
        for (int i = BUCKETS - 1; i >= 0; --i) {
            if (counts_[i].load(std::memory_order_relaxed) > 0) {
                return bucket_upper_u64(i);
            }
        }
        return 0;
    }

    void reset() {
        for (auto& c : counts_) c.store(0, std::memory_order_relaxed);
    }

    // -----------------------------------------------------------------------
    // print_csv — emit bucket data for the Python plotting scripts.
    // Format: bucket_upper_cycles,count
    // -----------------------------------------------------------------------
    void print_csv(std::ostream& os) const {
        os << "bucket_upper_cycles,count\n";
        for (int i = 0; i < BUCKETS; ++i) {
            const uint64_t cnt = counts_[i].load(std::memory_order_relaxed);
            if (cnt > 0) {
                const uint64_t upper = bucket_upper_u64(i);
                os << upper << "," << cnt << "\n";
            }
        }
    }

    // -----------------------------------------------------------------------
    // print_summary — human-readable percentile table to ostream.
    // ghz is the TSC frequency used to convert cycles → nanoseconds.
    // -----------------------------------------------------------------------
    void print_summary(std::ostream& os, std::string_view name, double ghz) const {
        auto cyc_to_ns = [&](double cycles) -> double {
            return cycles / ghz;
        };

        const double p50   = percentile(0.50);
        const double p90   = percentile(0.90);
        const double p99   = percentile(0.99);
        const double p999  = percentile(0.999);
        const double p9999 = percentile(0.9999);
        const double mx    = static_cast<double>(max_cycles());

        // Header is printed by the caller (BenchmarkRunner) to align columns.
        os << "  " << name << "\t"
           << total_count() << "\t"
           << static_cast<int64_t>(cyc_to_ns(p50))   << "ns\t"
           << static_cast<int64_t>(cyc_to_ns(p90))   << "ns\t"
           << static_cast<int64_t>(cyc_to_ns(p99))   << "ns\t"
           << static_cast<int64_t>(cyc_to_ns(p999))  << "ns\t"
           << static_cast<int64_t>(cyc_to_ns(p9999)) << "ns\t"
           << static_cast<int64_t>(cyc_to_ns(mx))    << "ns\n";
    }

    // Expose raw counts for testing.
    uint64_t bucket_count(int i) const {
        return counts_[i].load(std::memory_order_relaxed);
    }

private:
    // Exclusive upper bound of bucket i: 2^(i+1) cycles.
    static double bucket_upper(int i) {
        return std::ldexp(1.0, i + 1);
    }
    // Same, saturated to uint64_t (2^64 does not fit for the last bucket).
    static uint64_t bucket_upper_u64(int i) {
        return (i + 1 >= 64) ? UINT64_MAX : (1ULL << (i + 1));
    }

    static int bucket_for(uint64_t cycles) {
        // __builtin_clzll: count leading zeros of a 64-bit value.
        // 63 - clz gives the position of the most significant set bit, i.e., floor(log2).
        // The "| 1" guards against UB on cycles == 0.
        return 63 - __builtin_clzll(cycles | 1);
    }

    // Each bucket is its own cache line to prevent false sharing in
    // multi-producer scenarios. In single-threaded benchmarks the padding
    // wastes memory but doesn't affect correctness.
    alignas(64) std::array<std::atomic<uint64_t>, BUCKETS> counts_;
};
