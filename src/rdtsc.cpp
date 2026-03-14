// rdtsc.cpp — TSC frequency calibration implementation.
//
// Calibrate the invariant TSC frequency against CLOCK_MONOTONIC by measuring
// both counters over a ~10ms window. The ratio (RDTSC delta / nanosecond delta)
// gives cycles-per-nanosecond, i.e., the TSC frequency in GHz.
//
// Why CLOCK_MONOTONIC for calibration?
//   CLOCK_MONOTONIC is implemented via the vDSO on Linux — it reads a shared
//   kernel data page without a syscall, costing ~10–20ns. Over a 10ms window
//   this error is < 0.0002% — negligible for our purposes.
//   We could also read /proc/cpuinfo's "cpu MHz" field, but that reflects the
//   *current* P-state, not the invariant TSC frequency, which may differ.
//
// On modern Intel/AMD CPUs the invariant TSC ticks at the CPU's *base* (nominal)
// frequency, not the current boost frequency. This means:
//   - TSC frequency is stable across C-states, P-states, and turbo events.
//   - On a 3.8 GHz base / 5.1 GHz turbo CPU, tsc_ghz() returns ~3.8, not 5.1.
//   - Converting cycles → ns with this calibration gives *invariant* nanoseconds,
//     not "how many real-time nanoseconds did the CPU compute for".
//
// We run calibration three times and take the median to guard against OS
// scheduling jitter in any single 10ms window.

#include "rdtsc.hpp"

#include <ctime>
#include <cstdint>
#include <algorithm>
#include <array>

namespace {

// Read CLOCK_MONOTONIC in nanoseconds without the overhead of struct timespec
// construction (compiler typically optimises this away anyway).
inline uint64_t clock_monotonic_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL
         + static_cast<uint64_t>(ts.tv_nsec);
}

// Single calibration measurement over `duration_ns` nanoseconds.
// Returns TSC frequency in GHz.
double calibrate_once(uint64_t duration_ns = 10'000'000 /* 10ms */) {
    // Align the RDTSC read to a nanosecond boundary by busy-waiting until
    // CLOCK_MONOTONIC ticks. This eliminates ~50% of the quantisation error
    // that would otherwise come from reading the two clocks at slightly
    // different moments.
    const uint64_t t0_ns_raw = clock_monotonic_ns();
    uint64_t t0_ns;
    do {
        t0_ns = clock_monotonic_ns();
    } while (t0_ns == t0_ns_raw);  // wait for the ns counter to advance

    const uint64_t t0_tsc = rdtsc_start();

    // Busy-wait for `duration_ns`. We use CLOCK_MONOTONIC rather than RDTSC
    // itself to avoid circularity in the calibration.
    uint64_t t1_ns;
    do {
        t1_ns = clock_monotonic_ns();
    } while (t1_ns - t0_ns < duration_ns);

    const uint64_t t1_tsc = rdtsc_end();

    const uint64_t tsc_delta = t1_tsc - t0_tsc;
    const uint64_t ns_delta  = t1_ns  - t0_ns;

    // GHz = (cycles / ns). Safe from overflow: tsc_delta ~= 3.8e10 over 10ms,
    // well within uint64_t range.
    return static_cast<double>(tsc_delta) / static_cast<double>(ns_delta);
}

} // namespace

double tsc_ghz() {
#if !defined(__x86_64__) && !defined(__i386__)
    // Non-x86: rdtsc_start/end return nanoseconds directly, so "frequency" is 1.0.
    return 1.0;
#else
    // Cache the result: calibration is called once at process start.
    // Using a static local with double-checked locking would be overkill here —
    // if two threads race to call tsc_ghz() on startup, both will calibrate
    // independently and arrive at the same answer. The write is to a double
    // (atomic on x86 for aligned stores ≤ 8 bytes), so there is no torn read.
    static double cached = 0.0;
    if (cached != 0.0) return cached;

    // Run three calibrations, take the median to reject outliers from
    // scheduler jitter or SMI (System Management Interrupt) events.
    std::array<double, 3> samples;
    for (double& s : samples) {
        s = calibrate_once();
    }
    std::sort(samples.begin(), samples.end());
    cached = samples[1]; // median

    return cached;
#endif // __x86_64__
}
