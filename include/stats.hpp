#pragma once

// stats.hpp — Percentile computation utilities for raw sample vectors.
//
// The Histogram class is the primary tool for recording latency during a
// benchmark run (O(1) record, no allocation). This module provides exact
// percentile computation over a collected vector of raw cycle counts —
// useful for small sample sets where exact answers matter (unit tests,
// calibration checks, harness-overhead measurement).
//
// For large production benchmarks use Histogram::percentile(), which trades
// a small amount of precision (due to bucket width) for O(1) recording.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>
#include <numeric>
#include <cassert>
#include <ostream>
#include <string_view>

namespace stats {

// ---------------------------------------------------------------------------
// percentile(samples, p)
// Returns the p-th percentile of `samples` using the "nearest rank" method.
// `samples` need not be sorted — this function sorts a copy internally.
// p in [0.0, 1.0]. p=0.99 → p99, p=0.999 → p99.9, etc.
// ---------------------------------------------------------------------------
inline double percentile(std::vector<uint64_t> samples, double p) {
    assert(!samples.empty());
    assert(p >= 0.0 && p <= 1.0);
    std::sort(samples.begin(), samples.end());
    if (p == 0.0) return static_cast<double>(samples.front());
    if (p == 1.0) return static_cast<double>(samples.back());
    // Nearest rank: the smallest sample with at least p * n samples at or
    // below it, i.e. rank ceil(p * n) (1-based). The small epsilon keeps
    // exact products such as 0.7 * 10 = 7.000000000000001 from rounding up.
    // (floor(p * (n - 1)) undershoots the tail: p99.99 of 1000 samples
    // returned the 999th value instead of the maximum.)
    const double n = static_cast<double>(samples.size());
    const double rank = std::ceil(p * n - 1e-9);
    std::size_t idx = rank < 1.0 ? 0 : static_cast<std::size_t>(rank) - 1;
    if (idx >= samples.size()) idx = samples.size() - 1;
    return static_cast<double>(samples[idx]);
}

// ---------------------------------------------------------------------------
// mean(samples) — arithmetic mean of a cycle sample set.
// Reported alongside percentiles for completeness, but never cited as the
// primary latency metric: in heavy-tailed distributions (which latency always
// is) the mean is dominated by rare outliers and gives a misleading picture
// of the common-case cost.
// ---------------------------------------------------------------------------
inline double mean(const std::vector<uint64_t>& samples) {
    if (samples.empty()) return 0.0;
    const double sum = static_cast<double>(
        std::accumulate(samples.begin(), samples.end(), uint64_t{0})
    );
    return sum / static_cast<double>(samples.size());
}

// ---------------------------------------------------------------------------
// stddev(samples) — population standard deviation.
// ---------------------------------------------------------------------------
inline double stddev(const std::vector<uint64_t>& samples) {
    if (samples.size() < 2) return 0.0;
    const double m = mean(samples);
    double sq_sum = 0.0;
    for (uint64_t v : samples) {
        const double diff = static_cast<double>(v) - m;
        sq_sum += diff * diff;
    }
    return std::sqrt(sq_sum / static_cast<double>(samples.size()));
}

// ---------------------------------------------------------------------------
// Summary — a bag of the key percentiles extracted from a sample set.
// Makes it easy to pass results between functions and format output.
// ---------------------------------------------------------------------------
struct Summary {
    double p50;
    double p90;
    double p99;
    double p999;
    double p9999;
    double max;
    double mean_val;
    std::size_t count;

    static Summary from_samples(std::vector<uint64_t> samples) {
        Summary s{};
        s.count     = samples.size();
        s.mean_val  = mean(samples);
        s.p50       = percentile(samples, 0.50);
        s.p90       = percentile(samples, 0.90);
        s.p99       = percentile(samples, 0.99);
        s.p999      = percentile(samples, 0.999);
        s.p9999     = percentile(samples, 0.9999);
        s.max       = static_cast<double>(*std::max_element(samples.begin(), samples.end()));
        return s;
    }

    // Print as nanoseconds given TSC frequency (GHz).
    void print_ns(std::ostream& os, std::string_view label, double ghz) const {
        auto to_ns = [&](double cyc) { return static_cast<int64_t>(cyc / ghz); };
        os << "  " << label
           << "  count=" << count
           << "  p50=" << to_ns(p50)   << "ns"
           << "  p90=" << to_ns(p90)   << "ns"
           << "  p99=" << to_ns(p99)   << "ns"
           << "  p99.9=" << to_ns(p999)  << "ns"
           << "  p99.99=" << to_ns(p9999) << "ns"
           << "  max=" << to_ns(max)    << "ns"
           << "\n";
    }
};

} // namespace stats
