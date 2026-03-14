// cpu_utils.cpp — CPU pinning, frequency, and topology utilities (Linux x86-64).

#include "cpu_utils.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <optional>
#include <iostream>
#include <filesystem>

// Linux-specific headers. On non-Linux platforms these don't exist — provide
// stub implementations that emit a "not supported" message.
#ifdef __linux__
#  include <sched.h>
#  include <unistd.h>
#endif

namespace cpu {

// ---------------------------------------------------------------------------
bool pin_to_core(int cpu_id) {
#ifdef __linux__
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(cpu_id, &mask);
    if (sched_setaffinity(0 /* calling thread */, sizeof(mask), &mask) != 0) {
        std::cerr << "[cpu_utils] sched_setaffinity(cpu=" << cpu_id
                  << ") failed: " << strerror(errno) << "\n";
        return false;
    }
    return true;
#else
    std::cerr << "[cpu_utils] pin_to_core: not supported on this platform\n";
    return false;
#endif
}

// ---------------------------------------------------------------------------
int get_cpu_count() {
#ifdef __linux__
    return static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN));
#else
    return 1;
#endif
}

// ---------------------------------------------------------------------------
int get_current_cpu() {
#ifdef __linux__
    return sched_getcpu();
#else
    return -1;
#endif
}

// ---------------------------------------------------------------------------
std::optional<bool> turbo_boost_enabled() {
    // Intel P-state driver: 0 = turbo ON, 1 = turbo OFF (inverted logic).
    std::ifstream f("/sys/devices/system/cpu/intel_pstate/no_turbo");
    if (!f.is_open()) return std::nullopt;

    int val = -1;
    f >> val;
    if (val < 0) return std::nullopt;

    return (val == 0); // true = turbo IS enabled (no_turbo == 0)
}

// ---------------------------------------------------------------------------
std::string frequency_governor() {
    std::ifstream f("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor");
    if (!f.is_open()) return "unknown";
    std::string gov;
    f >> gov;
    return gov;
}

// ---------------------------------------------------------------------------
bool hyperthreading_enabled() {
    // If siblings_list contains a comma or dash, there are multiple logical
    // CPUs per physical core → hyperthreading is on.
    std::ifstream f("/sys/devices/system/cpu/cpu0/topology/thread_siblings_list");
    if (!f.is_open()) return false;
    std::string line;
    std::getline(f, line);
    return line.find(',') != std::string::npos ||
           line.find('-') != std::string::npos;
}

// ---------------------------------------------------------------------------
int get_sibling_cpu(int cpu_id) {
    const std::string path = "/sys/devices/system/cpu/cpu"
                           + std::to_string(cpu_id)
                           + "/topology/thread_siblings_list";
    std::ifstream f(path);
    if (!f.is_open()) return -1;

    std::string line;
    std::getline(f, line);

    // Format is either "N,M" or "N-M".
    // Parse both siblings; return the one that isn't cpu_id.
    std::istringstream ss(line);
    std::string token;
    while (std::getline(ss, token, ',')) {
        // Handle ranges like "4-7" — not typical for HT siblings but handle anyway.
        const std::size_t dash = token.find('-');
        if (dash != std::string::npos) {
            const int lo = std::stoi(token.substr(0, dash));
            const int hi = std::stoi(token.substr(dash + 1));
            for (int c = lo; c <= hi; ++c) {
                if (c != cpu_id) return c;
            }
        } else {
            const int c = std::stoi(token);
            if (c != cpu_id) return c;
        }
    }
    return -1;
}

// ---------------------------------------------------------------------------
void print_environment_warnings(int pinned_cpu) {
    std::cerr << "[env] CPU: " << get_cpu_brand_string() << "\n";
    std::cerr << "[env] Logical CPUs online: " << get_cpu_count() << "\n";

    if (pinned_cpu >= 0) {
        std::cerr << "[env] Pinned to core: " << pinned_cpu << "\n";
        const int sibling = get_sibling_cpu(pinned_cpu);
        if (sibling >= 0 && hyperthreading_enabled()) {
            std::cerr << "[INFO] HyperThreading enabled. Sibling of cpu" << pinned_cpu
                      << " is cpu" << sibling << ". For cleanest results:\n"
                      << "       echo 0 | sudo tee /sys/devices/system/cpu/cpu"
                      << sibling << "/online\n";
        }
    } else {
        std::cerr << "[WARN] Not pinned to a core. Use taskset -c <N> or call pin_to_core().\n"
                  << "       Scheduler migrations cause cache invalidations and TSC jitter.\n";
    }

    const auto turbo = turbo_boost_enabled();
    if (turbo.has_value()) {
        if (*turbo) {
            std::cerr << "[WARN] Turbo boost is ENABLED. Disable for reproducible results:\n"
                      << "       echo 1 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo\n";
        } else {
            std::cerr << "[env] Turbo boost: disabled (good).\n";
        }
    } else {
        std::cerr << "[env] Turbo boost: status unknown (non-Intel or no pstate driver).\n";
    }

    const std::string gov = frequency_governor();
    if (gov != "performance") {
        std::cerr << "[WARN] CPU frequency governor is '" << gov << "'. Set to 'performance':\n"
                  << "       sudo cpupower frequency-set -g performance\n";
    } else {
        std::cerr << "[env] CPU governor: performance (good).\n";
    }

    std::cerr << "\n";
}

// ---------------------------------------------------------------------------
std::string get_cpu_brand_string() {
#if defined(__x86_64__) || defined(__i386__)
    // CPUID leaf 0x80000002–0x80000004 returns the brand string in EAX/EBX/ECX/EDX.
    char brand[49] = {};
    unsigned int regs[4];
    for (unsigned int leaf = 0; leaf < 3; ++leaf) {
        __asm__ volatile (
            "cpuid\n\t"
            : "=a"(regs[0]), "=b"(regs[1]), "=c"(regs[2]), "=d"(regs[3])
            : "0"(0x80000002 + leaf)  // Use "0" (same as "a") to avoid EAX clobber conflict.
            : // no clobbers needed: all 4 registers are explicit output operands
        );
        std::memcpy(brand + leaf * 16,      &regs[0], 4);
        std::memcpy(brand + leaf * 16 + 4,  &regs[1], 4);
        std::memcpy(brand + leaf * 16 + 8,  &regs[2], 4);
        std::memcpy(brand + leaf * 16 + 12, &regs[3], 4);
    }
    // Trim leading spaces (some CPUs pad with spaces).
    const char* start = brand;
    while (*start == ' ') ++start;
    return std::string(start);
#else
    return "unknown (non-x86)";
#endif
}

// ---------------------------------------------------------------------------
CacheSizes get_cache_sizes() {
    CacheSizes cs{};

    auto read_size = [](const std::string& path) -> std::size_t {
        std::ifstream f(path);
        if (!f.is_open()) return 0;
        std::string val;
        f >> val;
        if (val.empty()) return 0;
        // Values are like "32K", "256K", "8192K".
        const std::size_t multiplier = (val.back() == 'K') ? 1024 :
                                       (val.back() == 'M') ? 1024*1024 : 1;
        return std::stoul(val) * multiplier;
    };

    // Iterate caches reported under cpu0. Index caches by level.
    // /sys/devices/system/cpu/cpu0/cache/index{0,1,2,3}/
    for (int idx = 0; idx < 8; ++idx) {
        const std::string base = "/sys/devices/system/cpu/cpu0/cache/index"
                               + std::to_string(idx) + "/";

        std::ifstream type_f(base + "type");
        if (!type_f.is_open()) break;
        std::string type;
        type_f >> type;

        std::ifstream level_f(base + "level");
        if (!level_f.is_open()) break;
        int level = 0;
        level_f >> level;

        const std::size_t sz = read_size(base + "size");

        if (level == 1 && type == "Data")    cs.l1d_bytes = sz;
        if (level == 2)                       cs.l2_bytes  = sz;
        if (level == 3)                       cs.l3_bytes  = sz;
    }

    // Fallback defaults if sysfs is not available.
    if (cs.l1d_bytes == 0) cs.l1d_bytes = 32  * 1024;
    if (cs.l2_bytes  == 0) cs.l2_bytes  = 256 * 1024;
    if (cs.l3_bytes  == 0) cs.l3_bytes  = 8   * 1024 * 1024;

    return cs;
}

} // namespace cpu
