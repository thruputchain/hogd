add_subdirectory(test_support)

# create base module library
add_library(
  base_objects OBJECT
  init.cc
  io.cc
  json.cc
  log.cc
  os.cc
  status.cc
  string.cc
)
target_link_libraries(
  base_objects
  built_headers_interface
  protocol
)
add_library(base STATIC $<TARGET_OBJECTS:base_objects>)

target_link_libraries(
  base
  x23
)

add_library(base_test_objects OBJECT
  ansi_color_test.cc
  arc_test.cc
  atomic_test.cc
  base_test.cc
  base58_test.cc
  bits_test.cc
  block_id_test.cc
  chunk_items_test.cc
  chunk_run_assembler_test.cc
  chunk_run_sender_test.cc
  chunked_vector_test.cc
  cli_test.cc
  cpputil_test.cc
  io_test.cc
  json_test.cc
  log_test.cc
  network_config_params_test.cc
  os_test.cc
  perthread_arc_test.cc
  perthread_test.cc
  rc_bytes_test.cc
  rc_test.cc
  rpc_client_test.cc
  status_test.cc
  string_test.cc
  thread_checked_mutex_test.cc
  time_test.cc
  unique_function_test.cc
  wide_integral_test.cc
  wide_math_test.cc
  worker_pool_test.cc
  xdr_util_test.cc
)
target_link_libraries(
  base_test_objects
  GTest::gtest
  built_headers_interface
  protocol
)

# create base module test binary
add_executable(
  base_test
  $<TARGET_OBJECTS:base_test_objects>
  $<TARGET_OBJECTS:alloc_fault_test_support>
)

target_link_libraries(
  base_test
  hogd
  GTest::gtest
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_options(base_test PRIVATE -Wl,--wrap=connect)
endif()
hogd_discover_tests(base_test)

if(BUILD_BENCHMARKS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(
    io_bench
    io_bench.cc
  )
  target_link_libraries(
    io_bench
    hogd
    benchmark::benchmark
  )

  if(CMAKE_BUILD_TYPE STREQUAL "Release")
    set_property(TARGET io_bench PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
  endif()
endif()
