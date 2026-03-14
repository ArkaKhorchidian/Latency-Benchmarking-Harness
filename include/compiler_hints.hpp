#pragma once

// compiler_hints.hpp — Branch prediction hints, inlining control, and compiler elision prevention.
//
// These primitives form the foundation of accurate latency measurement. Without them,
// the compiler is free to reorder, eliminate, or otherwise distort the operations under test.

#include <cstdint>

// ---------------------------------------------------------------------------
// Branch prediction hints
// Tell the CPU's branch predictor which path is "expected" to be taken.
// On GCC/Clang these lower to __builtin_expect. Use sparingly — mispredicted
// hints are worse than no hints at all.
// ---------------------------------------------------------------------------
#define LIKELY(x)   __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

// ---------------------------------------------------------------------------
// Inlining control
// ALWAYS_INLINE: force inlining even at -O0 (useful for measurement wrappers
//   where a call overhead would contaminate the result).
// NOINLINE: prevent inlining so the function appears as a discrete call in
//   profiler output and in bench_function.cpp virtual-dispatch comparisons.
// ---------------------------------------------------------------------------
#define ALWAYS_INLINE __attribute__((always_inline)) inline
#define NOINLINE      __attribute__((noinline))

// ---------------------------------------------------------------------------
// Compiler elision prevention
//
// The compiler performs dead-code elimination: if a computed value is never
// read, it is free to remove the computation entirely. In a benchmark that
// measures "how long does X take", X may be eliminated, leaving you timing
// an empty loop at ~0 cycles.
//
// do_not_optimize(val) — tells the compiler that `val` is both read and
//   written by an opaque external entity (the empty asm block). This prevents
//   DCE on the value and prevents the compiler from caching it in a register
//   across loop iterations when we don't want that.
//
//   The constraint "+r,m" means: the value may live in a register or memory,
//   and the asm both reads and writes it (the "+" prefix).
//   The "memory" clobber tells the compiler that memory state may have changed,
//   preventing it from hoisting loads out of the loop.
//
// clobber_memory() — a pure memory fence for the compiler. Does not prevent
//   DCE on individual values, but prevents reordering of memory operations
//   across the fence point. Use after writes to shared state.
// ---------------------------------------------------------------------------
template <typename T>
ALWAYS_INLINE void do_not_optimize(T& val) {
    // The "+r,m" constraint: val is an input-output operand that may live in
    // a register or memory. The compiler must assume the asm reads and modifies
    // it, so it cannot prove the value is unused after this point.
    __asm__ volatile("" : "+r,m"(val) : : "memory");
}

template <typename T>
ALWAYS_INLINE void do_not_optimize(const T& val) {
    // const overload: we only need to tell the compiler the value is "read"
    // by the asm, not written back. Use "r,m" (input) rather than "+r,m".
    __asm__ volatile("" : : "r,m"(val) : "memory");
}

ALWAYS_INLINE void clobber_memory() {
    // Zero-operand asm with a memory clobber. Acts as a compiler-level memory
    // barrier: the compiler cannot move memory reads or writes across this point.
    // Does not emit any machine instruction — pure compile-time fence.
    __asm__ volatile("" : : : "memory");
}

// ---------------------------------------------------------------------------
// Cache line size — architecture constant used in alignment and padding
// ---------------------------------------------------------------------------
inline constexpr std::size_t CACHE_LINE_SIZE = 64;

// Align a struct/member to its own cache line to prevent false sharing.
// Usage: struct alignas(CACHE_LINE_ALIGNED) MyStruct { ... };
#define CACHE_LINE_ALIGNED alignas(CACHE_LINE_SIZE)

// Pad a struct so that subsequent members start on the next cache line.
// Usage: struct Foo { int x; CACHE_LINE_PAD; int y; };  // x and y on different lines
#define CACHE_LINE_PAD char _pad[CACHE_LINE_SIZE]
