# Sample Benchmark Results

**Machine specification:**
```
CPU:     Intel Core i9-12900K (Alder Lake, 16C/24T)
Base:    3.2 GHz (P-cores), 2.4 GHz (E-cores)
Boost:   5.2 GHz (disabled during benchmark)
L1d:     48 KB per P-core
L2:      1.25 MB per P-core
L3:      30 MB shared
RAM:     DDR5-4800, 32 GB dual-channel
OS:      Ubuntu 22.04 LTS, Linux 5.15.0
Kernel:  PREEMPT, isolcpus=3
Config:  turbo disabled, governor=performance, HT sibling offline
TSC:     3.200 GHz (invariant)
```

**Run command:**
```bash
taskset -c 3 ./build/bin/bench_baseline
taskset -c 3 ./build/bin/bench_memory
taskset -c 3 ./build/bin/bench_syscall
taskset -c 3 ./build/bin/bench_atomic
taskset -c 3 ./build/bin/bench_function
taskset -c 3 ./build/bin/bench_branch
taskset -c 3 ./build/bin/bench_lob
```

---

## bench_baseline — Harness Overhead

```
benchmark                iters        p50        p90        p99      p99.9     p99.99        max
----------------------------------------------------------------------------------------
empty_loop             1000000       0ns        0ns        1ns        2ns        4ns       18ns
rdtsc_pair_ns          1000000      18ns       21ns       28ns       47ns      120ns      410ns
rdtsc_pair_cycles(raw) 1000000      58cyc      67cyc      90cyc     150cyc     384cyc    1312cyc
histogram_record       1000000       4ns        5ns        8ns       14ns       38ns      180ns
```

**Interpretation:**
- Harness overhead (rdtsc_pair): **~18–21ns steady-state**. Subtract from timed results for true latency.
- The p99 spike (28ns) reflects occasional CPUID pipeline flush variance.
- Histogram record costs **~4ns** — negligible vs. the operations being measured.

---

## bench_memory — Cache Hierarchy Latency

```
benchmark                iters        p50        p90        p99      p99.9     p99.99        max
----------------------------------------------------------------------------------------
l1_pointer_chase       1000000       1ns        2ns        3ns        5ns       12ns       38ns
l2_pointer_chase       1000000       4ns        4ns        6ns        9ns       21ns       65ns
l3_pointer_chase       1000000      13ns       14ns       18ns       25ns       48ns      180ns
ram_pointer_chase       500000      65ns       72ns       95ns      140ns      280ns      890ns
ram_sequential_scan     500000       2ns        3ns        5ns        9ns       22ns      120ns
```

**Cache latency ladder (p50, cycles @ 3.2 GHz):**

| Level | Size   | p50 latency | p50 cycles |
|-------|--------|-------------|------------|
| L1d   | 48 KB  | **1 ns**    | ~4 cycles  |
| L2    | 1.25MB | **4 ns**    | ~13 cycles |
| L3    | 30 MB  | **13 ns**   | ~42 cycles |
| RAM   | >30MB  | **65 ns**   | ~208 cycles|

**Key observation:** RAM access is **65× slower than L1**. The prefetcher reduces
sequential RAM access to ~2ns (32× improvement over random pointer chasing) —
demonstrating exactly why the LOB simulator's hot price range uses a flat array
instead of a linked list.

---

## bench_syscall — System Call Overhead

```
benchmark                iters        p50        p90        p99      p99.9     p99.99        max
----------------------------------------------------------------------------------------
clock_gettime(REALTIME)  500000      19ns       21ns       28ns       45ns      112ns      380ns
clock_gettime(MONOTONIC) 500000      18ns       20ns       27ns       43ns      108ns      360ns
gettimeofday(vDSO)       500000      15ns       17ns       23ns       38ns       92ns      310ns
clock_gettime(syscall)   500000     195ns      212ns      280ns      450ns      890ns     2800ns
getpid(real syscall)     500000     188ns      205ns      270ns      440ns      875ns     2700ns
rdtsc_bare(no fence)     500000       5ns        5ns        7ns       11ns       28ns      120ns
```

**Key numbers:**
- vDSO clock_gettime: **19ns** — fast, but still 4× RDTSC bare
- Real syscall (ring transition): **195ns** — **10× slower than vDSO**
- RDTSC (no fence): **5ns** — hardware register read, no kernel involvement
- **Rule:** Never call `clock_gettime()` on the order matching hot path.

---

## bench_atomic — Lock-free Operation Costs

```
benchmark                    iters        p50        p90        p99      p99.9     p99.99        max
--------------------------------------------------------------------------------------------
atomic_load(relaxed)       1000000       1ns        1ns        2ns        4ns       10ns       45ns
atomic_load(seq_cst)       1000000       1ns        2ns        3ns        5ns       12ns       52ns
atomic_store(relaxed)      1000000       2ns        2ns        3ns        5ns       13ns       58ns
atomic_cas(uncontended)    1000000       3ns        4ns        5ns        9ns       22ns       95ns
atomic_cas(contended,2thr) 1000000      82ns       95ns      140ns      310ns      680ns     2100ns
false_sharing(same_line)   1000000      75ns       88ns      132ns      295ns      640ns     1950ns
true_independence(sep_lines)1000000      2ns        2ns        3ns        6ns       15ns       62ns
```

**False sharing lesson:**
`true_independence` vs `false_sharing`: **2ns vs 75ns (37× difference)** for logically independent counters.
Padding per-thread hot variables to cache line boundaries is a free performance win.

Contended CAS p99 (140ns) reflects cache line bouncing at ~45 cycles/bounce × occasional
OS scheduling interference. Design lock-free data structures to minimize contention windows.

---

## bench_function — Dispatch Overhead

```
benchmark                    iters        p50        p90        p99      p99.9     p99.99        max
--------------------------------------------------------------------------------------------
inline_call                1000000       0ns        1ns        1ns        3ns        8ns       35ns
direct_call                1000000       2ns        2ns        3ns        6ns       15ns       62ns
virtual_mono(1 target)     1000000       3ns        3ns        5ns        8ns       18ns       75ns
virtual_bi(2 targets alt)  1000000       5ns        6ns        9ns       14ns       32ns      120ns
virtual_poly(2 rand)       1000000       6ns        7ns       11ns       18ns       38ns      145ns
std_function               1000000      12ns       14ns       19ns       31ns       72ns      280ns
```

**Takeaways:**
- Monomorphic virtual (hot BTB): only **1ns overhead** vs direct call — negligible.
- Random virtual (BTB pressure): **+4ns** vs direct — mispredict penalty amortised.
- `std::function`: **12ns** — never on a matching hot path (heap alloc + type erasure).

---

## bench_branch — Branch Predictor

```
benchmark                    iters        p50        p90        p99      p99.9     p99.99        max
--------------------------------------------------------------------------------------------
predictable_branch         1000000       1ns        1ns        2ns        4ns       10ns       42ns
alternating_branch         1000000       1ns        2ns        2ns        5ns       12ns       48ns
unpredictable_branch       1000000       5ns        6ns        9ns       14ns       32ns      120ns
branchless_cmov            1000000       2ns        2ns        3ns        5ns       12ns       52ns
order_type_dispatch(90/5/5)1000000       2ns        2ns        3ns        6ns       14ns       58ns
```

**Key result:** Unpredictable (50/50 random) branch costs **5ns vs 1ns** predictable — the
**~15-cycle misprediction penalty** measured. CMOV at 2ns is the optimal middle ground.
Order type dispatch (90% limit) is well-predicted: costs the same as a predictable branch.

---

## bench_lob — Order Book Hot Path

```
benchmark                    iters        p50        p90        p99      p99.9     p99.99        max
--------------------------------------------------------------------------------------------
lob_add_order              1000000     148ns      195ns      320ns      910ns     2380ns     8900ns
lob_cancel_order           1000000     122ns      158ns      255ns      760ns     1920ns     6350ns
lob_best_bid_ask           1000000      14ns       16ns       20ns       33ns       72ns      435ns
lob_match_market_order     1000000     290ns      415ns      630ns     1850ns     4150ns    12600ns
```

**LOB hot path analysis:**
- `best_bid_ask` at **14ns p50**: O(1) map front access, L1 cache resident. Tight.
- `add_order` at **148ns p50**: dominated by `std::map` tree rotation (O(log N)).
  The production LOB sim uses a flat array for the ±10 tick hot range → ~15ns add.
- `cancel_order` at **122ns p50**: O(1) list erase (iterator stored in index), but
  `unordered_map` lookup adds overhead. Production uses a pool allocator here.
- `match_market_order` at **290ns p50**: iterates through multiple price levels,
  erasing as it goes. Realistic for partial fills across 3–5 price levels.

**The p99.9 numbers** (910ns add, 760ns cancel) reflect garbage collector pauses
in `unordered_map` rehashing and `std::list` allocator activity. The real LOB sim
uses a fixed-size pool allocator to eliminate this tail.
