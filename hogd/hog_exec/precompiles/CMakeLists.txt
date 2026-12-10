add_library(precompiles_objects OBJECT
  context.cc
  native_contract_builder.cc
  precompile_native_token.cc
  precompile_default_wallet.cc
)

target_link_libraries(
  precompiles_objects
  hogd_interface
  components_library_exception
)

add_library(precompiles STATIC $<TARGET_OBJECTS:precompiles_objects>)

target_include_directories(
  precompiles_objects
  PRIVATE
  ${CMAKE_BINARY_DIR}
)

add_dependencies(
    precompiles_objects 
    all_contract_headers
    generate_syscall_inner_h
    generate_syscall_meta_h
)

target_link_libraries(
  precompiles
  runtime
)

if(HOGD_PRIVATE_INFERENCE_DEVNET)
  target_sources(precompiles_objects PRIVATE
    ${PROJECT_SOURCE_DIR}/experiments/private_inference/native_contract.cc)
  target_compile_definitions(precompiles_objects PRIVATE HOGD_PRIVATE_INFERENCE_DEVNET=1)
endif()

if(HOGD_SHIELDED_POOL_DEVNET)
  target_compile_definitions(precompiles_objects PRIVATE HOGD_SHIELDED_POOL_DEVNET=1)
  target_sources(precompiles_objects PRIVATE ${PROJECT_SOURCE_DIR}/experiments/shielded_pool/native_contract.cc)
  target_link_libraries(precompiles shielded_crypto)
endif()
