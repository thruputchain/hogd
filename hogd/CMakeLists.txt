# Build each shared module
add_subdirectory(base)
add_subdirectory(container)
add_subdirectory(rust)
add_subdirectory(crypto)
add_subdirectory(db_shard_routing)
add_subdirectory(hog_event)
add_subdirectory(http)
add_subdirectory(metrics)
add_subdirectory(storage_cost)
add_subdirectory(syscall_spec)
add_subdirectory(xdr)
add_subdirectory(genesis)
add_subdirectory(loadgen)
add_subdirectory(auth_claim)
add_subdirectory(hog_auth)

# Generate version.c at build time so git state changes in hogd/protocol do not
# require a fresh configure step or manual deletion of the old output.
#
# Define the custom command in the same directory scope as the hogd target so
# CMake recognizes the source as generated during a clean configure in CI.
set(HOGD_VERSION_C "${CMAKE_BINARY_DIR}/hogd/version.c")
add_custom_target(
  hogd_version_c
  BYPRODUCTS ${HOGD_VERSION_C}
  COMMAND
    ${CMAKE_COMMAND}
    -DPROJECT_VERSION=${PROJECT_VERSION}
    -DCMAKE_REPRO_COMMAND=${CMAKE_REPRO_COMMAND}
    -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
    -DVERSION_TEMPLATE=${CMAKE_SOURCE_DIR}/cmake/version.c.in
    -DVERSION_OUTPUT=${HOGD_VERSION_C}
    -P ${CMAKE_SOURCE_DIR}/cmake/write_version_c.cmake
  DEPENDS
    ${CMAKE_SOURCE_DIR}/cmake/write_version_c.cmake
    ${CMAKE_SOURCE_DIR}/cmake/version.c.in
    ${CMAKE_SOURCE_DIR}/cmake/repro.cmake
  VERBATIM)
set_source_files_properties(${HOGD_VERSION_C} PROPERTIES GENERATED TRUE)

# Compile protocol/program-digests.json into a lookup table at build time, so
# moving the protocol submodule regenerates it without a fresh configure.
# Defined in this directory scope for the same reason as version.c above.
set(HOGD_PROGRAM_DIGESTS_JSON "${CMAKE_SOURCE_DIR}/protocol/program-digests.json")
set(HOGD_PROGRAM_DIGESTS_CC "${CMAKE_BINARY_DIR}/hogd/program_digests.cc")
add_custom_command(
  OUTPUT ${HOGD_PROGRAM_DIGESTS_CC}
  COMMAND
    ${CMAKE_COMMAND}
    -DDIGESTS_JSON=${HOGD_PROGRAM_DIGESTS_JSON}
    -DDIGESTS_TEMPLATE=${CMAKE_SOURCE_DIR}/cmake/program_digests.cc.in
    -DDIGESTS_OUTPUT=${HOGD_PROGRAM_DIGESTS_CC}
    -P ${CMAKE_SOURCE_DIR}/cmake/write_program_digests_cc.cmake
  DEPENDS
    ${HOGD_PROGRAM_DIGESTS_JSON}
    ${CMAKE_SOURCE_DIR}/cmake/write_program_digests_cc.cmake
    ${CMAKE_SOURCE_DIR}/cmake/program_digests.cc.in
  COMMENT "Generating program_digests.cc from protocol/program-digests.json"
  VERBATIM)

# Then combine them into the hogd library (used by all executables below)
add_library(
  hogd
  init.cc
  shape_intro.cc
  ${HOGD_VERSION_C}
  ${HOGD_PROGRAM_DIGESTS_CC}
)
add_dependencies(hogd hogd_version_c)
add_library(hogd_interface INTERFACE)
target_link_libraries(
  hogd_interface INTERFACE
  built_headers_interface
  crypto_interface
  protocol
)

target_link_libraries(
  hogd
  base
  crypto
  hogd_interface
)

add_executable(
  shape_intro_test
  shape_intro_test.cc
)
target_link_libraries(
  shape_intro_test
  hogd
  GTest::gtest_main
)
hogd_discover_tests(shape_intro_test)

# Additional libraries that are not included by default (i.e., in hogd library)
add_subdirectory(ramdb)
add_subdirectory(hog_indexer)
add_subdirectory(block_explorer)
# add_subdirectory(rpc)

# Finally, build the database, executor, and mempool executables
add_subdirectory(hog_db)
add_subdirectory(hog_exec)
add_subdirectory(hog_mempool)
add_subdirectory(devnode)

# Build utilities
add_subdirectory(utils)

# Build module for mock contract tests
if (ENABLE_TEST_FFI)
  add_subdirectory(test_ffi)
endif()

add_custom_target(tidy_targets)
add_dependencies(
  tidy_targets
  all_contract_headers
  protocol
  x23
  hogd_interface
  components_library_exception
  generate_syscall_inner_h
  generate_syscall_meta_h
  generate_crypto_ffi_h
  roundtrip_hh
  xdrtest
)
