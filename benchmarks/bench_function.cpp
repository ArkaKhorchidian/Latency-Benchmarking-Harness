// bench_function.cpp — Function call overhead: inline vs direct vs virtual dispatch.
//
// Polymorphism via virtual functions has a well-known overhead that is frequently
// cited but rarely measured precisely. This benchmark quantifies each component:
//
//   1. Inlined call: compiler sees the body, eliminates the call entirely.
//      Cost: 0 cycles for the call mechanism; only the body remains.
//
//   2. Direct (non-virtual) function call via CALL instruction:
//      - Save return address on stack (or in RSP-8).
//      - Execute body.
//      - RET instruction.
//      Cost: ~3–5 cycles for the call/ret overhead (already warm in I-cache).
//
//   3. Devirtualized call: the compiler determines the exact derived type at
//      the call site (e.g., the object is not behind a pointer, or whole-program
//      optimisation resolves it). The virtual call is optimised away to a direct
//      call or inlined. LTO enables this across translation units.
//
//   4. Virtual dispatch:
//      - Load vptr from object (cache miss if object is cold).
//      - Load function pointer from vtable[offset] (cache miss if vtable is cold).
//      - CALL [reg] — indirect call, not directly predictable by BTB.
//      - Execute body.
//      - RET.
//      Cost (hot path): ~5–10 cycles extra over direct call.
//      Cost (cold vptr/vtable): can be 40–100+ cycles (L3/RAM miss).
//      Cost (BTB miss on indirect branch): 15–20 cycle mispredict penalty.
//
// HFT relevance:
//   The matching engine's OrderBook::add() is called on every order. If it
//   dispatches through a virtual interface (e.g., for pluggable matching logic),
//   the vtable is likely hot in cache — so the overhead is ~5–10 cycles.
//   But if there are N order types each with their own virtual handler, and
//   order flow is diverse, the BTB may not correctly predict the indirect
//   branch, adding 15–20 cycles of mispredict penalty. The LOB simulator
//   avoids this by using a tag-dispatch pattern instead of virtual functions.

#include "benchmark.hpp"
#include "rdtsc.hpp"
#include "cpu_utils.hpp"
#include "compiler_hints.hpp"

#include <cstdint>
#include <memory>
#include <iostream>
#include <vector>
#include <random>

static constexpr int WARMUP  =   50'000;
static constexpr int MEASURE = 1'000'000;

// ---------------------------------------------------------------------------
// A simple computation that is non-trivial enough to survive O3 but cheap
// enough to not dominate the function-call overhead we're measuring.
// We use a Fibonacci step (addition of two registers) — 1–2 cycles.
// ---------------------------------------------------------------------------
static uint64_t g_a = 1, g_b = 1; // global state to prevent elision

// ---------------------------------------------------------------------------
// 1. Inlined function — body is emitted directly at call site, no CALL/RET.
// ---------------------------------------------------------------------------
ALWAYS_INLINE uint64_t compute_inline(uint64_t a, uint64_t b) {
    return a + b;
}

static void bench_inline_call(double ghz) {
    volatile uint64_t sink = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        sink += compute_inline(g_a, g_b);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        const uint64_t v = compute_inline(g_a, g_b);
        const uint64_t t1 = rdtsc_end();
        sink += v;
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("inline_call", hist, ghz);
}

// ---------------------------------------------------------------------------
// 2. Direct (non-virtual) function call — NOINLINE forces an actual CALL/RET.
// The callee address is encoded directly in the CALL instruction (rel32 offset),
// so it is trivially predicted by the BTB after the first execution.
// ---------------------------------------------------------------------------
NOINLINE uint64_t compute_direct(uint64_t a, uint64_t b) {
    clobber_memory(); // prevent the compiler from inlining or tail-calling this
    return a + b;
}

static void bench_direct_call(double ghz) {
    volatile uint64_t sink = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        sink += compute_direct(g_a, g_b);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        const uint64_t v = compute_direct(g_a, g_b);
        const uint64_t t1 = rdtsc_end();
        sink += v;
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("direct_call", hist, ghz);
}

// ---------------------------------------------------------------------------
// 3. Virtual dispatch — call through a base class pointer.
// Two derived types; we alternate between them to stress the BTB's indirect
// branch predictor (which must track two possible destinations for the same
// call site).
// ---------------------------------------------------------------------------
struct Base {
    virtual uint64_t compute(uint64_t a, uint64_t b) const = 0;
    virtual ~Base() = default;
};

struct DerivedA : Base {
    NOINLINE uint64_t compute(uint64_t a, uint64_t b) const override {
        clobber_memory();
        return a + b;
    }
};

struct DerivedB : Base {
    NOINLINE uint64_t compute(uint64_t a, uint64_t b) const override {
        clobber_memory();
        return a * b + 1; // different operation to prevent aliasing
    }
};

// Scenario A: single derived type — BTB learns one target, predicts perfectly.
static void bench_virtual_monomorphic(double ghz) {
    auto obj = std::make_unique<DerivedA>();
    const Base* ptr = obj.get();
    volatile uint64_t sink = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        sink += ptr->compute(g_a, g_b);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        const uint64_t v = ptr->compute(g_a, g_b);
        const uint64_t t1 = rdtsc_end();
        sink += v;
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("virtual_mono(1 target)", hist, ghz);
}

// Scenario B: two derived types alternating — BTB sees 2 targets at same site,
// may mispredict on every transition.
static void bench_virtual_bimorphic(double ghz) {
    auto a = std::make_unique<DerivedA>();
    auto b = std::make_unique<DerivedB>();
    volatile uint64_t sink = 0;
    Histogram hist;

    // Build alternating array of pointers.
    std::vector<const Base*> ptrs;
    ptrs.reserve(MEASURE + WARMUP);
    for (int i = 0; i < MEASURE + WARMUP; ++i) {
        ptrs.push_back((i % 2 == 0) ? static_cast<const Base*>(a.get())
                                    : static_cast<const Base*>(b.get()));
    }

    for (int i = 0; i < WARMUP; ++i) {
        sink += ptrs[i]->compute(g_a, g_b);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        const uint64_t v = ptrs[WARMUP + i]->compute(g_a, g_b);
        const uint64_t t1 = rdtsc_end();
        sink += v;
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("virtual_bi(2 targets alt)", hist, ghz);
}

// Scenario C: random target selection — worst case for BTB.
static void bench_virtual_polymorphic_random(double ghz) {
    auto a = std::make_unique<DerivedA>();
    auto b = std::make_unique<DerivedB>();
    volatile uint64_t sink = 0;
    Histogram hist;

    std::mt19937 rng(42);
    std::bernoulli_distribution dist(0.5);
    std::vector<const Base*> ptrs;
    ptrs.reserve(MEASURE + WARMUP);
    for (int i = 0; i < MEASURE + WARMUP; ++i) {
        ptrs.push_back(dist(rng) ? static_cast<const Base*>(a.get())
                                 : static_cast<const Base*>(b.get()));
    }

    for (int i = 0; i < WARMUP; ++i) {
        sink += ptrs[i]->compute(g_a, g_b);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        const uint64_t v = ptrs[WARMUP + i]->compute(g_a, g_b);
        const uint64_t t1 = rdtsc_end();
        sink += v;
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("virtual_poly(2 rand)", hist, ghz);
}

// ---------------------------------------------------------------------------
// 4. std::function — type-erased callable (heap allocation + indirection).
// std::function wraps callables behind a virtual-like interface with an
// additional heap allocation (for non-trivially-copyable functors). Cost is
// typically 3–5x virtual dispatch. Almost never appropriate on a hot path.
// ---------------------------------------------------------------------------
#include <functional>

static void bench_std_function(double ghz) {
    std::function<uint64_t(uint64_t, uint64_t)> fn = [](uint64_t a, uint64_t b) NOINLINE {
        return a + b;
    };
    volatile uint64_t sink = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        sink += fn(g_a, g_b);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        const uint64_t v = fn(g_a, g_b);
        const uint64_t t1 = rdtsc_end();
        sink += v;
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("std_function", hist, ghz);
}

int main() {
    cpu::pin_to_core(0);
    cpu::print_environment_warnings(0);

    BenchmarkRunner runner("function dispatch — inline/direct/virtual/std::function");
    const double ghz = runner.ghz();

    bench_inline_call(ghz);
    bench_direct_call(ghz);
    bench_virtual_monomorphic(ghz);
    bench_virtual_bimorphic(ghz);
    bench_virtual_polymorphic_random(ghz);
    bench_std_function(ghz);

    std::cerr << "\n  NOTE: virtual_mono is nearly as fast as direct when BTB is warm.\n"
              << "  virtual_poly with random targets shows BTB mispredict cost.\n"
              << "  std_function is the worst: heap alloc + type erasure overhead.\n\n";

    return 0;
}
