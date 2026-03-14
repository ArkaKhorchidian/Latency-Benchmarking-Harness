// bench_syscall.cpp — Syscall overhead: vDSO vs real kernel syscalls.
//
// A syscall involves:
//   1. Saving user-space registers
//   2. Switching from user mode to kernel mode (ring 3 → ring 0)
//   3. Executing the kernel function
//   4. Restoring registers and returning to user mode
//
// On modern x86-64 Linux, the SYSCALL/SYSRET instruction pair costs ~100–200ns
// for a minimal no-op syscall. For time-sensitive operations, Linux exposes the
// vDSO (virtual Dynamic Shared Object): a kernel-mapped page that allows certain
// syscalls to be executed in user space without a ring transition.
//
// clock_gettime(CLOCK_REALTIME) uses the vDSO path: the kernel shares a memory
// page containing a current timestamp, which userspace reads directly. Cost: ~15–25ns.
// clock_gettime(CLOCK_REALTIME_COARSE) is even faster (~5ns) but lower resolution.
//
// Key insight for HFT:
//   The order matching path should NEVER call clock_gettime() or gettimeofday().
//   Even the vDSO path at 20ns dwarfs the cost of price comparison (1–2ns) or
//   quantity math (1–2ns). Timestamp the order at ingestion (NIC → kernel → userspace),
//   not at each processing step. Use RDTSC for internal timing.
//
// Expected results (Linux 5.15, Skylake):
//   clock_gettime_vdso:       p50 ≈ 18ns   (vDSO — no ring transition)
//   clock_gettime_real:       p50 ≈ 190ns  (real syscall via unshared vDSO)
//   gettimeofday_vdso:        p50 ≈ 15ns   (vDSO, coarser resolution)
//   getpid_syscall:           p50 ≈ 190ns  (real syscall — no vDSO path)
//   rdtsc_direct:             p50 ≈ 5ns    (no syscall — hardware register read)

#include "benchmark.hpp"
#include "rdtsc.hpp"
#include "cpu_utils.hpp"
#include "compiler_hints.hpp"

#include <cstdint>
#include <ctime>
#include <sys/time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <iostream>

static constexpr int WARMUP  =   10'000;
static constexpr int MEASURE =  500'000;

// ---------------------------------------------------------------------------
// clock_gettime(CLOCK_REALTIME) — vDSO path (typical case)
// Linux maps the vDSO page automatically for all ELF executables.
// The glibc clock_gettime() implementation uses the vDSO when available.
// ---------------------------------------------------------------------------
static void bench_clock_gettime_realtime(double ghz) {
    volatile uint64_t sink = 0;
    Histogram hist;
    struct timespec ts;

    for (int i = 0; i < WARMUP; ++i) {
        clock_gettime(CLOCK_REALTIME, &ts);
        sink ^= static_cast<uint64_t>(ts.tv_nsec);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        clock_gettime(CLOCK_REALTIME, &ts);
        const uint64_t t1 = rdtsc_end();
        sink ^= static_cast<uint64_t>(ts.tv_nsec); // prevent elision
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("clock_gettime(REALTIME)", hist, ghz);
}

// ---------------------------------------------------------------------------
// clock_gettime(CLOCK_MONOTONIC) — also vDSO on Linux
// CLOCK_MONOTONIC is non-decreasing and not subject to NTP adjustments,
// making it preferable for elapsed-time measurement over CLOCK_REALTIME.
// Both use the vDSO path; cost is similar.
// ---------------------------------------------------------------------------
static void bench_clock_gettime_monotonic(double ghz) {
    volatile uint64_t sink = 0;
    Histogram hist;
    struct timespec ts;

    for (int i = 0; i < WARMUP; ++i) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
        sink ^= static_cast<uint64_t>(ts.tv_nsec);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const uint64_t t1 = rdtsc_end();
        sink ^= static_cast<uint64_t>(ts.tv_nsec);
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("clock_gettime(MONOTONIC)", hist, ghz);
}

// ---------------------------------------------------------------------------
// clock_gettime forced through real syscall (bypassing vDSO)
// We use the raw syscall() wrapper to invoke the kernel directly, bypassing
// the glibc vDSO optimisation. This measures the true ring-transition cost.
//
// On modern CPUs: SYSCALL instruction + context switch + SYSRET ≈ 100–200ns.
// This is why the kernel moved time-keeping to the vDSO in the first place.
// ---------------------------------------------------------------------------
static void bench_clock_gettime_syscall(double ghz) {
#ifdef __linux__
    volatile uint64_t sink = 0;
    Histogram hist;
    struct timespec ts;

    for (int i = 0; i < WARMUP; ++i) {
        syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts);
        sink ^= static_cast<uint64_t>(ts.tv_nsec);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts);
        const uint64_t t1 = rdtsc_end();
        sink ^= static_cast<uint64_t>(ts.tv_nsec);
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("clock_gettime(syscall raw)", hist, ghz);
#else
    std::cerr << "  clock_gettime(syscall raw): Linux only — skipped\n";
    (void)ghz;
#endif
}

// ---------------------------------------------------------------------------
// gettimeofday — legacy POSIX interface, vDSO path on Linux
// Lower resolution than CLOCK_REALTIME (microsecond, not nanosecond) but
// slightly faster vDSO implementation. Shown here for comparison.
// ---------------------------------------------------------------------------
static void bench_gettimeofday(double ghz) {
    volatile uint64_t sink = 0;
    Histogram hist;
    struct timeval tv;

    for (int i = 0; i < WARMUP; ++i) {
        gettimeofday(&tv, nullptr);
        sink ^= static_cast<uint64_t>(tv.tv_usec);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        gettimeofday(&tv, nullptr);
        const uint64_t t1 = rdtsc_end();
        sink ^= static_cast<uint64_t>(tv.tv_usec);
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("gettimeofday(vDSO)", hist, ghz);
}

// ---------------------------------------------------------------------------
// getpid() — a real syscall with no vDSO path (on most kernels)
// Used as a reference point for true ring-transition cost. getpid() is
// a trivial kernel function (return current->pid) so its cost is dominated
// by the SYSCALL/SYSRET mechanism, not the kernel logic.
// ---------------------------------------------------------------------------
static void bench_getpid(double ghz) {
#ifdef __linux__
    volatile pid_t sink = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        sink = syscall(SYS_getpid);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        const pid_t pid = syscall(SYS_getpid);
        const uint64_t t1 = rdtsc_end();
        sink = pid;
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("getpid(real syscall)", hist, ghz);
#else
    // macOS: syscall(SYS_getpid) is deprecated. Use getpid() directly.
    pid_t sink = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        sink = getpid();
    }
    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        const pid_t pid = getpid();
        const uint64_t t1 = rdtsc_end();
        sink = pid;
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("getpid(libc call)", hist, ghz);
#endif
}

// ---------------------------------------------------------------------------
// Bare RDTSC (non-serialized) — lower bound reference
// Using RDTSC without CPUID fences costs ~5–8 cycles (the TSC read + register moves).
// This is NOT suitable for accurate measurement (out-of-order reordering), but
// shows the absolute floor of hardware timer read cost for comparison.
// ---------------------------------------------------------------------------
static void bench_rdtsc_bare(double ghz) {
#if defined(__x86_64__) || defined(__i386__)
    volatile uint64_t sink = 0;
    Histogram hist;

    for (int i = 0; i < WARMUP; ++i) {
        uint32_t lo32, hi32;
        __asm__ volatile ("RDTSC" : "=a"(lo32), "=d"(hi32));
        sink ^= (static_cast<uint64_t>(hi32) << 32 | lo32);
    }

    for (int i = 0; i < MEASURE; ++i) {
        const uint64_t t0 = rdtsc_start();
        uint32_t lo32, hi32;
        __asm__ volatile ("RDTSC" : "=a"(lo32), "=d"(hi32));
        const uint64_t t1 = rdtsc_end();
        sink ^= (static_cast<uint64_t>(hi32) << 32 | lo32);
        hist.record(t1 - t0);
    }
    do_not_optimize(sink);
    print_results("rdtsc_bare(no fence)", hist, ghz);
#else
    std::cerr << "  rdtsc_bare: x86 only — skipped on this architecture\n";
    (void)ghz;
#endif
}

int main() {
    cpu::pin_to_core(0);
    cpu::print_environment_warnings(0);

    BenchmarkRunner runner("syscall — vDSO vs kernel ring transition");
    const double ghz = runner.ghz();

    bench_clock_gettime_realtime(ghz);
    bench_clock_gettime_monotonic(ghz);
    bench_gettimeofday(ghz);
    bench_clock_gettime_syscall(ghz);
    bench_getpid(ghz);
    bench_rdtsc_bare(ghz);

    std::cerr << "\n  KEY TAKEAWAY: vDSO clock_gettime ≈ 20ns vs real syscall ≈ 200ns (10x).\n"
              << "  Neither is acceptable on the matching hot path. Use RDTSC there.\n\n";

    return 0;
}
