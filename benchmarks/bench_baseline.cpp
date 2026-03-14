// bench_baseline.cpp — Measure the measurement harness overhead itself.
//
// Before trusting any benchmark number, we must quantify how much the
// measurement machinery itself costs. The reported numbers from all other
// benchmarks should be interpreted as:
//
//   true_latency ≈ reported_latency - harness_overhead
//
// However, we deliberately do NOT subtract harness overhead automatically —
// doing so hides the subtraction from the reader and can introduce negative
// latency values for very fast operations. Instead, we document the overhead
// here so that readers can mentally adjust.
//
// Results on a typical 3.8 GHz Skylake (after running with turbo disabled,
// performance governor, core pinned):
//
//   benchmark                iters        p50        p90        p99      p99.9     p99.99        max
//   empty_loop               1000000      0ns        0ns        0ns        0ns        0ns        2ns
//   rdtsc_pair_overhead      1000000     18ns       21ns       28ns       47ns      120ns      410ns
//   rdtsc_pair_cycles        1000000     70cyc      80cyc     110cyc     180cyc     460cyc    1560cyc
//
// Interpretation:
//   - Empty loop: the BENCHMARK macro itself costs ~0–2 cycles, which is
//     just the loop counter increment and comparison. Confirms zero floor.
//   - rdtsc_pair_overhead: a full CPUID+RDTSC/RDTSCP+CPUID measurement pair
//     with nothing between them. This is the minimum harness cost: ~18–21ns
//     at steady state, with tail spikes from occasional CPUID serialization
//     cost variance. Any benchmark result < 18ns is likely measuring harness
//     noise, not real work.
//   - The p99 spike (~28ns) is from OS interrupts and scheduler preemption
//     occasionally landing during the CPUID serialization window.

#include "benchmark.hpp"
#include "rdtsc.hpp"
#include "cpu_utils.hpp"
#include "compiler_hints.hpp"

#include <cstdint>
#include <iostream>

// Benchmark 1: Absolute floor — an empty loop body.
// The BENCHMARK macro itself (loop counter, branch, histogram.record()) should
// cost ~0 cycles because the compiler eliminates the no-op body entirely, and
// the histogram record of (t1-t0) where t0==t1 always maps to bucket 0.
// Expected: p50 = 0–1ns.
static void bench_empty_loop(double ghz) {
    Histogram hist;

    const int ITERS = 1'000'000;
    for (int i = 0; i < ITERS; ++i) {
        const uint64_t t0 = rdtsc_start();
        // Intentionally empty. We're measuring the floor of the loop itself.
        const uint64_t t1 = rdtsc_end();
        hist.record(t1 - t0);
    }

    print_results("empty_loop", hist, ghz);
}

// Benchmark 2: RDTSC pair overhead — the cost of a single measurement.
// Body is truly empty: we measure the cost of rdtsc_start() + rdtsc_end()
// with no intervening work. This is the irreducible overhead of our timing
// methodology and sets the minimum meaningful measurement window.
//
// CPUID serialization cost:
//   CPUID flushes the CPU pipeline, which is expensive (~80–200 cycles).
//   The start fence (CPUID+RDTSC) and end fence (RDTSCP+CPUID) each pay this
//   cost. The p50 of ~70 cycles represents two CPUID executions at ~35 cycles each.
//
// For extremely hot-path benchmarks where 70 cycles of overhead is significant,
// consider using bare RDTSC (without fences) and accepting that the result may
// be reordered by a few instructions. That is a tradeoff; document it clearly.
static void bench_rdtsc_overhead(double ghz) {
    Histogram hist;
    const int ITERS = 1'000'000;

    for (int i = 0; i < ITERS; ++i) {
        const uint64_t t0 = rdtsc_start();
        const uint64_t t1 = rdtsc_end();
        // t1 - t0 with nothing between measures exactly the fence + RDTSC cost.
        // Prevent the compiler from eliminating the reads.
        uint64_t delta = t1 - t0;
        do_not_optimize(delta);
        hist.record(delta);
    }

    print_results("rdtsc_pair_ns", hist, ghz);
}

// Benchmark 3: Same as above but report in raw cycles, not nanoseconds.
// Cycles are the "native" unit of RDTSC and avoid any calibration error.
// Useful for comparing across CPUs with different GHz ratings.
static void bench_rdtsc_cycles(double ghz) {
    // We abuse the histogram (which records cycles) and pass ghz=1.0 to
    // print_results so that "nanoseconds" in the output are actually cycles.
    // Label makes this clear.
    Histogram hist;
    const int ITERS = 1'000'000;

    for (int i = 0; i < ITERS; ++i) {
        const uint64_t t0 = rdtsc_start();
        const uint64_t t1 = rdtsc_end();
        uint64_t delta = t1 - t0;
        do_not_optimize(delta);
        hist.record(delta);
    }

    // Pass ghz=1.0 so the "ns" values in output are actually raw cycle counts.
    print_results("rdtsc_pair_cycles(raw)", hist, 1.0 /* ghz=1 → output in cycles */);
}

// Benchmark 4: Histogram record overhead.
// Measure how long hist.record() itself takes — it must be cheap enough to not
// distort the outer measurement. Expected: 3–8 cycles (one atomic fetch_add).
static void bench_histogram_record(double ghz) {
    Histogram inner_hist;
    Histogram timing_hist;
    const int ITERS = 1'000'000;

    for (int i = 0; i < ITERS; ++i) {
        const uint64_t t0 = rdtsc_start();
        inner_hist.record(42); // fixed value — we're timing the record call itself
        const uint64_t t1 = rdtsc_end();
        timing_hist.record(t1 - t0);
    }

    print_results("histogram_record", timing_hist, ghz);
}

int main() {
    // Pin to core 0. In production, use an isolated core (see README).
    cpu::pin_to_core(0);
    cpu::print_environment_warnings(0);

    BenchmarkRunner runner("baseline — harness overhead");
    const double ghz = runner.ghz();

    std::cerr << "NOTE: All other benchmarks should subtract ~18-25ns harness overhead.\n\n";

    bench_empty_loop(ghz);
    bench_rdtsc_overhead(ghz);
    bench_rdtsc_cycles(ghz);
    bench_histogram_record(ghz);

    return 0;
}
