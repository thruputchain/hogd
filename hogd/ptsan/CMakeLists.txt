# PointerTagSanitizer shims for the libraries hogd links that the PTSan
# compiler did not build; shim.h describes the boundary. The glibc shims are
# set up in cmake/ptsan.cmake, because every executable needs them.

hogd_ptsan_shim_library(ptsan_rust_shims rust_shims.cc)
target_link_libraries(ptsan_rust_shims PUBLIC unified_lib)
target_include_directories(ptsan_rust_shims PRIVATE ${CMAKE_BINARY_DIR})
add_dependencies(ptsan_rust_shims generate_crypto_ffi_h)
set_property(TARGET unified_lib APPEND PROPERTY
  INTERFACE_LINK_LIBRARIES ptsan_rust_shims)

# Two of the libraries Rust's standard library asks the linker for do not work
# with the instrumented glibc:
#
#  - gcc_s, for the unwinder. The instrumented glibc comes without one; its
#    configurations link LLVM's libunwind statically, which defines the same
#    functions.
#  - c. In PTSan 0.5.1 that libc.so is a linker script that names an object
#    file, so a second -lc on the command line defines the object's symbols
#    twice. The compiler driver adds the one -lc the link needs.
if(HOGD_PTSAN_INSTRUMENTED_LIBC)
  get_target_property(hogd_rust_libs unified_lib-static INTERFACE_LINK_LIBRARIES)
  list(REMOVE_ITEM hogd_rust_libs gcc_s c)
  set_property(TARGET unified_lib-static PROPERTY
    INTERFACE_LINK_LIBRARIES "${hogd_rust_libs}")

  # What the crate needs from the instrumented glibc and does not get.
  hogd_ptsan_shim_library(ptsan_instrumented_libc_shims
    instrumented_libc_shims.cc)
  set_property(TARGET unified_lib APPEND PROPERTY
    INTERFACE_LINK_LIBRARIES ptsan_instrumented_libc_shims)
endif()

# OpenSSL::Crypto is the top-level imported target from cmake/ptsan.cmake. With
# the instrumented glibc it is an OpenSSL that PTSan compiled.
if(NOT HOGD_PTSAN_INSTRUMENTED_LIBC)
  hogd_ptsan_shim_library(ptsan_openssl_shims openssl_shims.cc)
  target_link_libraries(ptsan_openssl_shims PUBLIC OpenSSL::Crypto)
  set_property(TARGET OpenSSL::Crypto APPEND PROPERTY
    INTERFACE_LINK_LIBRARIES ptsan_openssl_shims)
endif()
