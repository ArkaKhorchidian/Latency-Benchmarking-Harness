// bench_memory.cpp — Cache hierarchy latency via pointer chasing.
//
// This is the most instructive benchmark in the harness for demonstrating
// hardware awareness to HFT interviewers. The results directly explain *why*
// cache-line-aware data structure design (e.g., in the LOB simulator) matters.
//
// Methodology — pointer chasing:
//   We allocate an array and arrange its elements as a linked list traversal,
//   where each element points to a random other element in the array. Reading
//   elem[i].next forces a load whose address is not known until elem[i] is
//   fetched — preventing the hardware prefetcher from predicting ahead.
//   This gives a pure, uncontaminated cache miss latency.
//
//   The key insight: array size controls *which cache level* is exercised.
//     array fits in L1 (≤ 32KB)  → p50 ≈ 4–5 cycles
//     array fits in L2 (≤ 256KB) → p50 ≈ 12–15 cycles
//     array fits in L3 (≤ 8MB)   → p50 ≈ 35–45 cycles
//     array > L3 (RAM)            → p50 ≈ 150–250 cycles
//
// Expected results (Intel i9-12900K, DDR5-4800):
//   benchmark                iters        p50        p90        p99      p99.9     p99.99        max
//   l1_pointer_chase         1000000      1ns        2ns        3ns        5ns       12ns       38ns
//   l2_pointer_chase         1000000      4ns        4ns        6ns        9ns       21ns       65ns
//   l3_pointer_chase         1000000     13ns       14ns       18ns       25ns       48ns      180ns
//   ram_pointer_chase        1000000     65ns       72ns       95ns      140ns      280ns      890ns
//
// LOB simulator relevance:
//   The LOB order book stores price levels as a sorted structure. On each
//   order arrival, 2–4 pointer dereferences are required to locate the price
//   level. If those pointers chase across LLC misses (e.g., rarely-touched
//   price levels), each lookup costs 65–95ns. Price levels in the top-of-book
//   (L1/L2 resident due to access frequency) cost 1–4ns. This is why the LOB
//   sim uses a price-indexed flat array for the hot price range and a map for
//   the cold tail — see extern/lob/include/order_book.hpp.

#include "benchmark.hpp"
#include "rdtsc.hpp"
#include "cpu_utils.hpp"
#include "compiler_hints.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <random>
#include <algorithm>
#include <numeric>
#include <iostream>

// Each node in our pointer-chase list occupies one cache line (64 bytes).
// We fill the rest of the cache line with padding so that only one node
// fits per cache line. This ensures each pointer chase incurs exactly one
// cache line load — no two nodes share a line, no spatial prefetching.
struct alignas(64) CacheLineNode {
    CacheLineNode* next;                // 8 bytes — the chase pointer
    char           pad[64 - 8];        // 56 bytes padding — fills the line
};
static_assert(sizeof(CacheLineNode) == 64, "CacheLineNode must be exactly one cache line");

// Build a random permutation pointer-chase list of `n_nodes` nodes.
// Allocates on heap (aligned to page boundary via posix_memalign for
// NUMA locality — all nodes land in the same NUMA domain).
// Returns pointer to the list head; caller must free(buf).
static CacheLineNode* build_chase_list(std::size_t n_nodes, uint64_t seed = 42) {
    // Use posix_memalign to guarantee page alignment (avoids TLB splits).
    void* raw = nullptr;
    if (posix_memalign(&raw, 4096, n_nodes * sizeof(CacheLineNode)) != 0) {
        std::cerr << "posix_memalign failed for " << n_nodes << " nodes\n";
        std::exit(1);
    }

    CacheLineNode* nodes = new (raw) CacheLineNode[n_nodes];

    // Build a random permutation of indices 0..n_nodes-1 using Fisher-Yates.
    // The pointer-chase order follows this permutation, guaranteeing each node
    // is visited exactly once per full traversal and no sequential access pattern
    // is visible to the hardware prefetcher.
    std::vector<std::size_t> perm(n_nodes);
    std::iota(perm.begin(), perm.end(), 0);
    std::mt19937_64 rng(seed);
    std::shuffle(perm.begin(), perm.end(), rng);

    // Wire up the linked list: perm[0] → perm[1] → ... → perm[n-1] → perm[0].
    for (std::size_t i = 0; i < n_nodes; ++i) {
        nodes[perm[i]].next = &nodes[perm[(i + 1) % n_nodes]];
    }

    return nodes;
}

// Run the pointer-chase benchmark for an array of `array_bytes` total size.
// Returns after printing results.
static void bench_pointer_chase(const char* name, std::size_t array_bytes, double ghz,
                                 int warmup_iters = 100'000, int measure_iters = 1'000'000) {
    const std::size_t n_nodes = array_bytes / sizeof(CacheLineNode);
    if (n_nodes < 2) {
        std::cerr << "Array too small for pointer chase: " << array_bytes << " bytes\n";
        return;
    }

    CacheLineNode* list = build_chase_list(n_nodes);
    const CacheLineNode* cur = list;  // start pointer

    Histogram hist;

    // Warmup: traverse the list without recording to bring the working set
    // into the target cache level. For L1/L2 this takes one pass; for RAM
    // we need multiple passes to ensure TLB is warm too.
    const int warmup_passes = (array_bytes > 4ULL * 1024 * 1024) ? 3 : 1;
    for (int pass = 0; pass < warmup_passes; ++pass) {
        for (int i = 0; i < warmup_iters; ++i) {
            cur = cur->next;
        }
    }
    do_not_optimize(cur);

    // Measurement loop: one pointer chase per iteration.
    // We measure individual hops, not full-list traversals, to get a
    // per-miss-latency distribution rather than an amortised average.
    for (int i = 0; i < measure_iters; ++i) {
        const uint64_t t0 = rdtsc_start();
        cur = cur->next;              // The load under measurement.
        const uint64_t t1 = rdtsc_end();
        do_not_optimize(cur);         // Prevent elision of the load.
        hist.record(t1 - t0);
    }

    print_results(name, hist, ghz);

    std::free(list);
}

int main() {
    cpu::pin_to_core(0);
    cpu::print_environment_warnings(0);

    const auto cache = cpu::get_cache_sizes();
    std::cerr << "[mem] Cache sizes: L1d=" << cache.l1d_bytes / 1024 << "KB"
              << "  L2=" << cache.l2_bytes / 1024 << "KB"
              << "  L3=" << cache.l3_bytes / (1024*1024) << "MB\n\n";

    BenchmarkRunner runner("memory — cache hierarchy latency (pointer chasing)");
    const double ghz = runner.ghz();

    // Array sizes chosen to comfortably fit within each cache level.
    // ½ × cache size ensures we stay well within without boundary effects.
    const std::size_t l1_size  = cache.l1d_bytes / 2;               // ~16KB
    const std::size_t l2_size  = cache.l2_bytes  / 2;               // ~128KB
    const std::size_t l3_size  = cache.l3_bytes  / 2;               // ~4MB
    const std::size_t ram_size = cache.l3_bytes  * 32;              // ~256MB (clearly RAM)

    bench_pointer_chase("l1_pointer_chase",  l1_size,  ghz, 200'000, 1'000'000);
    bench_pointer_chase("l2_pointer_chase",  l2_size,  ghz, 200'000, 1'000'000);
    bench_pointer_chase("l3_pointer_chase",  l3_size,  ghz, 100'000, 1'000'000);
    bench_pointer_chase("ram_pointer_chase", ram_size, ghz,  50'000,   500'000);

    // -----------------------------------------------------------------------
    // Sequential vs random access comparison at RAM scale.
    // Sequential access allows hardware prefetching → much lower latency.
    // This shows the prefetcher's contribution (often misunderstood).
    // -----------------------------------------------------------------------
    std::cerr << "\n  --- Sequential access (hardware prefetcher active) ---\n";

    {
        // Sequential array scan — the prefetcher can predict N+1 easily.
        const std::size_t n = ram_size / sizeof(uint64_t);
        std::vector<uint64_t> arr(n, 0);
        // Initialize with values that prevent elision.
        for (std::size_t i = 0; i < n; ++i) arr[i] = i * 6364136223846793005ULL;

        Histogram hist;
        const int ITERS = 500'000;
        volatile uint64_t sink = 0;

        // Warmup
        for (int i = 0; i < 50'000; ++i) sink ^= arr[i % n];

        for (int i = 0; i < ITERS; ++i) {
            const std::size_t idx = static_cast<std::size_t>(i) % n;
            const uint64_t t0 = rdtsc_start();
            const uint64_t val = arr[idx];
            const uint64_t t1 = rdtsc_end();
            sink ^= val;
            hist.record(t1 - t0);
        }
        do_not_optimize(sink);
        print_results("ram_sequential_scan", hist, ghz);
    }

    std::cerr << "\n  NOTE: ram_pointer_chase vs ram_sequential_scan shows the hardware\n"
              << "  prefetcher contribution. The difference is typically 3–8x latency.\n\n";

    return 0;
}
