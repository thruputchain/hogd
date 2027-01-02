add_subdirectory(crypto)
add_subdirectory(ramdb_ffi)

# The version check enforces that the toolchain we configured matches
# the pin in rust-toolchain.toml. RUST_TSAN intentionally bypasses that
# pin to switch to nightly, so the check would fail in that mode.
if(NOT RUST_TSAN)
    include(cmake/check_rust_version.cmake)
else()
    message(STATUS
        "RUST_TSAN=ON: skipping rust-toolchain.toml version check "
        "(nightly toolchain override is intentional)")
endif()

option(HOGD_USE_SCCACHE "Cache native Rust compilation with sccache when installed" ON)
if(HOGD_USE_SCCACHE)
    find_program(SCCACHE_EXECUTABLE sccache)
endif()
set(HOGD_RUST_ENV CARGO_NET_OFFLINE=true)
if(HOGD_USE_SCCACHE AND SCCACHE_EXECUTABLE)
    message(STATUS "sccache found: ${SCCACHE_EXECUTABLE}")
    execute_process(
        COMMAND bash "${PROJECT_SOURCE_DIR}/scripts/sccache-env.sh" --print-env
        RESULT_VARIABLE sccache_env_status
        OUTPUT_VARIABLE sccache_env
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(NOT sccache_env_status EQUAL 0)
        message(FATAL_ERROR "Could not configure the Rust compiler cache")
    endif()
    string(REPLACE ";" "\\;" sccache_env "${sccache_env}")
    string(REPLACE "\n" ";" sccache_env "${sccache_env}")
    list(APPEND HOGD_RUST_ENV
        "RUSTC_WRAPPER=${SCCACHE_EXECUTABLE}"
        CARGO_INCREMENTAL=0
        ${sccache_env}
    )
else()
    message(STATUS "sccache disabled or not installed - Rust builds will not use caching")
    if(NOT HOGD_USE_SCCACHE)
        list(APPEND HOGD_RUST_ENV "RUSTC_WRAPPER=")
    endif()
endif()

# Import targets defined in the workspace manifest `Cargo.toml` file
corrosion_import_crate(MANIFEST_PATH ./Cargo.toml CRATES unified_lib CRATE_TYPES staticlib LOCKED FROZEN)
# To enable an online build, set CARGO_NET_GIT_FETCH_WITH_CLI=true and remove CARGO_NET_OFFLINE=true
corrosion_set_env_vars(unified_lib ${HOGD_RUST_ENV})
set(HOGD_RUST_FLAGS "-C target-cpu=${RUST_BUILD_CPU}")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    # SHA-NI instructions only have legacy-SSE encodings. When the target CPU
    # (native, znver5, ...) has them, LLVM can inline sha2's SHA-NI code into
    # functions that have dirtied the upper halves of the AVX registers, and
    # Intel CPUs then charge an SSE/AVX transition on every SHA instruction
    # (one-shot SHA-256 of 64 B to 1 KiB measured 50-100x slower on an Intel
    # Xeon with target-cpu=native). Without "sha" in the static target, sha2
    # checks for SHA-NI at run time (cached), and its SHA-NI code stays in a
    # separate function, entered after a vzeroupper.
    list(APPEND HOGD_RUST_FLAGS "-C target-feature=-sha")
endif()
if(HOGD_RELEASE_DEBUGINFO)
    list(APPEND HOGD_RUST_FLAGS "-C debuginfo=line-tables-only")
endif()
if(HOGD_FRAME_POINTERS)
    list(APPEND HOGD_RUST_FLAGS "-C force-frame-pointers=yes")
endif()
corrosion_add_target_rustflags(unified_lib ${HOGD_RUST_FLAGS})
message(STATUS "Rust target CPU: ${RUST_BUILD_CPU}")

# Build list of features to enable
set(FEATURES_TO_ENABLE "")

# Apply features if any are enabled
if(FEATURES_TO_ENABLE)
  corrosion_set_features(unified_lib
      FEATURES
          ${FEATURES_TO_ENABLE}
  )
endif()


# If we want asan:
#
# Use nightly toolchain for Rust builds
#set(CARGO_BUILD_COMMAND "cargo +nightly build")
#set(CARGO_TEST_COMMAND "cargo +nightly test")
#set(CARGO_RUN_COMMAND "cargo +nightly run")

#corrosion_set_env_vars(unified_lib RUSTFLAGS="-Zsanitizer=address")
#corrosion_set_env_vars(unified_lib ASAN_OPTIONS=detect_stack_use_after_return=1:abort_on_error=1)
#corrosion_set_cargo_flags(unified_lib "-Zbuild-std=std,panic_abort")

if(RUST_TSAN)
    # The RUST_TSAN option is declared at top level; the toolchain
    # override to nightly happens there too (Rust_TOOLCHAIN must be set
    # before corrosion is loaded). Corrosion already passes --target on
    # every cargo invocation (Corrosion.cmake ~line 700), so we don't
    # need to inject one here; the host target is derived from the
    # nightly toolchain corrosion is configured with.
    #
    # -Zsanitizer=thread instruments Rust code so atomics, Mutex, and
    # parking_lot-style futex calls emit happens-before edges TSAN can
    # follow. -Zexternal-clangrt leaves the TSAN runtime to the C++ link,
    # which already uses -fsanitize=thread. The workspace profiles use
    # panic=abort, so rebuild libstd with panic_abort. Without -Zbuild-std,
    # std's synchronization primitives stay precompiled-and-unsanitized and
    # TSAN false-flags any Rust-internal synchronization.
    #
    # --cfg=rustix_use_libc forces the `rustix` crate onto its libc backend
    # instead of the Linux `linux_raw` backend it picks by default. This was
    # added for wasmtime, which mmap'd/munmap'd compiled-code objects through
    # rustix: with the raw backend those are inline `syscall` instructions that
    # bypass TSAN's libc munmap interceptor, so freeing a code mmap never
    # cleared its shadow and TSAN reported a stale write/write race when the
    # kernel reused the address. Neither wasmtime nor rustix is in the
    # workspace dependency graph any more, so the cfg is currently inert; it is
    # kept as a no-op guard in case a future dependency pulls rustix back in.
    message(STATUS "RUST_TSAN=ON: enabling Rust ThreadSanitizer instrumentation")
    corrosion_add_target_rustflags(unified_lib
        "-Zsanitizer=thread"
        "-Zexternal-clangrt"
        "--cfg=rustix_use_libc")
    corrosion_set_cargo_flags(unified_lib
        "-Zbuild-std=std,panic_abort")
endif()

# Add cargo tests to ctest
add_test(
  NAME rust_workspace_tests
  COMMAND cargo test --workspace --locked --frozen --offline
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)

# Set environment variables for the test
set_tests_properties(rust_workspace_tests PROPERTIES
  ENVIRONMENT "${HOGD_RUST_ENV}"
)
