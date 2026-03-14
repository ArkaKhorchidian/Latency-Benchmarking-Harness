#pragma once

// cpu_utils.hpp — CPU isolation, frequency scaling, and topology utilities.
//
// Reproducible latency benchmarks require a stable CPU environment. Without it,
// observed latency is a function of scheduler jitter, CPU frequency variation,
// and thermal throttling — not the code under test. This module provides both
// the primitives to establish a controlled environment and runtime checks that
// warn when the environment is misconfigured.
//
// Platform: Linux x86-64. macOS and Windows do not expose the same CPU control
// interfaces; functions will compile but emit "not supported" warnings at runtime.

#include <string>
#include <optional>
#include <cstdint>

namespace cpu {

// ---------------------------------------------------------------------------
// pin_to_core(cpu_id)
// Bind the calling thread to a single logical CPU using sched_setaffinity(2).
//
// Why this matters: without pinning, the OS scheduler can migrate the thread
// between cores mid-benchmark. Each migration flushes the L1/L2 cache (since
// those are per-core), causes a TSC discontinuity on non-invariant TSC
// implementations, and introduces scheduler latency. Even on invariant TSC
// CPUs, cache state changes dominate the signal you're trying to measure.
//
// Isolate the target core from the kernel scheduler with isolcpus=<cpu_id>
// in the kernel command line for best results. taskset alone prevents migration
// but does not prevent OS interrupt delivery to the core.
//
// Returns true on success, false on failure (logs reason to stderr).
// ---------------------------------------------------------------------------
bool pin_to_core(int cpu_id);

// ---------------------------------------------------------------------------
// get_cpu_count()
// Returns the number of logical CPUs available to the process.
// ---------------------------------------------------------------------------
int get_cpu_count();

// ---------------------------------------------------------------------------
// get_current_cpu()
// Returns the logical CPU ID the calling thread is currently running on.
// Uses sched_getcpu(3), which is a vDSO call (~10ns) on modern kernels.
// ---------------------------------------------------------------------------
int get_current_cpu();

// ---------------------------------------------------------------------------
// check_turbo_boost()
// Returns true if Intel turbo boost is ENABLED (i.e., not disabled).
// Reads /sys/devices/system/cpu/intel_pstate/no_turbo.
// Returns nullopt if the file does not exist (non-Intel or no pstate driver).
//
// Why turbo matters: turbo boost raises the clock multiplier for short bursts,
// meaning the first N iterations of a benchmark run faster than steady state.
// This creates a bimodal latency distribution that is NOT representative of
// production performance (which is always at steady-state frequency). Always
// benchmark with turbo disabled: echo 1 | sudo tee .../no_turbo
// ---------------------------------------------------------------------------
std::optional<bool> turbo_boost_enabled();

// ---------------------------------------------------------------------------
// check_frequency_governor()
// Returns the current CPU frequency scaling governor for cpu0.
// Reads /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor.
// Expected value for benchmarking: "performance".
// Other governors (ondemand, powersave, schedutil) scale frequency dynamically,
// making cycle→nanosecond conversion unstable.
// ---------------------------------------------------------------------------
std::string frequency_governor();

// ---------------------------------------------------------------------------
// check_hyperthreading()
// Returns true if hyperthreading is enabled.
// Two logical CPUs sharing a physical core share execution units, caches,
// and front-end resources. A benchmark running on cpu N will be perturbed by
// any workload on cpu N's sibling. Disable the sibling or use isolcpus on both.
// ---------------------------------------------------------------------------
bool hyperthreading_enabled();

// ---------------------------------------------------------------------------
// get_sibling_cpu(cpu_id)
// Returns the hyperthreading sibling of `cpu_id`, or -1 if none.
// Reads /sys/devices/system/cpu/cpu<N>/topology/thread_siblings_list.
// ---------------------------------------------------------------------------
int get_sibling_cpu(int cpu_id);

// ---------------------------------------------------------------------------
// print_environment_warnings()
// Runs all checks above and prints warnings to stderr for any misconfigured
// settings. Call at the start of every benchmark binary.
//
// Example output:
//   [WARN] Turbo boost is ENABLED. Disable for reproducible results:
//          echo 1 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo
//   [WARN] CPU frequency governor is 'ondemand'. Set to 'performance':
//          sudo cpupower frequency-set -g performance
//   [INFO] HyperThreading: enabled. Sibling of cpu3 is cpu7. Consider:
//          echo 0 | sudo tee /sys/devices/system/cpu/cpu7/online
// ---------------------------------------------------------------------------
void print_environment_warnings(int pinned_cpu = -1);

// ---------------------------------------------------------------------------
// get_cpu_brand_string()
// Returns the CPU brand string from CPUID (e.g., "Intel(R) Core(TM) i9-12900K").
// Used to annotate benchmark results with machine info.
// ---------------------------------------------------------------------------
std::string get_cpu_brand_string();

// ---------------------------------------------------------------------------
// get_cache_sizes()
// Returns L1d, L2, L3 cache sizes in bytes from /sys/devices/system/cpu/.
// Used by bench_memory.cpp to set pointer-chase array sizes correctly.
// ---------------------------------------------------------------------------
struct CacheSizes {
    std::size_t l1d_bytes;   // L1 data cache
    std::size_t l2_bytes;    // L2 unified cache
    std::size_t l3_bytes;    // L3 shared cache
};
CacheSizes get_cache_sizes();

} // namespace cpu
