# main() for hog_exec's test binaries: hogd_init, the hog_exec metrics, then
# RUN_ALL_TESTS. Link it into a test executable like a library.
add_library(hog_exec_test_main OBJECT test_main.cc)
target_link_libraries(hog_exec_test_main PRIVATE GTest::gtest hogd_interface)

# Build hog_exec modules
add_subdirectory(common)
add_subdirectory(components)
add_subdirectory(runtime)
add_subdirectory(interface)
add_subdirectory(bench)
add_subdirectory(precompiles)
add_subdirectory(contract_tests)

# Build the frontend executor (hog_exec) executable
add_executable(
  hog-exec
  hog_exec.cc
)
target_link_libraries(
  hog-exec
  exec_interface
  metrics
  http
  hogd
  runtime
  precompiles
)
