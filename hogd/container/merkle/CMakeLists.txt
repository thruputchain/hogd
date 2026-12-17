add_library(
  merkle_objects OBJECT
  node.cc
  merkle_trie.cc
  outbound_tree.cc
  rfc6962.cc
)

target_link_libraries(
  merkle_objects
  hogd_interface
)

add_library(
  merkle
  $<TARGET_OBJECTS:merkle_objects>
)

target_link_libraries(
  merkle
  hogd
)

add_executable(
  hex_array_test
  hex_array_test.cc
)
target_link_libraries(
  hex_array_test
  hogd
  GTest::gtest_main
)
hogd_discover_tests(hex_array_test)

add_executable(
  node_test
  node_test.cc
)
target_link_libraries(
  node_test
  hogd
  merkle
  GTest::gtest_main
)
hogd_discover_tests(node_test)

add_executable(
  merkle_trie_test
  merkle_trie_test.cc
)
target_link_libraries(
  merkle_trie_test
  base
  hogd
  merkle
  GTest::gtest_main
)
hogd_discover_tests(merkle_trie_test)

add_executable(
  rfc6962_test
  rfc6962_test.cc
)
target_link_libraries(
  rfc6962_test
  base
  hogd
  merkle
  GTest::gtest_main
)
hogd_discover_tests(rfc6962_test)

add_executable(
  outbound_tree_test
  outbound_tree_test.cc
)
target_link_libraries(
  outbound_tree_test
  base
  hogd
  merkle
  GTest::gtest_main
)
hogd_discover_tests(outbound_tree_test)

if(BUILD_BENCHMARKS)
  add_executable(
    merkle_trie_bench
    merkle_trie_bench.cc
  )
  target_link_libraries(
    merkle_trie_bench
    base
    hogd
    merkle
    benchmark::benchmark
  )
  if(CMAKE_BUILD_TYPE STREQUAL "Release")
    set_property(TARGET merkle_trie_bench PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
  endif()

  add_executable(
    outbound_tree_bench
    outbound_tree_bench.cc
  )
  target_link_libraries(
    outbound_tree_bench
    base
    hogd
    merkle
    benchmark::benchmark
  )
  if(CMAKE_BUILD_TYPE STREQUAL "Release")
    set_property(TARGET outbound_tree_bench PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
  endif()
endif()