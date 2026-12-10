set(shielded_target_dir "${CMAKE_CURRENT_BINARY_DIR}/cargo")
set(shielded_library "${shielded_target_dir}/release/${CMAKE_SHARED_LIBRARY_PREFIX}groundhog_shielded_demo${CMAKE_SHARED_LIBRARY_SUFFIX}")
set(shielded_wallet "${shielded_target_dir}/release/groundhog-shielded-demo")
add_custom_command(OUTPUT "${shielded_library}" "${shielded_wallet}"
  COMMAND cargo build --locked --release --target-dir "${shielded_target_dir}"
  WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
  DEPENDS Cargo.toml Cargo.lock src/lib.rs src/wallet.rs src/account.rs src/main.rs
  VERBATIM)
add_custom_target(build_shielded_crypto DEPENDS "${shielded_library}" "${shielded_wallet}")
add_library(shielded_crypto SHARED IMPORTED GLOBAL)
set_target_properties(shielded_crypto PROPERTIES IMPORTED_LOCATION "${shielded_library}" IMPORTED_NO_SONAME TRUE)
add_dependencies(shielded_crypto build_shielded_crypto)
