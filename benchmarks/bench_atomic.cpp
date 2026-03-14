// bench_atomic.cpp — Atomic operation latency: load, store, CAS, and false sharing.
//
// In a multi-threaded trading system, atomic operations appear at:
//   - Lock-free order queues (SPSC, MPSC ring buffers)
//   - Shared sequence numbers / order IDs
//   - Statistics counters (order count, fill count)
//   - The histogram recorder in this very harness
//
// Understanding atomic costs is critical for designing the boundary between
// the lock-free fast path and the mutex-protected slow path.
//
// Key concepts demonstrated:
//
//   1. Uncontended atomics are cheap:
//      - atomic load (relaxed):  ~1–3 cycles (same as regular load from L1)
//      - atomic store (relaxed): ~1–3 cycles
//      - atomic CAS (success):   ~5–10 cycles (lock xchg or cmpxchg)
//
//   2. Contended CAS is expensive:
//      - Two threads hammering the same cache line generate a MESIF
//        protocol storm. The cache line bounces between cores at ~100–200
//        cycles per bounce (L3 → L2 → L1 on each core alternately).
//
//   3. False sharing:
//      - Two independent counters placed on the same cache line cause
//        "false sharing" — they appear contended to the cache coherency
//        protocol even though logically they are independent.
//      - Solution: pad each hot counter to its own cache line (64 bytes).
//
// Expected results (2-core contention, Skylake):
//   atomic_load_relaxed:      p50 ≈  1ns  (L1 cache hit, no coherency traffic)
//   atomic_store_relaxed:     p50 ≈  2ns  (write to L1, evict on next read)
//   atomic_cas_uncontended:   p50 ≈  3ns  (lock-free read-modify-write, single thread)
//   atomic_cas_contended:     p50 ≈ 80ns  (cache line bounces between 2 cores)
//   false_sharing_2counter:   p50 ≈ 60ns  (independent counters, same cache line)
//   true_independence:        p50 ≈  2ns  (independent counters, separate cache lines)

#include "benchmark.hpp"
#include "rdtsc.hpp"
#include "cpu_utils.hpp"
#include "compiler_hints.hpp"

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>
#include <iostream>
#include <memory>

static constexpr int WARMUP  =   50'000;
static constexpr int MEASURE = 1'000'000;

// ---------------------------------------------------------------------------
// Benchmark 1: Uncontended atomic load (relaxed ordering)
// relaxed = no synchronization guarantee, just atomicity.
// On x86, relaxed load compiles to a plain MOV — same cost as non-atomic.
// ---------------------------------------------------------------------------
static void bench_atomic_load_relaxed(double ghz) {
    std::atomic<uint64_t> val{42};
    volatile uint64_t sink = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        sink ^= val.load(std::memory_order_relaxed);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        const uint64_t v = val.load(std::memory_order_relaxed);
        const uint64_t t1 = rdtsc_end();
        sink ^= v;
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("atomic_load(relaxed)", hist, ghz);
}

// ---------------------------------------------------------------------------
// Benchmark 2: Uncontended atomic load (seq_cst ordering)
// seq_cst on x86 = MOV + implicit MFENCE for stores (loads are same as relaxed).
// On ARM, this would generate a LDAR instruction (expensive). On x86, seq_cst
// loads are the same as relaxed loads in hardware — the difference is only
// for stores and is a software guarantee.
// ---------------------------------------------------------------------------
static void bench_atomic_load_seqcst(double ghz) {
    std::atomic<uint64_t> val{42};
    volatile uint64_t sink = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        sink ^= val.load(std::memory_order_seq_cst);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        const uint64_t v = val.load(std::memory_order_seq_cst);
        const uint64_t t1 = rdtsc_end();
        sink ^= v;
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("atomic_load(seq_cst)", hist, ghz);
}

// ---------------------------------------------------------------------------
// Benchmark 3: Uncontended atomic store (relaxed)
// ---------------------------------------------------------------------------
static void bench_atomic_store_relaxed(double ghz) {
    std::atomic<uint64_t> val{0};
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        val.store(static_cast<uint64_t>(i), std::memory_order_relaxed);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        val.store(static_cast<uint64_t>(i), std::memory_order_relaxed);
        const uint64_t t1 = rdtsc_end();
        hist.record(t1 - t0);
    }
    // Read val at end to prevent the stores being optimised away.
    volatile uint64_t sink = val.load();
    do_not_optimize(sink);
    print_results("atomic_store(relaxed)", hist, ghz);
}

// ---------------------------------------------------------------------------
// Benchmark 4: Uncontended CAS (success path, single thread)
// CAS = compare_exchange_strong. On x86 this compiles to LOCK CMPXCHG.
// Uncontended LOCK CMPXCHG costs ~5–15 cycles (cache line exclusive ownership,
// no contention for the lock prefix).
// ---------------------------------------------------------------------------
static void bench_atomic_cas_uncontended(double ghz) {
    std::atomic<uint64_t> val{0};
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        uint64_t expected = val.load(std::memory_order_relaxed);
        val.compare_exchange_strong(expected, expected + 1, std::memory_order_release);
    }

    for (int i = 0; i < MEASURE; ++i) {
        uint64_t expected = val.load(std::memory_order_relaxed);
        const uint64_t t0 = rdtsc_start();
        val.compare_exchange_strong(expected, expected + 1, std::memory_order_release);
        const uint64_t t1 = rdtsc_end();
        hist.record(t1 - t0);
    }
    print_results("atomic_cas(uncontended)", hist, ghz);
}

// ---------------------------------------------------------------------------
// Benchmark 5: Contended CAS (2 threads, same cache line)
// A second thread continuously increments the same atomic, causing the cache
// line to bounce between the two cores' L1 caches. Each CAS attempt on
// the measuring thread either succeeds (cache line in M state, cheap) or
// fails because the other thread modified it first (cache line invalidated,
// must fetch from peer's L1 → expensive, 100–200 cycles).
//
// This models lock-free queue contention in producer/consumer scenarios.
// ---------------------------------------------------------------------------
static void bench_atomic_cas_contended(double ghz) {
    // Use heap allocation with explicit placement to control cache layout.
    alignas(64) std::atomic<uint64_t> shared_val{0};
    std::atomic<bool> stop_contender{false};
    Histogram hist;

    // Contender thread: hammers the same atomic with fetch_add.
    std::thread contender([&]() {
        cpu::pin_to_core(1); // pin contender to core 1
        while (!stop_contender.load(std::memory_order_relaxed)) {
            shared_val.fetch_add(1, std::memory_order_relaxed);
        }
    });

    // Warmup with contender running.
    for (int i = 0; i < WARMUP; ++i) {
        uint64_t expected = shared_val.load(std::memory_order_relaxed);
        shared_val.compare_exchange_strong(expected, expected + 1);
    }

    // Measurement.
    for (int i = 0; i < MEASURE; ++i) {
        uint64_t expected = shared_val.load(std::memory_order_relaxed);
        const uint64_t t0 = rdtsc_start();
        shared_val.compare_exchange_strong(expected, expected + 1);
        const uint64_t t1 = rdtsc_end();
        hist.record(t1 - t0);
    }

    stop_contender.store(true, std::memory_order_relaxed);
    contender.join();
    print_results("atomic_cas(contended,2thr)", hist, ghz);
}

// ---------------------------------------------------------------------------
// Benchmark 6: False sharing — two logically independent counters on one cache line.
// Thread A increments counter_a; Thread B increments counter_b.
// They are independent logically, but share a cache line → coherency traffic.
// The measuring thread (A) sees the same latency as contended CAS even though
// there is no logical conflict.
// ---------------------------------------------------------------------------
struct FalseSharingCounters {
    std::atomic<uint64_t> counter_a{0};
    std::atomic<uint64_t> counter_b{0};
    // Both on the same 64-byte cache line (total 16 bytes, well under 64).
};

struct TrueIndependentCounters {
    alignas(64) std::atomic<uint64_t> counter_a{0};
    alignas(64) std::atomic<uint64_t> counter_b{0};
    // Each on its own 64-byte cache line — no sharing possible.
};

static void bench_false_sharing(double ghz) {
    FalseSharingCounters ctrs;
    std::atomic<bool> stop{false};
    Histogram hist;

    // Thread B hammers counter_b (different variable, same cache line as counter_a).
    std::thread contender([&]() {
        cpu::pin_to_core(1);
        while (!stop.load(std::memory_order_relaxed)) {
            ctrs.counter_b.fetch_add(1, std::memory_order_relaxed);
        }
    });

    for (int i = 0; i < WARMUP; ++i) {
        ctrs.counter_a.fetch_add(1, std::memory_order_relaxed);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        ctrs.counter_a.fetch_add(1, std::memory_order_relaxed);
        const uint64_t t1 = rdtsc_end();
        hist.record(t1 - t0);
    }

    stop.store(true);
    contender.join();
    print_results("false_sharing(same_line)", hist, ghz);
}

static void bench_true_independence(double ghz) {
    TrueIndependentCounters ctrs;
    std::atomic<bool> stop{false};
    Histogram hist;

    std::thread contender([&]() {
        cpu::pin_to_core(1);
        while (!stop.load(std::memory_order_relaxed)) {
            ctrs.counter_b.fetch_add(1, std::memory_order_relaxed);
        }
    });

    for (int i = 0; i < WARMUP; ++i) {
        ctrs.counter_a.fetch_add(1, std::memory_order_relaxed);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        ctrs.counter_a.fetch_add(1, std::memory_order_relaxed);
        const uint64_t t1 = rdtsc_end();
        hist.record(t1 - t0);
    }

    stop.store(true);
    contender.join();
    print_results("true_independence(sep_lines)", hist, ghz);
}

int main() {
    if (cpu::get_cpu_count() < 2) {
        std::cerr << "[WARN] < 2 CPUs available. Contention benchmarks will not be meaningful.\n";
    }

    cpu::pin_to_core(0);
    cpu::print_environment_warnings(0);

    BenchmarkRunner runner("atomics — load/store/CAS/false-sharing");
    const double ghz = runner.ghz();

    bench_atomic_load_relaxed(ghz);
    bench_atomic_load_seqcst(ghz);
    bench_atomic_store_relaxed(ghz);
    bench_atomic_cas_uncontended(ghz);
    bench_atomic_cas_contended(ghz);
    bench_false_sharing(ghz);
    bench_true_independence(ghz);

    std::cerr << "\n  FALSE SHARING LESSON: Align per-thread hot counters to cache lines.\n"
              << "  The difference (false_sharing vs true_independence) is typically 10–30x.\n\n";

    return 0;
}
