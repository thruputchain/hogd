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
  # Prefer a static archive beside the library RocksDB found. Some
  # distributions (e.g. Arch, used by the CI image) ship only the shared
  # library; link that instead so hog-mempool still uses jemalloc.
  set(jemalloc_link "")
  foreach(candidate libjemalloc_pic.a libjemalloc.a)
    if(EXISTS "${jemalloc_dir}/${candidate}")
      set(jemalloc_link "${jemalloc_dir}/${candidate}")
      break()
    endif()
  endforeach()
  if(NOT jemalloc_link)
    message(STATUS "hog-mempool: no static jemalloc beside ${jemalloc_library}; "
                   "linking the shared library")
    set(jemalloc_link "${jemalloc_library}")
  endif()
  if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # Resolve new/delete in libc++ before jemalloc's libstdc++ wrappers.
    target_link_libraries(hog-mempool c++)
  endif()
  # Pull in jemalloc's malloc even when only the C++ runtime references it,
  # and keep a shared jemalloc from being dropped by --as-needed.
  target_link_options(hog-mempool PRIVATE "LINKER:-u,malloc")
  target_link_libraries(hog-mempool "${jemalloc_link}")
endif()

if(CMAKE_BUILD_TYPE MATCHES "^(Release|RelWithDebInfo|MinSizeRel)$")
  set_property(TARGET hog-mempool PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()
