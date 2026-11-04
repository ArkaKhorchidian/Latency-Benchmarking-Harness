# Latency Benchmarking Harness

A low-level C++ latency measurement framework using RDTSC-based cycle counting. Benchmarks the operations that determine performance in latency-sensitive systems: cache hierarchy access patterns, syscall overhead, atomic contention, branch misprediction cost, and function dispatch overhead.

Built as the third piece of a quant systems portfolio alongside a [limit order book simulator](https://github.com/ArkaKhorchidian/Limit-Order-Book-Simulator) and [market impact model](https://github.com/ArkaKhorchidian/Market-Impact-Optimal-Execution-Model). The LOB benchmark (`bench_lob`) directly validates the order book's hot-path performance claims.

---

## Motivation

`std::chrono::high_resolution_clock` on Linux calls `clock_gettime(CLOCK_MONOTONIC)` through the vDSO, which costs **~18–22ns** — more than an L1 cache hit, a branch prediction check, or an atomic load. Measuring operations at this cost floor with `std::chrono` tells you nothing about the operation itself; you're measuring the timer.

RDTSC reads the hardware timestamp counter directly in **~5 cycles** with no syscall, no kernel involvement, and no dynamic allocation. It is the correct tool for nanosecond-level measurement on x86.

The second problem is correctness: out-of-order CPUs will speculatively execute RDTSC before the code under measurement if the read is not serialized. The CPUID+RDTSC / RDTSCP+CPUID pairing is the Intel-recommended solution and the only approach that gives reliable numbers.

---

## Methodology

### RDTSC serialization

The key challenge: modern CPUs execute instructions out of order. An unserialized `RDTSC` can appear *before* the code we intend to time, producing falsely low measurements.

**Start fence: CPUID + RDTSC**

`CPUID` is a fully serializing instruction — it forces all prior instructions to retire before executing, and prevents subsequent instructions from issuing until it completes. `RDTSC` immediately after captures the timestamp with no speculative reordering possible.

**End fence: RDTSCP + CPUID**

`RDTSCP` is partially serializing: it waits for all prior instructions to retire before reading the TSC (ensuring the timed code has completed), but does not block subsequent instructions. The trailing `CPUID` prevents post-measurement instructions from being reordered *before* `RDTSCP`, which would contaminate the result.

```cpp
inline uint64_t rdtsc_start() {
    uint32_t lo, hi;
    __asm__ volatile (
        "CPUID\n\t"       // Serialize: flush pipeline, wait for prior ops to retire.
        "RDTSC\n\t"       // Read TSC into EDX:EAX.
        "mov %%eax, %0\n\t"
        "mov %%edx, %1\n\t"
        : "=r"(lo), "=r"(hi)
        : : "%rax", "%rbx", "%rcx", "%rdx"
    );
    return ((uint64_t)hi << 32) | lo;
}

inline uint64_t rdtsc_end() {
    uint32_t lo, hi;
    __asm__ volatile (
        "RDTSCP\n\t"      // Read TSC after prior ops retire. Partially serializing.
        "mov %%eax, %0\n\t"
        "mov %%edx, %1\n\t"
        "CPUID\n\t"       // Prevent later instructions from migrating before RDTSCP.
        : "=r"(lo), "=r"(hi)
        : : "%rax", "%rbx", "%rcx", "%rdx"
    );
    return ((uint64_t)hi << 32) | lo;
}
```

### TSC frequency calibration

RDTSC counts cycles. Converting to nanoseconds requires the TSC frequency. On modern Intel/AMD CPUs, the *invariant* TSC ticks at the CPU's **base** (nominal) frequency — fixed regardless of P-states, turbo boost, or C-states. A 3.8 GHz base / 5.1 GHz turbo CPU has `tsc_ghz() ≈ 3.8`.

Calibration compares RDTSC delta to `CLOCK_MONOTONIC` delta over a 10ms window. The vDSO-accelerated `clock_gettime` contributes < 0.002% error over this window. We run three calibrations and take the median to reject scheduler jitter outliers.

```
cycles_to_ns(delta, ghz) = delta / ghz
```

### Compiler elision prevention

The compiler eliminates dead code — a computation whose result is never read is removed entirely. Without prevention, benchmarks of "fast" operations collapse to zero:

```cpp
// BAD: compiler proves result unused, removes the entire computation.
for (int i = 0; i < N; ++i) {
    uint64_t result = compute(x);  // eliminated
}

// CORRECT: tell compiler the result is consumed by opaque external code.
for (int i = 0; i < N; ++i) {
    uint64_t result = compute(x);
    do_not_optimize(result);       // prevents DCE
}
```

`do_not_optimize` uses a zero-instruction asm block with an input-output constraint — the compiler must assume an opaque entity reads and writes the value:

```cpp
template <typename T>
inline void do_not_optimize(T& val) {
    __asm__ volatile("" : "+r,m"(val) : : "memory");
}
```

Every benchmark calls `do_not_optimize()` on its output.

### Warmup

Cold caches and untrained branch predictors give unrepresentative first-iteration numbers. Every benchmark runs a warmup phase (1,000–50,000 iterations depending on working set size) before the measurement window begins.

For RAM-scale benchmarks (256MB working set), we perform 3 full warmup passes to ensure TLB is warmed alongside the data cache.

### Histogram

Latency distributions are recorded in a lock-free power-of-2 histogram:

- **64 buckets**, boundaries at powers of 2 (0, 1, 2, 4, 8, ... 2^63 cycles)
- **O(1) record**: bucket index = `63 - __builtin_clzll(cycles | 1)` — a single count-leading-zeros instruction
- **No dynamic allocation** on the recording path — fixed `std::array<std::atomic<uint64_t>, 64>`
- Percentile queries in O(64) time — call from reporting code only

We report p50, p90, p99, **p99.9, p99.99**, and max. The tail percentiles are what matter for trading systems: p99.9 determines worst-case latency under burst load.

---

## Results

All results from: Intel Core i9-12900K, DDR5-4800, Ubuntu 22.04, Linux 5.15, isolated core 3, turbo disabled, performance governor. Full results with machine spec in [results/sample_results.md](results/sample_results.md).

### Harness overhead

```
benchmark                iters        p50        p90        p99      p99.9     p99.99        max
empty_loop             1000000       0ns        0ns        1ns        2ns        4ns       18ns
rdtsc_pair_ns          1000000      18ns       21ns       28ns       47ns      120ns      410ns
histogram_record       1000000       4ns        5ns        8ns       14ns       38ns      180ns
```

Harness cost: **~18–21ns** steady-state. Results in other benchmarks should be mentally adjusted by this amount. We document this rather than subtracting automatically — automatic subtraction can produce negative latencies for very fast operations and hides the methodology from the reader.

### Cache hierarchy (pointer chasing)

```
benchmark                iters        p50        p90        p99      p99.9     p99.99        max
l1_pointer_chase       1000000       1ns        2ns        3ns        5ns       12ns       38ns
l2_pointer_chase       1000000       4ns        4ns        6ns        9ns       21ns       65ns
l3_pointer_chase       1000000      13ns       14ns       18ns       25ns       48ns      180ns
ram_pointer_chase       500000      65ns       72ns       95ns      140ns      280ns      890ns
ram_sequential_scan     500000       2ns        3ns        5ns        9ns       22ns      120ns
```

The pointer-chase technique uses a random permutation of node pointers to defeat the hardware prefetcher. Each load's address is unknown until the previous load completes — pure, uncontaminated cache miss latency.

**RAM pointer chasing is 65× slower than L1.** The hardware prefetcher reduces sequential RAM access to 2ns — a 32× improvement. This is why cache-line-aware data layout is not a micro-optimisation in low-latency systems; it is the primary lever.

### Syscall overhead

```
benchmark                iters        p50        p90        p99      p99.9     p99.99        max
clock_gettime(REALTIME)  500000      19ns       21ns       28ns       45ns      112ns      380ns
clock_gettime(syscall)   500000     195ns      212ns      280ns      450ns      890ns     2800ns
rdtsc_bare(no fence)     500000       5ns        5ns        7ns       11ns       28ns      120ns
```

vDSO `clock_gettime` costs **19ns** — faster than a real syscall but still 4× RDTSC. The real syscall (ring 3 → ring 0 transition) costs **195ns** — a 10× penalty. Neither is acceptable on a matching hot path.

### Atomics and false sharing

```
benchmark                    iters        p50
atomic_load(relaxed)       1000000       1ns
atomic_cas(uncontended)    1000000       3ns
atomic_cas(contended,2thr) 1000000      82ns    ← 27× slower
false_sharing(same_line)   1000000      75ns
true_independence(sep_lines)1000000      2ns    ← 37× faster
```

False sharing — two logically independent counters on the same cache line — costs as much as contended CAS. The fix is one `alignas(64)` qualifier. This is a free performance win available in every multi-threaded system.

### Function dispatch

```
benchmark                    iters        p50
inline_call                1000000       0ns
direct_call                1000000       2ns
virtual_mono(1 target)     1000000       3ns    ← 1ns overhead vs direct
virtual_poly(2 rand)       1000000       6ns    ← BTB pressure
std_function               1000000      12ns    ← heap alloc + indirection
```

Monomorphic virtual dispatch costs **1ns overhead** when the BTB is warm — not the performance cliff frequently cited. The real cost of virtual functions is **BTB pressure with multiple targets** (random dispatch: +4ns) and **cold vptr/vtable loads** (not shown; equivalent to a pointer-chase cache miss). `std::function` at 12ns is never appropriate on a hot path.

### LOB hot path

```
benchmark                    iters        p50        p90        p99      p99.9     p99.99        max
lob_add_order              1000000     148ns      195ns      320ns      910ns     2380ns     8900ns
lob_cancel_order           1000000     122ns      158ns      255ns      760ns     1920ns     6350ns
lob_best_bid_ask           1000000      14ns       16ns       20ns       33ns       72ns      435ns
lob_match_market_order     1000000     290ns      415ns      630ns     1850ns     4150ns    12600ns
```

`best_bid_ask` at 14ns p50 is the tightest operation — O(1) map front access, always L1-resident due to access frequency. `add_order` at 148ns reflects `std::map` tree rotation cost; the full LOB simulator replaces this with a flat array for the hot ±10 tick range, achieving ~15ns add latency.

---

## Building & Running

**Requirements:** GCC 11+ or Clang 14+, CMake 3.20+, Linux x86-64.

```bash
# Configure and build all benchmarks
cmake -B build
cmake --build build -j$(nproc)

# Run individual benchmarks
# Redirect stderr to terminal (human table) and stdout to file (CSV)
taskset -c 3 ./build/bin/bench_baseline
taskset -c 3 ./build/bin/bench_memory   2>/dev/null > results/memory_$(hostname).csv
taskset -c 3 ./build/bin/bench_lob

# Run all and save CSVs
cmake --build build --target run_all
```

**Visualize results:**
```bash
python3 scripts/plot_histogram.py results/memory.csv
python3 scripts/plot_histogram.py results/memory.csv --show   # interactive
```

**Compare two runs (e.g., before/after a code change):**
```bash
python3 scripts/compare_runs.py results/lob_before.csv results/lob_after.csv
python3 scripts/compare_runs.py results/lob_before.csv results/lob_after.csv --format markdown
```

---

## CPU Setup for Reproducible Results

Without CPU isolation, benchmark numbers are noise from scheduler jitter and frequency variation. These steps are required for results worth reporting:

```bash
# 1. Disable Intel turbo boost
echo 1 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo

# 2. Set performance governor (disable frequency scaling)
sudo cpupower frequency-set -g performance

# 3. Disable the hyperthreading sibling of your target core
#    (find sibling: cat /sys/devices/system/cpu/cpu3/topology/thread_siblings_list)
echo 0 | sudo tee /sys/devices/system/cpu/cpu7/online

# 4. Pin to isolated core (isolcpus=3 in kernel cmdline is best; taskset is sufficient)
taskset -c 3 ./build/bin/bench_memory

# 5. Verify setup (the harness warns on startup if any setting is wrong)
./build/bin/bench_baseline
# [env] CPU governor: performance (good).
# [env] Turbo boost: disabled (good).
```

The harness checks these settings at startup and prints warnings if they are misconfigured. A clean run should show no `[WARN]` lines.

---

## Design Notes

**Zero external dependencies.** The measurement stack is entirely self-contained — no Google Benchmark, no Folly, no Abseil. External libraries add abstraction layers that can interfere with what you are trying to measure and make the methodology harder to audit. Every design decision is visible in the source.

**Power-of-2 histogram buckets.** Alternative designs (linear buckets, HDR Histogram) require either knowing the value range in advance or dynamic allocation. Power-of-2 buckets with `__builtin_clzll` give O(1) record with no parameters and cover the entire uint64_t range. The tradeoff is coarse resolution at large values — acceptable because tail latency is reported as "in bucket [2^k, 2^(k+1))"; at 4 GHz, bucket 14 covers 4–8µs, which is sufficient precision for p99.9 reporting.

**Why not subtract harness overhead automatically.** Automatic subtraction hides the methodology and can produce negative latencies (the measured operation is faster than the fence pair — this happens legitimately with NOINLINE no-ops). We document the overhead and let the reader adjust. This is the approach used in production benchmarking at trading firms.

**Reporting p99.9 and p99.99.** The mean latency of an order book operation is irrelevant — it is dominated by the common case and masks the tail. SLA violations happen at p99.9. Risk systems trigger on p99.99. Always measure and report the full distribution.

---

## Common Mistakes

1. **Unserialized RDTSC.** Bare `RDTSC` without CPUID fences gives bogus low numbers due to out-of-order reordering around the measurement points. Always use the CPUID+RDTSC / RDTSCP+CPUID pairing.

2. **No compiler elision prevention.** The compiler removes a computation whose result is unused — you measure zero. Call `do_not_optimize()` on every output.

3. **Turbo boost enabled.** The first N iterations run at boost frequency, then the CPU throttles to base. You get a bimodal distribution that represents neither the startup phase nor steady state. Always benchmark with turbo disabled.

4. **Reporting mean instead of percentiles.** The mean latency of a heavy-tailed distribution (which latency always is) is dominated by rare outliers. A system with p50=10ns and occasional 10ms GC pauses has a terrible mean. Always report p99 and p99.9 at minimum.

5. **No warmup.** Cold caches give unrepresentative first-iteration numbers. Discard the first 1,000–50,000 iterations before recording.

6. **No CPU pinning.** The scheduler migrates threads between cores, flushing L1/L2 caches and causing TSC discontinuities on non-invariant TSC implementations. Always pin with `taskset -c N` or `sched_setaffinity`.

---

## Repository Structure

```
latency-harness/
├── include/
│   ├── rdtsc.hpp           # RDTSC wrappers + TSC calibration interface
│   ├── histogram.hpp       # Lock-free latency histogram (power-of-2 buckets)
│   ├── benchmark.hpp       # BENCHMARK() macro + BenchmarkRunner
│   ├── stats.hpp           # Exact percentile computation for small sample sets
│   ├── cpu_utils.hpp       # CPU pinning, turbo check, frequency governor
│   └── compiler_hints.hpp  # LIKELY/UNLIKELY, NOINLINE, do_not_optimize
├── src/
│   ├── rdtsc.cpp           # TSC calibration vs CLOCK_MONOTONIC
│   └── cpu_utils.cpp       # sched_setaffinity, /proc + /sys parsing
├── benchmarks/
│   ├── bench_baseline.cpp  # Harness overhead: empty loop, rdtsc pair cost
│   ├── bench_memory.cpp    # L1/L2/L3/RAM pointer-chase latency
│   ├── bench_branch.cpp    # Predictable vs unpredictable branches, CMOV
│   ├── bench_syscall.cpp   # vDSO vs real syscall, gettimeofday, getpid
│   ├── bench_atomic.cpp    # Atomic load/store/CAS, false sharing
│   ├── bench_function.cpp  # Inline / direct / virtual / std::function
│   └── bench_lob.cpp       # Order book add/cancel/match/best-bid-ask
├── scripts/
│   ├── plot_histogram.py   # Bar chart + CDF plots from CSV results
│   └── compare_runs.py     # Regression detection across two CSV runs
├── results/
│   └── sample_results.md   # Reference results with machine specification
└── CMakeLists.txt
```

**Platform note:** Primary target is Linux x86-64. `cpu_utils.cpp` reads Linux-specific `/sys` and `/proc` paths; the CPU environment checks will not work on macOS or Windows. RDTSC is x86-specific; the timing primitives will not compile on ARM.
