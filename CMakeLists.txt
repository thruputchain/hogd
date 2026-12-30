cmake_minimum_required(VERSION 3.18)
project(hogd VERSION 0.1.2 LANGUAGES C CXX)

set(CMAKE_POLICY_VERSION_MINIMUM 3.18)

# Configuration parameters
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Nothing here uses C++20 modules. Without this, CMake scans every source
# of a project that declares cmake_minimum_required(VERSION 3.28) or newer
# (x23) for module imports: an extra preprocessing step per file, and with GCC
# a -fmodules-ts flag that ccache refuses to cache ("unsupported compiler
# option"), so CI recompiled all of x23 (~155 files) on every GCC build.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_COLOR_MAKEFILE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(THREADS_PREFER_PTHREAD_FLAG ON)

# Configuration options
option(BUILD_FUZZERS "Build fuzz targets" OFF)
# Enable building test ffi (default: OFF)
# Turning test ffi on requires building with fPIC
option(ENABLE_TEST_FFI "Enable mock contracts & test FFI" OFF)
# hogd builds without exceptions. The test FFI and the fuzzers catch them, so
# a build with either keeps them everywhere: x23's inline functions differ
# between the two modes, and one binary must not mix them.
if(ENABLE_TEST_FFI OR BUILD_FUZZERS)
  set(HOGD_EXCEPTIONS ON)
else()
  set(HOGD_EXCEPTIONS OFF)
endif()
option(STATIC_LIBCXX "Statically link libc++ into test_ffi" OFF)
# Debug-only diagnostic: record the lowest sp each rv32 invocation's guest
# reached, read back through the test FFI's get_rv32_stack_usage() (see
# hogd/hog_exec/runtime/rv32/stack_usage.h). Defaults to ON with the test FFI,
# where contract authors measure their stack; inactive outside Debug.
if(ENABLE_TEST_FFI)
  set(HOGD_RV32_STACK_USAGE_DEFAULT ON)
else()
  set(HOGD_RV32_STACK_USAGE_DEFAULT OFF)
endif()
option(HOGD_RV32_STACK_USAGE
  "Record rv32 guest stack usage per invocation (Debug builds only)"
  ${HOGD_RV32_STACK_USAGE_DEFAULT})
option(HOGD_FRAME_POINTERS "Keep frame pointers in Release builds for continuous profiling" ON)
option(HOGD_RELEASE_DEBUGINFO "Emit debug info in Release builds for split debuginfo packaging" OFF)
option(HOGD_STATIC_DEPS
  "Link third-party libraries and the GCC runtime statically, so Linux binaries need only glibc"
  OFF)
set(BUILD_ARCHITECTURE "native" CACHE STRING "Architecture to build for (default 'native')")
set(RUST_BUILD_CPU "native" CACHE STRING "Rust target CPU to build for (default 'native')")

# Enable logging of build failures to a file
# This is used to track build failures in CI,
# so that we can see what failed more easily (without info buried under pages of logs).
set(ENABLE_CI_FAIL_LOG "" CACHE STRING "Path to log file for build failures")
if(ENABLE_CI_FAIL_LOG)
  set(HAS_CI_FAIL_LOG ON)
else()
  set(HAS_CI_FAIL_LOG OFF)
endif()

message(STATUS "ENABLE_CI_FAIL_LOG: ${ENABLE_CI_FAIL_LOG}")
message(STATUS "HAS_CI_FAIL_LOG: ${HAS_CI_FAIL_LOG}")

# Get git commit hash
find_package(Git)
if(GIT_EXECUTABLE)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-parse HEAD
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        RESULT_VARIABLE git_status
        OUTPUT_VARIABLE GIT_COMMIT_HASH
        ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(git_status)
        set(GIT_COMMIT_HASH "unknown")
    endif()
else()
    set(GIT_COMMIT_HASH "unknown")
endif()

# Print configuration options
message(STATUS "ENABLE_TEST_FFI: ${ENABLE_TEST_FFI}")
message(STATUS "GIT_COMMIT_HASH: ${GIT_COMMIT_HASH}")

# Handle configuration options
#if(NOT CMAKE_BUILD_TYPE)
#  set(CMAKE_BUILD_TYPE Release)
#endif()
if(CMAKE_BUILD_TYPE STREQUAL "Release")
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()
if(ENABLE_TEST_FFI)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()
if(HOGD_RV32_STACK_USAGE)
  # Global on purpose: the define adds members to ThreadedMachine, so every
  # translation unit that includes threaded_machine.h must agree on it. The
  # generator expression keeps it out of optimized configurations, where the
  # interpreter's handlers must stay free of the per-write check.
  add_compile_definitions($<$<CONFIG:Debug>:HOGD_RV32_STACK_USAGE=1>)
  if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    message(STATUS "HOGD_RV32_STACK_USAGE: ON")
  else()
    message(STATUS "HOGD_RV32_STACK_USAGE: ON (Debug-only; inactive for "
                   "CMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE})")
  endif()
else()
  message(STATUS "HOGD_RV32_STACK_USAGE: OFF")
endif()

# Set up compiler flags for release and debug build types
include(cmake/compiler_cache.cmake)
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -march=${BUILD_ARCHITECTURE}")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -march=${BUILD_ARCHITECTURE}")
if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  add_compile_options(-stdlib=libc++ -fexperimental-library)
  add_link_options(-stdlib=libc++ -fexperimental-library)
  add_link_options(-fuse-ld=lld)
  # Optional but robust when archiving bitcode:
  set(CMAKE_AR llvm-ar)
  set(CMAKE_RANLIB llvm-ranlib)
endif()
if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-interference-size")
  link_libraries(stdc++exp) # needed for C++23 stacktrace library
  # needed for std::atomic<int128_t>
  if(HOGD_STATIC_DEPS)
    link_libraries(-l:libatomic.a)
  else()
    link_libraries(atomic)
  endif()
endif()

# Release binaries for Linux link everything but glibc statically, so they
# start on hosts without the build image's libraries.
if(HOGD_STATIC_DEPS)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
     OR CMAKE_VERSION VERSION_LESS 3.24)
    message(FATAL_ERROR "HOGD_STATIC_DEPS requires GCC on Linux and CMake 3.24 or later")
  endif()
  set(CMAKE_FIND_LIBRARY_SUFFIXES .a)
  # --gc-sections drops unused code from the Rust standard library. Without
  # LTO, as in Debug builds, its process spawning stays in and requires
  # glibc 2.39 (pidfd_spawnp, pidfd_getpid).
  add_link_options(-static-libstdc++ -static-libgcc -Wl,--gc-sections)

  # RocksDB looks for Snappy's package config first, whose Snappy::snappy is
  # the shared library. Redirect the package to the static library.
  find_library(HOGD_SNAPPY_LIBRARY snappy REQUIRED)
  file(WRITE "${CMAKE_FIND_PACKAGE_REDIRECTS_DIR}/snappy-config.cmake"
    "if(NOT TARGET Snappy::snappy)\n"
    "  add_library(Snappy::snappy STATIC IMPORTED)\n"
    "  set_target_properties(Snappy::snappy PROPERTIES\n"
    "    IMPORTED_LOCATION \"${HOGD_SNAPPY_LIBRARY}\")\n"
    "endif()\n")

  # Subdirectories reuse these OpenSSL targets. The static libcrypto also needs
  # the libraries `pkg-config --static --libs libcrypto` lists. FindOpenSSL
  # adds some of them to both targets by bare name, and the linker resolves a
  # bare zstd to libzstd.so, so replace it with the static library.
  set(OPENSSL_USE_STATIC_LIBS TRUE)
  find_package(OpenSSL REQUIRED)
  find_package(ZLIB REQUIRED)
  find_library(HOGD_ZSTD_LIBRARY zstd REQUIRED)
  find_library(HOGD_JITTERENTROPY_LIBRARY jitterentropy REQUIRED)
  foreach(hogd_openssl_target IN ITEMS OpenSSL::SSL OpenSSL::Crypto)
    get_target_property(hogd_openssl_deps ${hogd_openssl_target} INTERFACE_LINK_LIBRARIES)
    if(hogd_openssl_deps)
      list(TRANSFORM hogd_openssl_deps REPLACE "^zstd$" "${HOGD_ZSTD_LIBRARY}")
      set_property(TARGET ${hogd_openssl_target}
        PROPERTY INTERFACE_LINK_LIBRARIES ${hogd_openssl_deps})
    endif()
  endforeach()
  set_property(TARGET OpenSSL::Crypto APPEND PROPERTY INTERFACE_LINK_LIBRARIES
    ZLIB::ZLIB "${HOGD_ZSTD_LIBRARY}" "${HOGD_JITTERENTROPY_LIBRARY}")
endif()

message(STATUS "Using CMAKE_C_FLAGS: ${CMAKE_C_FLAGS}")
message(STATUS "Using CMAKE_CXX_FLAGS: ${CMAKE_CXX_FLAGS}")

set(CMAKE_C_FLAGS_DEBUG "-DDEBUG -O0 -g")
# Frame pointers default on for profiling; -DHOGD_FRAME_POINTERS=OFF for benchmark comparisons.
# Debug info defaults off because it multiplies per-TU compile memory; the release
# workflow sets -DHOGD_RELEASE_DEBUGINFO=ON to ship split debuginfo.
set(CMAKE_C_FLAGS_RELEASE "-DNDEBUG -O3")
set(CMAKE_CXX_FLAGS_DEBUG "-DDEBUG -O0 -g")
set(CMAKE_CXX_FLAGS_RELEASE "-DNDEBUG -O3")
if(HOGD_RELEASE_DEBUGINFO)
  string(APPEND CMAKE_C_FLAGS_RELEASE " -g")
  string(APPEND CMAKE_CXX_FLAGS_RELEASE " -g")
endif()
if(HOGD_FRAME_POINTERS)
  string(APPEND CMAKE_C_FLAGS_RELEASE " -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer")
  string(APPEND CMAKE_CXX_FLAGS_RELEASE " -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer")
  # Except the rv32 threaded interpreter. Its handlers tail-call one another
  # once per guest instruction, so a frame setup in a handler is paid on every
  # dispatch of it. Targets that instantiate the dispatch chain add
  # HOGD_RV32_INTERPRETER_COMPILE_OPTIONS; target options follow the global
  # flags, so the later -fomit-frame-pointer wins, leaf frames included, under
  # both GCC and Clang. Samples inside those targets still name the right
  # function, but frame-pointer unwinding through them can stop short of the
  # real callers.
  set(HOGD_RV32_INTERPRETER_COMPILE_OPTIONS $<$<CONFIG:Release>:-fomit-frame-pointer>)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_link_options("$<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,EXECUTABLE>:-Wl,--build-id=sha1>")
endif()

message(STATUS "Using CMAKE_C_FLAGS_DEBUG: ${CMAKE_C_FLAGS_DEBUG}")
message(STATUS "HOGD_FRAME_POINTERS: ${HOGD_FRAME_POINTERS}")
message(STATUS "HOGD_RELEASE_DEBUGINFO: ${HOGD_RELEASE_DEBUGINFO}")
message(STATUS "Using CMAKE_C_FLAGS_RELEASE: ${CMAKE_C_FLAGS_RELEASE}")
message(STATUS "Using CMAKE_CXX_FLAGS_DEBUG: ${CMAKE_CXX_FLAGS_DEBUG}")
message(STATUS "Using CMAKE_CXX_FLAGS_RELEASE: ${CMAKE_CXX_FLAGS_RELEASE}")

include(cmake/stacktrace.cmake)

# Where to place generated headers
set(BUILT_HEADERS_DIR "${CMAKE_CURRENT_BINARY_DIR}/built_headers")
file(MAKE_DIRECTORY "${BUILT_HEADERS_DIR}")

set(HOGD_BUILT_HEADERS_DIR "${BUILT_HEADERS_DIR}/hogd")
file(MAKE_DIRECTORY "${HOGD_BUILT_HEADERS_DIR}")

include(cmake/repro.cmake)

generate_cmake_repro_string(CMAKE_REPRO_COMMAND)

# === Interface target that exposes the header and enforces the dep ===
add_library(built_headers_interface INTERFACE)
# Only this target provides the include dir where the header lives:
target_include_directories(built_headers_interface INTERFACE "${BUILT_HEADERS_DIR}")

include(CheckIPOSupported)
check_ipo_supported()

# Enable GoogleTest (Google's unit testing library)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
option(INSTALL_GTEST "" OFF)
add_subdirectory(external/googletest)
if(NOT HOGD_EXCEPTIONS)
  # Otherwise gtest could catch an exception that had already passed through
  # hogd code without running its destructors.
  foreach(target gtest gtest_main gmock gmock_main)
    target_compile_options(${target} PRIVATE -fno-exceptions)
  endforeach()
endif()
set(GOOGLETEST_PATH "${CMAKE_CURRENT_SOURCE_DIR}/external/googletest"
  CACHE PATH "Path to googletest" FORCE)
enable_testing()
include(GoogleTest)
include(cmake/hogd_tests.cmake)

# When enabled, test commands are prefixed with a wrapper that captures gdb
# backtraces on timeout (instead of ctest's silent SIGKILL).
option(CRASHDUMP_ON_TIMEOUT
  "Wrap test commands with gdb-backtrace-on-timeout for diagnostics" OFF)
if(CRASHDUMP_ON_TIMEOUT)
  set(CRASHDUMP_WRAPPER "${CMAKE_SOURCE_DIR}/scripts/ci-crashdump-wrapper.sh")
endif()

# Note: One can extract the include directory from the gtest library
# with the following snippet:
#add_library(gtest_headers INTERFACE)
#target_include_directories(gtest_headers INTERFACE
#    ${gtest_SOURCE_DIR}/include
#)
# This may slightly improves build parallelism (the base/crypto tests don't need to wait
# to start building for the gtest library to build) depending on gtest_headers causes all sorts
# of false-positive clang-tidy errors.


# Enable performance (Google's benchmarking library)
# BENCHMARK_ENABLE_TESTING enables the tests on the google benchmark library.
option(BENCHMARK_ENABLE_TESTING "" OFF)
# Disable -Werror inside benchmark: newer Clang emits -Wc2y-extensions for
# __COUNTER__ which is outside our control.
option(BENCHMARK_ENABLE_WERROR "" OFF)

# BUILD_BENCHMARKS turns on or off the hogd benchmarks
option(BUILD_BENCHMARKS "" ON)

if(BUILD_BENCHMARKS)
add_subdirectory(external/benchmark)
# Suppress -Wc2y-extensions from Clang ≥22 on benchmark.h's __COUNTER__ usage.
target_compile_options(benchmark PRIVATE -Wno-c2y-extensions)
target_compile_options(benchmark_main PRIVATE -Wno-c2y-extensions)
set(BENCHMARK_PATH "${CMAKE_CURRENT_SOURCE_DIR}/external/benchmark"
  CACHE PATH "Path to Google benchmark" FORCE)
endif()

# Enable crc32c (Google's CRC library)
option(CRC32C_BUILD_TESTS "" OFF)
option(CRC32C_BUILD_BENCHMARKS "" OFF)
option(CRC32C_USE_GLOG "" OFF)
option(CRC32C_INSTALL "" OFF)
add_subdirectory(external/crc32c)

# Enable blake3
add_subdirectory(external/blake3/c)

# Detect number of cores - only needed for make-based ExternalProject
include(ProcessorCount)
ProcessorCount(N)

if(CMAKE_BUILD_TYPE STREQUAL "Release")
set(EXTERNAL_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_RELEASE}")
set(EXTERNAL_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_RELEASE}")
else()
set(EXTERNAL_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_DEBUG}")
set(EXTERNAL_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_DEBUG}")
endif()

# Related to how dependencies are tracked in ExternalProject_Add_StepTargets
cmake_policy(SET CMP0114 NEW)

if (HAS_CI_FAIL_LOG)
  set_property(GLOBAL PROPERTY RULE_LAUNCH_COMPILE "${CMAKE_SOURCE_DIR}/cmake/fail_wrapper.sh ${ENABLE_CI_FAIL_LOG}")
  set_property(GLOBAL PROPERTY RULE_LAUNCH_LINK    "${CMAKE_SOURCE_DIR}/cmake/fail_wrapper.sh ${ENABLE_CI_FAIL_LOG}")
  set(HOGD_RULE_LAUNCH_COMPILE "${CMAKE_SOURCE_DIR}/cmake/fail_wrapper.sh ${ENABLE_CI_FAIL_LOG}")
  set(HOGD_RULE_LAUNCH_LINK "${CMAKE_SOURCE_DIR}/cmake/fail_wrapper.sh ${ENABLE_CI_FAIL_LOG}")
else()
  set(HOGD_RULE_LAUNCH_COMPILE "")
  set(HOGD_RULE_LAUNCH_LINK "")
endif()


# Enable x23
set(X23_MAKE_ALL_DEPEND_ON_TESTS ON)
set(X23_EXCEPTIONS ${HOGD_EXCEPTIONS})
add_subdirectory(x23)
# x23c runs during the build to generate XDR bindings. The server CPU target
# must not make this host tool require Zen 5 instructions on the CI runner.
if(BUILD_ARCHITECTURE STREQUAL "znver5")
  target_compile_options(x23c PRIVATE -march=x86-64-v2)
endif()
include_directories(${X23_SOURCE_DIR} ${X23_BINARY_DIR})

option(RUST_TSAN
    "Build Rust crates with ThreadSanitizer instrumentation. Requires \
the nightly toolchain and the rust-src component. Pair with a C++ build \
that has -fsanitize=thread; libtsan is shared across the two."
    OFF)

# Enable Corrosion
# The rust toolchain must be set FIRST!
#
# -Zsanitizer=thread and -Zbuild-std (both needed to make Rust visible
# to TSAN) are nightly-only, so RUST_TSAN forces the toolchain to
# nightly here. Corrosion derives the cargo target triple from whatever
# rustc resolves under this toolchain, so the target follows the host
# architecture automatically.
if(RUST_TSAN)
    set(Rust_TOOLCHAIN "nightly" CACHE STRING "Rust toolchain to use" FORCE)
    message(STATUS "RUST_TSAN=ON: forcing Rust_TOOLCHAIN=nightly")
endif()
set(Rust_TOOLCHAIN "1.96.0" CACHE STRING "Rust toolchain to use")
add_subdirectory(external/corrosion)
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/external/corrosion/cmake")
include(Corrosion)
message(STATUS "Rust version: ${Rust_VERSION}")
if(HOGD_STATIC_DEPS)
  # -static-libgcc already links the unwinder that Rust's standard library
  # asks for as gcc_s.
  list(REMOVE_ITEM Rust_CARGO_TARGET_LINK_NATIVE_LIBS gcc_s)
endif()

# Enable model-checker
add_subdirectory(external/model-checker)
set(MODEL_CHECKER_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/model-checker")
include_directories(${MODEL_CHECKER_SOURCE_DIR})

# Enable rocksdb
# Disable tests and tools
set(WITH_TESTS OFF CACHE BOOL "" FORCE)
set(WITH_GTEST OFF CACHE BOOL "" FORCE)
set(WITH_GFLAGS OFF CACHE BOOL "" FORCE)
set(WITH_BENCHMARK_TOOLS OFF CACHE BOOL "" FORCE)
set(WITH_TOOLS OFF CACHE BOOL "" FORCE)
set(WITH_CORE_TOOLS OFF CACHE BOOL "" FORCE)
set(ROCKSDB_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(FAIL_ON_WARNINGS OFF CACHE BOOL "" FORCE)
# Performance optimizations
if(CMAKE_BUILD_TYPE STREQUAL "Release")
  set(USE_RTTI OFF CACHE BOOL "" FORCE)
else()
  # Required in debug builds: rocksdb uses dynamic_cast in assertions.
  set(USE_RTTI ON CACHE BOOL "" FORCE)
endif()

# Keep RocksDB on the same portable CPU baseline as the rest of hogd. RocksDB's
# PORTABLE=OFF path injects -march=native, which can leak AVX-512 into release
# artifacts built on AVX-512-capable runners.
set(PORTABLE ON CACHE BOOL "" FORCE)
set(FORCE_SSE42 ON CACHE BOOL "" FORCE)  # Enable SSE4.2 (modern CPUs)
# Compression support (all fast and commonly available)
set(WITH_SNAPPY ON CACHE BOOL "" FORCE)
set(WITH_LZ4 ON CACHE BOOL "" FORCE)
set(WITH_ZSTD ON CACHE BOOL "" FORCE)
set(WITH_ZLIB ON CACHE BOOL "" FORCE)
set(WITH_BZ2 ON CACHE BOOL "" FORCE)
# Set variables for config.h
set(ROCKSDB_WITH_SNAPPY ${WITH_SNAPPY})
set(ROCKSDB_WITH_LZ4 ${WITH_LZ4})
set(ROCKSDB_WITH_ZSTD ${WITH_ZSTD})
set(ROCKSDB_WITH_ZLIB ${WITH_ZLIB})
set(ROCKSDB_WITH_BZ2 ${WITH_BZ2})
message(STATUS "ROCKSDB_WITH_SNAPPY: ${ROCKSDB_WITH_SNAPPY}")
message(STATUS "ROCKSDB_WITH_LZ4: ${ROCKSDB_WITH_LZ4}")
message(STATUS "ROCKSDB_WITH_ZSTD: ${ROCKSDB_WITH_ZSTD}")
message(STATUS "ROCKSDB_WITH_ZLIB: ${ROCKSDB_WITH_ZLIB}")
message(STATUS "ROCKSDB_WITH_BZ2: ${ROCKSDB_WITH_BZ2}")
# Memory allocator (jemalloc is faster than system malloc)
set(WITH_JEMALLOC ON CACHE BOOL "Build RocksDB with jemalloc")
set(HOGD_SANITIZER_FLAGS
    "${CMAKE_C_FLAGS} ${CMAKE_CXX_FLAGS} ${CMAKE_EXE_LINKER_FLAGS} ${CMAKE_SHARED_LINKER_FLAGS} ${CMAKE_MODULE_LINKER_FLAGS}")
string(FIND "${HOGD_SANITIZER_FLAGS}" "-fsanitize=address" HOGD_ASAN_FLAG_POS)
if(WITH_JEMALLOC AND NOT HOGD_ASAN_FLAG_POS EQUAL -1)
  message(WARNING
      "WITH_JEMALLOC=ON with -fsanitize=address may cause AddressSanitizer "
      "violations during process initialization. Consider -DWITH_JEMALLOC=OFF.")
endif()
# Fix for macOS/LLVM: atomic operations are built-in, no need for -latomic
set(BUILTIN_ATOMIC ON CACHE BOOL "" FORCE)
add_subdirectory(external/rocksdb EXCLUDE_FROM_ALL)
if(APPLE)
  # The pinned RocksDB logger uses free() without including stdlib.h.
  set_property(SOURCE external/rocksdb/util/stderr_logger.cc
    DIRECTORY external/rocksdb APPEND PROPERTY COMPILE_OPTIONS
    -include "${CMAKE_CURRENT_SOURCE_DIR}/cmake/rocksdb_stdlib.h")
endif()
# The pinned RocksDB calls LZ4_resetStreamHC, which lz4 1.11 deprecates (an
# error under -Werror). This is lz4's own switch for dropping the attribute;
# remove it once RocksDB stops calling LZ4_resetStreamHC.
target_compile_definitions(rocksdb PRIVATE LZ4_DISABLE_DEPRECATE_WARNINGS)
# RocksDB's CMakeLists globally installs ccache as RULE_LAUNCH_* when ccache is
# present. The wrapper already configures ccache through CMAKE_*_COMPILER_LAUNCHER,
# and leaving both enabled generates nested `ccache ccache ...` Ninja commands.
set_property(GLOBAL PROPERTY RULE_LAUNCH_COMPILE "${HOGD_RULE_LAUNCH_COMPILE}")
set_property(GLOBAL PROPERTY RULE_LAUNCH_LINK "${HOGD_RULE_LAUNCH_LINK}")
set(ROCKSDB_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/rocksdb/include")
# The first directory stands in for a RocksDB header that throws.
include_directories(
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rocksdb_no_exceptions
  ${ROCKSDB_SOURCE_DIR})

configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake/config.h.in
  ${HOGD_BUILT_HEADERS_DIR}/config.h
  @ONLY
)
configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake/build_config.h.in
  ${HOGD_BUILT_HEADERS_DIR}/build_config.h
  @ONLY
)

if(NOT HOGD_EXCEPTIONS)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>)
endif()

add_subdirectory(built_contracts)

# Finally, enable hogd's own code
include_directories(${CMAKE_SOURCE_DIR})

# Set after externals so try_compile/try_run checks are unaffected.
# CMAKE_CROSSCOMPILING_EMULATOR initializes CROSSCOMPILING_EMULATOR on new
# targets, which gtest_discover_tests uses to prefix test commands.
if(CRASHDUMP_ON_TIMEOUT)
  message(STATUS "CRASHDUMP_ON_TIMEOUT: wrapping hogd tests with ${CRASHDUMP_WRAPPER}")
  set(CMAKE_CROSSCOMPILING ON)
  set(CMAKE_CROSSCOMPILING_EMULATOR "${CRASHDUMP_WRAPPER}")
endif()

add_subdirectory(hogd)

if(BUILD_BENCHMARKS)
  # Aggregate target: build and run every in-process (server-free) benchmark in
  # sequence -- `cmake --build build --target local_benchmarks`. These need no
  # bench_server / coordinator, unlike payments_bench / fibonacci_*only.
  add_custom_target(local_benchmarks
    COMMAND $<TARGET_FILE:rv32_vm_bench>
    COMMAND $<TARGET_FILE:payments_exec_bench>
    COMMAND $<TARGET_FILE:erc20_experiment_bench>
    USES_TERMINAL
    VERBATIM
    COMMENT "Running all local (in-process) benchmarks")
  add_dependencies(local_benchmarks
    rv32_vm_bench
    payments_exec_bench
    erc20_experiment_bench)
endif()
