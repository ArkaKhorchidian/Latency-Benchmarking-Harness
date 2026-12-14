#pragma once

// rdtsc.hpp — Serializing RDTSC wrappers and TSC frequency calibration.
//
// RDTSC (Read Time-Stamp Counter) is the correct tool for nanosecond-level
// latency measurement in userspace on x86. std::chrono::high_resolution_clock
// on Linux calls clock_gettime(CLOCK_MONOTONIC) under the hood, which itself
// costs 20–40ns — more than many of the operations we're trying to measure.
//
// The key challenge with RDTSC is out-of-order execution: modern CPUs can
// reorder instructions aggressively. Without serialization, RDTSC may execute
// before the instructions we intend to time (giving falsely low measurements)
// or after instructions we don't intend to time (giving falsely high ones).
//
// Correct pairing: CPUID + RDTSC for start, RDTSCP + CPUID for end.
// See rdtsc_start() and rdtsc_end() below for the detailed rationale.
//
// Platform: x86-64 only. On non-x86 platforms the functions fall back to
// CLOCK_MONOTONIC, which has syscall overhead (~20ns). The repository is
// designed for Linux x86-64 — non-x86 builds are for CI portability only.

#include <cstdint>

#if defined(__x86_64__) || defined(__i386__)
// ---------------------------------------------------------------------------
// rdtsc_start() — Serializing start measurement
//
// Instruction sequence: CPUID → RDTSC
//
// CPUID is a serializing instruction: it forces the CPU to wait for all
// prior instructions to complete before executing CPUID itself, and it
// prevents subsequent instructions from beginning until CPUID finishes.
// This ensures RDTSC executes *after* any setup code that precedes the
// measurement window, not speculatively before it.
//
// We read EAX and EDX (low and high 32 bits of the 64-bit TSC) into
// separate output operands and combine them. The clobber list includes
// EBX and ECX because CPUID writes to all four of EAX/EBX/ECX/EDX.
// ---------------------------------------------------------------------------
inline uint64_t rdtsc_start() {
    uint32_t lo, hi;
    __asm__ volatile (
        "xor %%eax, %%eax\n\t"  // CPUID leaf 0.
        "CPUID\n\t"             // Serialize: wait for all prior instructions to retire.
                                // Prevents the CPU from starting RDTSC speculatively.
        "RDTSC\n\t"             // Read TSC into EDX:EAX (EDX = high 32 bits).
        "mov %%eax, %0\n\t"    // Save low 32 bits.
        "mov %%edx, %1\n\t"    // Save high 32 bits.
        : "=r"(lo), "=r"(hi)   // Outputs.
        :
        : "rax", "rbx", "rcx", "rdx",  // Clobbers: CPUID writes all four, RDTSC
                                // writes EAX/EDX. Declaring them as clobbers
                                // (rather than passing EAX as an input-only
                                // operand) keeps the compiler from placing lo/hi
                                // in these registers or assuming EAX is unchanged.
          "memory"              // Compiler fence: memory accesses of the code
                                // under test may not be hoisted above the start
                                // of the timed window. (CPUID only orders the
                                // CPU; without this the compiler itself can move
                                // a load out of the window.)
    );
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

// ---------------------------------------------------------------------------
// rdtsc_end() — Serializing end measurement
//
// Instruction sequence: RDTSCP → CPUID
//
// RDTSCP is a "partially serializing" instruction. It waits for all prior
// instructions to retire before reading the TSC — ensuring our timed code
// has fully executed before we capture the end timestamp. It does NOT prevent
// subsequent instructions from issuing speculatively, which is why we follow
// it with CPUID.
//
// The trailing CPUID prevents any instructions *after* the measurement window
// from being reordered *before* RDTSCP, which would contaminate the result
// with their latency.
//
// Why not use CPUID + RDTSC for end as well?
// RDTSCP has lighter serialization overhead than CPUID and is specifically
// designed for TSC reading, making it more appropriate for the end fence.
// Using CPUID at end would serialize the wrong direction (it serializes
// *before*, not *after*).
//
// RDTSCP also writes to ECX (processor ID). We don't use it here, but it's
// in the clobber list.
// ---------------------------------------------------------------------------
inline uint64_t rdtsc_end() {
    uint32_t lo, hi;
    __asm__ volatile (
        "RDTSCP\n\t"            // Read TSC after all prior instructions retire.
                                // Partially serializing: blocks on prior ops but
                                // not on subsequent ones. Writes TSC to EDX:EAX.
        "mov %%eax, %0\n\t"    // Save low 32 bits before CPUID trashes EAX.
        "mov %%edx, %1\n\t"    // Save high 32 bits before CPUID trashes EDX.
        "xor %%eax, %%eax\n\t"  // CPUID leaf 0.
        "CPUID\n\t"             // Full serialize: prevents later instructions from
                                // migrating before RDTSCP. Without this, post-loop
                                // cleanup code could execute before we read TSC.
        : "=r"(lo), "=r"(hi)   // Outputs.
        :
        : "rax", "rbx", "rcx", "rdx",  // Clobbers: RDTSCP writes EAX/EDX/ECX and
                                // CPUID writes all four. lo/hi must not be
                                // allocated to any of them, or CPUID would
                                // overwrite the saved timestamp.
          "memory"              // Compiler fence: memory accesses of the code
                                // under test may not be sunk below the end of
                                // the timed window.
    );
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

#else // Non-x86 fallback — uses CLOCK_MONOTONIC (higher overhead, for CI only)

#include <ctime>
#warning "RDTSC not available on this architecture. Using CLOCK_MONOTONIC fallback (not suitable for production benchmarking)."

inline uint64_t rdtsc_start() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL
         + static_cast<uint64_t>(ts.tv_nsec);
}

inline uint64_t rdtsc_end() {
    return rdtsc_start();
}

#endif // __x86_64__

// ---------------------------------------------------------------------------
// TSC frequency calibration
//
// RDTSC counts CPU cycles. To convert cycles → nanoseconds, we need to know
// the TSC frequency. On modern Intel/AMD CPUs this is the *invariant* TSC
// frequency — fixed at the CPU's nominal frequency, independent of actual
// clock speed (P-states, turbo boost, C-states). Typically 2.5–4.0 GHz.
//
// We calibrate by measuring both RDTSC delta and CLOCK_MONOTONIC delta over
// a ~10ms window and computing their ratio. This is accurate to within ~0.1%
// without requiring privileged access or special kernel modules.
//
// Returns TSC frequency in GHz (cycles per nanosecond).
// On non-x86 platforms, returns 1.0 (so rdtsc_start/end deltas = nanoseconds).
// Call once at startup; result is stable for the life of the process.
// ---------------------------------------------------------------------------
double tsc_ghz();

// ---------------------------------------------------------------------------
// Convenience conversion
// cycles_to_ns(cycles) — convert raw RDTSC delta to nanoseconds.
// Call tsc_ghz() once and pass the cached result for efficiency.
// ---------------------------------------------------------------------------
inline double cycles_to_ns(uint64_t cycles, double ghz) {
    return static_cast<double>(cycles) / ghz;
}
