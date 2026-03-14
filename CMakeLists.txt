cmake_minimum_required(VERSION 3.20)
project(latency_harness CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---------------------------------------------------------------------------
# Compiler flags
# -O3:                    Full optimisation — required to see realistic latency.
#                         Without it, the compiler does not inline, vectorise,
#                         or eliminate redundant loads, making results meaningless.
# -march=native:          Enable all instruction set extensions available on
#                         the build host (AVX2, BMI2, etc.). Binaries are not
#                         portable but are representative of production builds.
# -fno-omit-frame-pointer: Preserve RBP as frame pointer so perf/gdb can walk
#                         stack frames during profiling.
# -Wall -Wextra:          Catch latent bugs. Low-latency code must be correct
#                         before it can be fast.
# -fno-exceptions:        Exceptions add hidden control flow and vtable entries.
#                         HFT code avoids exceptions on the hot path.
# -fno-rtti:              RTTI is only needed for dynamic_cast / typeid.
#                         Disable to reduce binary size and vtable overhead.
# ---------------------------------------------------------------------------
add_compile_options(
    -O3
    -march=native
    -fno-omit-frame-pointer
    -Wall
    -Wextra
    -Wpedantic
    -fno-exceptions
    -fno-rtti
)

# Enable Link-Time Optimisation for the release build.
# LTO allows the compiler to inline and devirtualise across translation units,
# which is how production HFT binaries are built.
include(CheckIPOSupported)
check_ipo_supported(RESULT ipo_supported OUTPUT ipo_output)
if(ipo_supported)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)
    message(STATUS "LTO enabled")
else()
    message(WARNING "LTO not supported: ${ipo_output}")
endif()

# Include directories
include_directories(include)

# ---------------------------------------------------------------------------
# Shared library: harness core (rdtsc calibration + cpu utils)
# Compiled once, linked into each benchmark binary.
# Zero external dependencies — own the measurement stack.
# ---------------------------------------------------------------------------
add_library(harness_core STATIC
    src/rdtsc.cpp
    src/cpu_utils.cpp
)
target_include_directories(harness_core PUBLIC include)

# Require -pthread for std::thread used in bench_atomic.cpp.
find_package(Threads REQUIRED)
target_link_libraries(harness_core PUBLIC Threads::Threads)

# ---------------------------------------------------------------------------
# Benchmark executables
# Each benchmark is a standalone binary: run them individually so that
# one benchmark's cache/branch predictor state doesn't pollute another's.
# ---------------------------------------------------------------------------
function(add_benchmark name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE harness_core)

    # Strip assertion overhead in benchmarks.
    target_compile_definitions(${name} PRIVATE NDEBUG)

    # Place all benchmark binaries in build/bin/ for easy discovery.
    set_target_properties(${name} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
endfunction()

add_benchmark(bench_baseline  benchmarks/bench_baseline.cpp)
add_benchmark(bench_memory    benchmarks/bench_memory.cpp)
add_benchmark(bench_branch    benchmarks/bench_branch.cpp)
add_benchmark(bench_syscall   benchmarks/bench_syscall.cpp)
add_benchmark(bench_atomic    benchmarks/bench_atomic.cpp)
add_benchmark(bench_function  benchmarks/bench_function.cpp)
add_benchmark(bench_lob       benchmarks/bench_lob.cpp)

# ---------------------------------------------------------------------------
# Convenience target: build all benchmarks
# ---------------------------------------------------------------------------
add_custom_target(benchmarks
    DEPENDS
        bench_baseline
        bench_memory
        bench_branch
        bench_syscall
        bench_atomic
        bench_function
        bench_lob
    COMMENT "Building all benchmarks"
)

# ---------------------------------------------------------------------------
# Run target: run all benchmarks sequentially, saving CSV results.
# Usage: cmake --build build --target run_all
# Output: results/*.csv (machine-readable) + stderr (human-readable table)
# ---------------------------------------------------------------------------
add_custom_target(run_all
    DEPENDS benchmarks
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_SOURCE_DIR}/results
    COMMAND sh -c
        "${CMAKE_BINARY_DIR}/bin/bench_baseline  2>/dev/null > ${CMAKE_SOURCE_DIR}/results/baseline.csv  && \
         ${CMAKE_BINARY_DIR}/bin/bench_memory    2>/dev/null > ${CMAKE_SOURCE_DIR}/results/memory.csv    && \
         ${CMAKE_BINARY_DIR}/bin/bench_branch    2>/dev/null > ${CMAKE_SOURCE_DIR}/results/branch.csv    && \
         ${CMAKE_BINARY_DIR}/bin/bench_syscall   2>/dev/null > ${CMAKE_SOURCE_DIR}/results/syscall.csv   && \
         ${CMAKE_BINARY_DIR}/bin/bench_atomic    2>/dev/null > ${CMAKE_SOURCE_DIR}/results/atomic.csv    && \
         ${CMAKE_BINARY_DIR}/bin/bench_function  2>/dev/null > ${CMAKE_SOURCE_DIR}/results/function.csv  && \
         ${CMAKE_BINARY_DIR}/bin/bench_lob       2>/dev/null > ${CMAKE_SOURCE_DIR}/results/lob.csv"
    COMMENT "Running all benchmarks"
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
)

# ---------------------------------------------------------------------------
# Print configuration summary
# ---------------------------------------------------------------------------
message(STATUS "")
message(STATUS "Latency Benchmarking Harness")
message(STATUS "  Compiler:    ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "  CXX flags:   ${CMAKE_CXX_FLAGS}")
message(STATUS "  Build type:  ${CMAKE_BUILD_TYPE}")
message(STATUS "")
message(STATUS "Build with:")
message(STATUS "  cmake -B build && cmake --build build -j$(nproc)")
message(STATUS "Run baseline:")
message(STATUS "  taskset -c 3 ./build/bin/bench_baseline")
message(STATUS "")
