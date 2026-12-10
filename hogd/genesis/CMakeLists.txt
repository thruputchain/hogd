add_library(genesis
  genesis_configuration.cc
)

add_dependencies(
  genesis
  all_contract_headers
)

target_link_libraries(genesis
  base
  crypto
  storage_cost
  protocol
  contract_loader
  components
)

target_include_directories(genesis PRIVATE
  ${CMAKE_BINARY_DIR}
  ${CMAKE_BINARY_DIR}/hogd/xdr
)

if(HOGD_PRIVATE_INFERENCE_DEVNET)
  target_compile_definitions(genesis PRIVATE HOGD_PRIVATE_INFERENCE_DEVNET=1)
endif()

if(HOGD_SHIELDED_POOL_DEVNET)
  target_compile_definitions(genesis PRIVATE HOGD_SHIELDED_POOL_DEVNET=1)
endif()
