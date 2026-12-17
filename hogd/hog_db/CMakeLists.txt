# Create a hog_db module library

add_library(hog_db_objects OBJECT
  auth_change_subscription_manager.cc
  background_commit_worker.cc
  block_tx.cc
  change_set.cc
  block_id_manager.cc
  item_lock/auth_lock.cc
  item_lock/balance_lock.cc
  item_lock/bytestring_lock.cc
  item_lock/deletion_lock.cc
  item_lock/exclusive_lock.cc
  item_lock/new_contract_lock.cc
  item_lock/new_deployment_lock.cc
  item_lock/nnint128_lock.cc
  item_lock/outbox_lock.cc
  item_lock/replay_cache_lock.cc
  item_lock/retrocausal_queue_lock.cc
  item_lock.cc
  invariant_native_token_age.cc
  invariant_native_token_conservation.cc
  invariant_shard_ownership.cc
  invoke_tx.cc
  item_change.cc
  hog_db_dao.cc
  native_token_age_reconciliation.cc
  recover_to_height.cc
  rpc_context.cc
  rpc_from_auth.cc
  rpc_from_exec.cc
  rpc_from_gateway.cc
  rpc_from_sched.cc
  rust_ramdb.cc
  startup_validation.cc
  status.cc
)
add_dependencies(hog_db_objects generate_ramdb_ffi_h)
target_link_libraries(
  hog_db_objects
  hogd_interface
)

add_library(
  hog_db
  $<TARGET_OBJECTS:hog_db_objects>
)
add_dependencies(hog_db generate_ramdb_ffi_h)

target_link_libraries(
  hog_db
  ramdb
  unified_lib
  hogd
  metrics
  genesis
  storage_cost
)

# Build the backend database (hog_db) executable
add_executable(
  hog-db
  hog_db.cc
)
target_link_libraries(
  hog-db
  hog_db
  metrics
  http
)
add_dependencies(hog-db core_riscv_contracts)

if(BUILD_BENCHMARKS)
  # Build the hog_db_bench executable
  add_executable(
    hog_db_bench
    hog_db_bench.cc
  )
  target_link_libraries(
    hog_db_bench
    hog_db
  )
endif()

# Build hog_db_test executable
add_executable(
  hog_db_test
  $<TARGET_OBJECTS:alloc_fault_test_support>
  auth_subscription_test.cc
  background_commit_worker_test.cc
  commit_sync_boundary_test.cc
  db_tip_serving_test.cc
  genesis_config_validation_test.cc
  hog_db_test.cc
  item_change_auth_test.cc
  item_change_exclusive_test.cc
  item_lock_test.cc
  item_lock/auth_lock_test.cc
  item_lock/balance_lock_test.cc
  item_lock/bytestring_lock_test.cc
  item_lock/nnint128_lock_test.cc
  item_lock/outbox_lock_test.cc
  item_lock/replay_cache_lock_test.cc
  item_lock/retrocausal_queue_lock_test.cc
  mock_authdb_rpc.cc
  permanent_exclusive_narrow_wai_test.cc
  recover_to_height_test.cc
  recovery_tests.cc
  rpc_context_lifetime_test.cc
  rpc_from_exec_test.cc
  rpc_from_gateway_test.cc
  shard_ownership_test.cc
  startup_validation_test.cc
  block_replay_test.cc
  storage_cost_accounting_test.cc
)
target_link_libraries(
  hog_db_test
  hog_db
  model_checker
  GTest::gtest_main
)
add_dependencies(hog_db_test all_riscv_contracts)
hogd_discover_tests(
  hog_db_test
)

add_executable(
  ramdb_ref_fixture_gen
  ramdb_ref_fixture_gen.cc
)
target_link_libraries(
  ramdb_ref_fixture_gen
  hog_db
)

add_test(
  NAME generate_phase2_fixtures
  COMMAND $<TARGET_FILE:ramdb_ref_fixture_gen> ${CMAKE_BINARY_DIR}/phase2_fixtures
)
set_tests_properties(generate_phase2_fixtures PROPERTIES
  FIXTURES_SETUP phase2_fixtures
)
