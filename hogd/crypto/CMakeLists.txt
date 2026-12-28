# create crypto module library
# Note: rust crypto is now built via the main rust workspace

add_library(crypto_interface INTERFACE)
target_link_libraries(crypto_interface
  INTERFACE
  protocol
  crc32c
  blake3
  OpenSSL::SSL
  OpenSSL::Crypto
)

target_include_directories(crypto_interface
  INTERFACE
  ${CMAKE_BINARY_DIR}
)

add_dependencies(
  crypto_interface 
  generate_crypto_ffi_h
)

# ML-DSA (FIPS 204) comes from mldsa-native, the external/mldsa-native
# submodule. Upstream ships no build for consumers, so hogd compiles its
# single-file build, mldsa_native.c, configured by MLD_CONFIG_* definitions:
# once for production and once for tests.
set(MLDSA_NATIVE_DIR ${CMAKE_SOURCE_DIR}/external/mldsa-native/mldsa)

# ML-DSA-65 verification, linked into crypto (mldsa.h). Key generation and
# signing are compiled out.
set(MLDSA_NATIVE_VERIFY_BASE_CONFIG
  MLD_CONFIG_PARAMETER_SET=65
  MLD_CONFIG_NO_KEYPAIR_API
  MLD_CONFIG_NO_SIGN_API
  MLD_CONFIG_NO_RANDOMIZED_API
)
set(MLDSA_NATIVE_VERIFY_CONFIG
  ${MLDSA_NATIVE_VERIFY_BASE_CONFIG}
  MLD_CONFIG_NAMESPACE_PREFIX=hogd_mldsa65
)
# On x86_64, verification uses mldsa-native's AVX2 arithmetic and FIPS 202
# backends when the target CPU has AVX2. mldsa-native picks them at compile
# time from __AVX2__, so BUILD_ARCHITECTURE decides: the znver5 release gets
# them, the x86-64-v2 release keeps the portable C code. Both must accept the
# same signatures, or validators on the two builds disagree on blocks:
# crypto_test checks the two against each other (mldsa_portable below), and
# mldsa_diff checks this build against Go's crypto/mldsa. Other architectures
# build the portable code only. HOGD_MLDSA_NATIVE=OFF builds the portable code
# on any CPU, for example to benchmark it.
option(HOGD_MLDSA_NATIVE
  "On x86_64, verify ML-DSA with mldsa-native's AVX2 backends if BUILD_ARCHITECTURE has AVX2" ON)
set(MLDSA_NATIVE_VERIFY_SOURCES ${MLDSA_NATIVE_DIR}/mldsa_native.c)
if(HOGD_MLDSA_NATIVE AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
  enable_language(ASM)
  list(APPEND MLDSA_NATIVE_VERIFY_CONFIG
    MLD_CONFIG_USE_NATIVE_BACKEND_ARITH
    MLD_CONFIG_USE_NATIVE_BACKEND_FIPS202
  )
  list(APPEND MLDSA_NATIVE_VERIFY_SOURCES ${MLDSA_NATIVE_DIR}/mldsa_native_asm.S)
endif()
add_library(mldsa_native_verify STATIC ${MLDSA_NATIVE_VERIFY_SOURCES})
target_include_directories(mldsa_native_verify PRIVATE ${MLDSA_NATIVE_DIR})
target_compile_definitions(mldsa_native_verify
  PRIVATE ${MLDSA_NATIVE_VERIFY_CONFIG}
)
# The assembly must see the same __AVX2__ as the C code. CMAKE_C_FLAGS carries
# -march (and any -m flags from CFLAGS); CMAKE_ASM_FLAGS does not. A mismatch
# fails at link time.
separate_arguments(MLDSA_NATIVE_C_FLAGS NATIVE_COMMAND "${CMAKE_C_FLAGS}")
target_compile_options(mldsa_native_verify
  PRIVATE "$<$<COMPILE_LANGUAGE:ASM>:${MLDSA_NATIVE_C_FLAGS}>"
)

# The portable C code under another prefix, for crypto_test to check the build
# above against (mldsa_portable.h). Tests only.
add_library(mldsa_native_verify_portable STATIC ${MLDSA_NATIVE_DIR}/mldsa_native.c)
target_include_directories(mldsa_native_verify_portable PRIVATE ${MLDSA_NATIVE_DIR})
set(MLDSA_NATIVE_PORTABLE_CONFIG
  ${MLDSA_NATIVE_VERIFY_BASE_CONFIG}
  MLD_CONFIG_NAMESPACE_PREFIX=hogd_mldsa65_portable
)
target_compile_definitions(mldsa_native_verify_portable
  PRIVATE ${MLDSA_NATIVE_PORTABLE_CONFIG}
)
add_library(mldsa_portable STATIC mldsa_portable.cc)
target_include_directories(mldsa_portable PRIVATE ${MLDSA_NATIVE_DIR})
target_compile_definitions(mldsa_portable PRIVATE ${MLDSA_NATIVE_PORTABLE_CONFIG})
target_link_libraries(mldsa_portable crypto crypto_interface mldsa_native_verify_portable)

# ML-DSA-65 key generation and signing from caller-supplied randomness, for
# tests and benchmarks only (mldsa_signer.h). Production targets must not link
# this.
set(MLDSA_NATIVE_SIGNER_CONFIG
  MLD_CONFIG_PARAMETER_SET=65
  MLD_CONFIG_NAMESPACE_PREFIX=hogd_mldsa65_signer
  MLD_CONFIG_CORE_API_ONLY
  MLD_CONFIG_NO_VERIFY_API
  MLD_CONFIG_NO_RANDOMIZED_API
)
add_library(mldsa_native_signer STATIC ${MLDSA_NATIVE_DIR}/mldsa_native.c)
target_include_directories(mldsa_native_signer PRIVATE ${MLDSA_NATIVE_DIR})
target_compile_definitions(mldsa_native_signer
  PRIVATE ${MLDSA_NATIVE_SIGNER_CONFIG}
)

add_library(crypto_objects OBJECT crypto.cc mldsa.cc)
target_link_libraries(crypto_objects crypto_interface)
# mldsa.cc includes mldsa_native.h, which must see mldsa_native_verify's
# configuration.
target_include_directories(crypto_objects PRIVATE ${MLDSA_NATIVE_DIR})
target_compile_definitions(crypto_objects
  PRIVATE ${MLDSA_NATIVE_VERIFY_CONFIG}
)

add_library(
  crypto
  $<TARGET_OBJECTS:crypto_objects>
)

target_include_directories(crypto
  INTERFACE
  ${CMAKE_BINARY_DIR}
)

find_package(OpenSSL REQUIRED)
target_link_libraries(
  crypto
  protocol
  crc32c
  OpenSSL::SSL
  OpenSSL::Crypto
  blake3
  mldsa_native_verify
  unified_lib
)

# ML-DSA key generation and signing (mldsa_signer.h), for tests and benchmarks
# only. Production targets must not link this.
add_library(mldsa_signer STATIC mldsa_signer.cc)
target_include_directories(mldsa_signer PRIVATE ${MLDSA_NATIVE_DIR})
target_compile_definitions(mldsa_signer PRIVATE ${MLDSA_NATIVE_SIGNER_CONFIG})
target_link_libraries(
  mldsa_signer
  crypto
  crypto_interface
  mldsa_native_signer
)

# mldsa_oracle runs hogd's ML-DSA-65 for the differential test against Go's
# crypto/mldsa in mldsa_diff/, and checks the portable code against it. It
# links the test-only signer, so it is a test tool and must never ship.
add_executable(mldsa_oracle mldsa_oracle.cc)
target_link_libraries(mldsa_oracle crypto mldsa_signer mldsa_portable)

add_library(
  crypto_test_objects OBJECT 
  crypto_test.cc
  ed25519_edge_cases.cc
  mldsa_test.cc
)
target_link_libraries(
  crypto_test_objects 
  crypto_interface
  OpenSSL::SSL
  OpenSSL::Crypto
  GTest::gtest
)
target_compile_definitions(
  crypto_test_objects
  PRIVATE
  HOGD_WYCHEPROOF_DIR="${CMAKE_SOURCE_DIR}/external/wycheproof/testvectors_v1"
)

# create crypto module test binary
add_executable(
  crypto_test
  $<TARGET_OBJECTS:crypto_test_objects>
)

target_link_libraries(
  crypto_test
  hogd
  mldsa_signer
  mldsa_portable
  GTest::gtest
)
hogd_discover_tests(crypto_test)

if(BUILD_BENCHMARKS)
  # create crypto module benchmark binary
  add_executable(
    crypto_bench
    crypto_bench.cc
  )
  target_link_libraries(
    crypto_bench
    crypto
    mldsa_signer
    benchmark::benchmark
  )

  if(CMAKE_BUILD_TYPE STREQUAL "Release")
    set_property(TARGET crypto_bench PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
  endif()
endif()
