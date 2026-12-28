add_subdirectory(test)

add_library(
  hog_mempool
  rpc_from_coord.cc
  scheduler.cc
)
target_link_libraries(
  hog_mempool
  base
  crypto
  exec_interface
  hogd
  http
  hog_db
  merkle
  metrics
  protocol
  runtime
)

add_executable(
  hog-mempool
  hog_mempool.cc
)
target_link_libraries(
  hog-mempool
  hog_mempool
)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND WITH_JEMALLOC
   AND NOT HOGD_SANITIZER_FLAGS MATCHES "-fsanitize=")
  get_directory_property(jemalloc_library DIRECTORY "${PROJECT_SOURCE_DIR}/external/rocksdb"
                         DEFINITION JeMalloc_LIBRARIES)
  get_filename_component(jemalloc_dir "${jemalloc_library}" DIRECTORY)
  # Prefer a static archive next to the library RocksDB found. Some distros
  # (e.g. Arch, which the cluster CI image uses) ship only the shared library;
  # link that instead of naming an archive that does not exist.
  set(jemalloc_archive "${jemalloc_library}")
  foreach(candidate libjemalloc_pic.a libjemalloc.a)
    if(jemalloc_dir AND EXISTS "${jemalloc_dir}/${candidate}")
      set(jemalloc_archive "${jemalloc_dir}/${candidate}")
      break()
    endif()
  endforeach()
  if(NOT jemalloc_archive OR NOT EXISTS "${jemalloc_archive}")
    message(FATAL_ERROR
        "hog-mempool: WITH_JEMALLOC is ON but no jemalloc library was found "
        "(JeMalloc_LIBRARIES='${jemalloc_library}').")
  endif()
  message(STATUS "hog-mempool: linking jemalloc from ${jemalloc_archive}")
  if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # Resolve new/delete in libc++ before jemalloc's libstdc++ wrappers.
    # Pull in jemalloc's malloc even when only libc++ references it.
    target_link_libraries(hog-mempool c++)
    target_link_options(hog-mempool PRIVATE "LINKER:-u,malloc")
  endif()
  target_link_libraries(hog-mempool "${jemalloc_archive}")
endif()

if(CMAKE_BUILD_TYPE MATCHES "^(Release|RelWithDebInfo|MinSizeRel)$")
  set_property(TARGET hog-mempool PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()
