# Header-only routing of keys to hogdb shards. Components include
# hogd/db_shard_routing/shard_routing.h directly.

add_executable(
  db_shard_routing_test
  shard_routing_test.cc
)
target_link_libraries(
  db_shard_routing_test
  hogd
  GTest::gtest_main
)
hogd_discover_tests(db_shard_routing_test)
