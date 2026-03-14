#pragma once

// benchmark.hpp — BENCHMARK macro and BenchmarkRunner class.
//
// The BENCHMARK macro provides a concise, consistent interface for writing
// latency benchmarks. It handles:
//   - Warmup iterations (discarded, not recorded) to fill caches and branch
//     predictor state before measurement begins.
//   - The measurement loop with user-supplied body.
//   - Histogram recording and result printing.
//
// BenchmarkRunner collects multiple named benchmarks and prints a formatted
// summary table to stderr and CSV to stdout.

#include "rdtsc.hpp"
#include "histogram.hpp"
#include "compiler_hints.hpp"

#include <string>
#include <string_view>
#include <vector>
#include <iostream>
#include <iomanip>
#include <ostream>
#include <functional>

// ---------------------------------------------------------------------------
// print_results — format and emit a single benchmark result row.
// Called by BENCHMARK macro after the measurement loop completes.
// Human-readable table → stderr; CSV → stdout.
// ---------------------------------------------------------------------------
inline void print_results(std::string_view name, const Histogram& hist, double ghz,
                           std::ostream& human_os = std::cerr,
                           std::ostream& csv_os   = std::cout)
{
    auto to_ns = [&](double cyc) -> int64_t {
        return static_cast<int64_t>(cyc / ghz);
    };

    const double p50   = hist.percentile(0.50);
    const double p90   = hist.percentile(0.90);
    const double p99   = hist.percentile(0.99);
    const double p999  = hist.percentile(0.999);
    const double p9999 = hist.percentile(0.9999);
    const double mx    = static_cast<double>(hist.max_cycles());

    // Human-readable row (stderr).
    human_os << std::left  << std::setw(24) << name
             << std::right << std::setw(10) << hist.total_count()
             << std::setw(9)  << to_ns(p50)   << "ns"
             << std::setw(9)  << to_ns(p90)   << "ns"
             << std::setw(9)  << to_ns(p99)   << "ns"
             << std::setw(9)  << to_ns(p999)  << "ns"
             << std::setw(9)  << to_ns(p9999) << "ns"
             << std::setw(9)  << to_ns(mx)    << "ns"
             << "\n";

    // CSV row (stdout) — machine-readable for compare_runs.py and plot_histogram.py.
    csv_os << name << ","
           << hist.total_count() << ","
           << to_ns(p50)   << ","
           << to_ns(p90)   << ","
           << to_ns(p99)   << ","
           << to_ns(p999)  << ","
           << to_ns(p9999) << ","
           << to_ns(mx)    << "\n";
}

inline void print_results_header(std::ostream& human_os = std::cerr,
                                  std::ostream& csv_os   = std::cout)
{
    human_os << std::left  << std::setw(24) << "benchmark"
             << std::right << std::setw(10) << "iters"
             << std::setw(11) << "p50"
             << std::setw(11) << "p90"
             << std::setw(11) << "p99"
             << std::setw(11) << "p99.9"
             << std::setw(11) << "p99.99"
             << std::setw(11) << "max"
             << "\n"
             << std::string(97, '-') << "\n";

    csv_os << "benchmark,iters,p50_ns,p90_ns,p99_ns,p999_ns,p9999_ns,max_ns\n";
}

// ---------------------------------------------------------------------------
// BENCHMARK(name, warmup_iters, measure_iters, body)
//
// Usage:
//   BENCHMARK("order_add", 10'000, 1'000'000, {
//       auto t0 = rdtsc_start();
//       book.add(order);
//       auto t1 = rdtsc_end();
//       hist.record(t1 - t0);
//   });
//
// `hist` is available inside `body` — it is declared by the macro.
// `_warmup_i` and `_i` are the loop variables (prefixed to avoid shadowing).
//
// Warmup rationale: the first N iterations suffer cold cache misses and
// branch predictor misses that are not representative of steady-state
// performance. We run the body N times without recording, then measure.
// 1,000–10,000 warmup iterations is sufficient for most benchmarks.
// ---------------------------------------------------------------------------
#define BENCHMARK(name, warmup_iters, measure_iters, body)      \
    do {                                                          \
        Histogram hist;                                           \
        /* Warmup: run without recording to warm caches and BTB. */ \
        for (int _warmup_i = 0; _warmup_i < (warmup_iters); ++_warmup_i) { \
            body                                                  \
        }                                                         \
        hist.reset(); /* clear any accidental records during warmup */ \
        /* Measurement loop. */                                   \
        for (int _i = 0; _i < (measure_iters); ++_i) {           \
            body                                                  \
        }                                                         \
        print_results((name), hist, tsc_ghz());                   \
    } while(0)

// ---------------------------------------------------------------------------
// BenchmarkRunner — RAII wrapper that prints the header on construction and
// a footer/separator on destruction. Use one per benchmark binary:
//
//   int main() {
//       BenchmarkRunner runner("bench_memory");
//       // ... BENCHMARK calls ...
//   }
// ---------------------------------------------------------------------------
class BenchmarkRunner {
public:
    explicit BenchmarkRunner(std::string_view suite_name,
                             std::ostream& human_os = std::cerr,
                             std::ostream& csv_os   = std::cout)
        : human_os_(human_os), csv_os_(csv_os)
    {
        human_os_ << "\n=== " << suite_name << " ===\n\n";
        print_results_header(human_os_, csv_os_);
        ghz_ = tsc_ghz();
        human_os_ << "  TSC frequency: " << ghz_ << " GHz\n\n";
    }

    ~BenchmarkRunner() {
        human_os_ << std::string(97, '=') << "\n\n";
    }

    double ghz() const { return ghz_; }

private:
    std::ostream& human_os_;
    std::ostream& csv_os_;
    double ghz_;
};
