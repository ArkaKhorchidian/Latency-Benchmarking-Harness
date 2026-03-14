// bench_branch.cpp — Branch prediction: predictable vs unpredictable branches.
//
// Modern CPUs achieve high throughput by predicting branches and executing
// speculatively down the predicted path. A mispredicted branch requires
// flushing the pipeline and re-fetching from the correct path — typically
// a 15–20 cycle penalty on Skylake-class CPUs.
//
// In HFT order processing, branches appear at:
//   - Order type dispatch (limit / market / IOC / FOK)
//   - Side check (bid / ask)
//   - Price comparison (aggressor vs. resting order)
//   - Quantity fill logic (full vs. partial)
//
// These are all highly predictable (order flow is non-random in short windows),
// so the branch predictor performs well. However, for correctness testing or
// market-making scenarios with random order streams, you must account for
// misprediction overhead.
//
// Expected results (Skylake, 3.8 GHz):
//   predictable_branch:   p50 ≈ 1–2ns   (predictor is correct ~100%)
//   unpredictable_branch: p50 ≈ 5–6ns   (predictor ~50% correct; 15-20 cyc penalty amortised)
//   branchless_cmov:      p50 ≈ 1–2ns   (no branch at all — conditional move)

#include "benchmark.hpp"
#include "rdtsc.hpp"
#include "cpu_utils.hpp"
#include "compiler_hints.hpp"

#include <cstdint>
#include <vector>
#include <random>
#include <iostream>
#include <numeric>

static constexpr int WARMUP  =   50'000;
static constexpr int MEASURE = 1'000'000;

// Generate a vector of `n` random booleans with roughly `true_fraction` true.
static std::vector<bool> make_pattern(int n, double true_fraction, uint64_t seed = 0) {
    std::mt19937 rng(seed);
    std::bernoulli_distribution dist(true_fraction);
    std::vector<bool> v(n);
    for (auto&& b : v) b = dist(rng);
    return v;
}

// ---------------------------------------------------------------------------
// Benchmark: predictable branch (always taken or never taken)
// The branch predictor learns the pattern after a few iterations and predicts
// with ~100% accuracy. The branch itself costs nothing beyond the comparison.
// ---------------------------------------------------------------------------
static void bench_predictable(double ghz) {
    // Pattern: always true. Predictor is 100% accurate within 1–2 iterations.
    const std::vector<bool> pattern = make_pattern(MEASURE + WARMUP, 1.0);
    uint64_t sink = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        if (LIKELY(pattern[i])) sink++;
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        if (LIKELY(pattern[WARMUP + i])) sink++;
        const uint64_t t1 = rdtsc_end();
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("predictable_branch", hist, ghz);
}

// ---------------------------------------------------------------------------
// Benchmark: alternating branch (T/F/T/F/... pattern)
// Alternating is actually well-predicted by modern BPUs (they detect 2-patterns).
// Use this to demonstrate that "predictable" doesn't just mean "always same".
// ---------------------------------------------------------------------------
static void bench_alternating(double ghz) {
    uint64_t sink = 0;
    Histogram hist;

    bool flag = false;
    for (int i = 0; i < WARMUP; ++i) {
        flag = !flag;
        if (flag) sink++;
    }

    flag = false;
    for (int i = 0; i < MEASURE; ++i) {
        flag = !flag;
        const uint64_t t0 = rdtsc_start();
        if (flag) sink++;
        const uint64_t t1 = rdtsc_end();
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("alternating_branch", hist, ghz);
}

// ---------------------------------------------------------------------------
// Benchmark: truly unpredictable branch (uniformly random 50/50)
// The BPU cannot do better than random guessing. Each iteration has a 50%
// chance of a 15–20 cycle pipeline flush. Expected amortised cost: ~8–10 cycles
// over the baseline.
// ---------------------------------------------------------------------------
static void bench_unpredictable(double ghz) {
    // Pre-generate random pattern to avoid measuring the RNG itself.
    const std::vector<bool> pattern = make_pattern(MEASURE + WARMUP, 0.5, /*seed=*/12345);
    uint64_t sink = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        if (pattern[i]) sink++;
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        if (pattern[WARMUP + i]) sink++;
        const uint64_t t1 = rdtsc_end();
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("unpredictable_branch", hist, ghz);
}

// ---------------------------------------------------------------------------
// Benchmark: branchless conditional move (cmov)
// Replace if/else with std::max or the ternary operator — compilers generate
// a CMOV instruction which requires no branch prediction. Eliminates misprediction
// cost entirely at the expense of always executing both paths.
//
// CMOV is not always faster: if one path has a data dependency that stalls the
// pipeline and the branch is well-predicted, a branch can win. But for 50/50
// unpredictable data, CMOV is always faster.
// ---------------------------------------------------------------------------
static void bench_branchless_cmov(double ghz) {
    const std::vector<bool> pattern = make_pattern(MEASURE + WARMUP, 0.5, /*seed=*/12345);
    volatile uint64_t sink = 0;
    Histogram hist;

    uint64_t acc = 0;
    for (int i = 0; i < WARMUP; ++i) {
        // Branchless: compiler generates CMOV for this ternary.
        acc += pattern[i] ? 1ULL : 0ULL;
    }
    sink = acc;

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        // ternary with the same 50/50 pattern as unpredictable_branch above.
        acc += pattern[WARMUP + i] ? 1ULL : 0ULL;
        const uint64_t t1 = rdtsc_end();
        hist.record(t1 - t0);
    }
    do_not_optimize(acc);
    do_not_optimize(sink);
    print_results("branchless_cmov", hist, ghz);
}

// ---------------------------------------------------------------------------
// Benchmark: data-dependent branch on realistic order type data.
// Simulates the order-type dispatch in a matching engine.
// 90% limit orders, 5% market, 5% cancel — realistic HFT distribution.
// Demonstrates that even "random-looking" production data can be well-predicted.
// ---------------------------------------------------------------------------
enum class OrderType : uint8_t { Limit = 0, Market = 1, Cancel = 2 };

static void bench_order_type_dispatch(double ghz) {
    // Generate realistic order type distribution.
    std::vector<OrderType> orders;
    orders.reserve(MEASURE + WARMUP);
    std::mt19937 rng(99);
    std::discrete_distribution<int> dist({90, 5, 5}); // Limit, Market, Cancel
    for (int i = 0; i < MEASURE + WARMUP; ++i) {
        orders.push_back(static_cast<OrderType>(dist(rng)));
    }

    uint64_t limit_count = 0, market_count = 0, cancel_count = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        switch (orders[i]) {
            case OrderType::Limit:  ++limit_count;  break;
            case OrderType::Market: ++market_count; break;
            case OrderType::Cancel: ++cancel_count; break;
        }
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        switch (orders[WARMUP + i]) {
            case OrderType::Limit:  ++limit_count;  break;
            case OrderType::Market: ++market_count; break;
            case OrderType::Cancel: ++cancel_count; break;
        }
        const uint64_t t1 = rdtsc_end();
        hist.record(t1 - t0);
    }
    do_not_optimize(limit_count);
    do_not_optimize(market_count);
    do_not_optimize(cancel_count);
    print_results("order_type_dispatch(90/5/5)", hist, ghz);
}

int main() {
    cpu::pin_to_core(0);
    cpu::print_environment_warnings(0);

    BenchmarkRunner runner("branch prediction — predictable vs unpredictable");
    const double ghz = runner.ghz();

    bench_predictable(ghz);
    bench_alternating(ghz);
    bench_unpredictable(ghz);
    bench_branchless_cmov(ghz);
    bench_order_type_dispatch(ghz);

    std::cerr << "\n  NOTE: unpredictable vs branchless_cmov shows misprediction penalty.\n"
              << "  On 50/50 data, CMOV is typically 3–5x faster than a branch.\n"
              << "  On 90/10 data, the branch predictor wins — CMOV is slower.\n\n";

    return 0;
}
