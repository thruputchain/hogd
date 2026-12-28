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
  get_filename_component(jemalloc_dir "${JeMalloc_LIBRARIES}" DIRECTORY)
  set(jemalloc_archive "${jemalloc_dir}/libjemalloc_pic.a")
  if(NOT EXISTS "${jemalloc_archive}")
    set(jemalloc_archive "${jemalloc_dir}/libjemalloc.a")
  endif()
  if(NOT EXISTS "${jemalloc_archive}")
    message(FATAL_ERROR "hog-mempool requires libjemalloc_pic.a or libjemalloc.a in ${jemalloc_dir}")
  endif()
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
