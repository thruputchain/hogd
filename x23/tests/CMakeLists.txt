
if(X23_MAKE_ALL_DEPEND_ON_TESTS)
  set(EXCLUDE_TOKEN)
else()
  set(EXCLUDE_TOKEN EXCLUDE_FROM_ALL)
endif()

set(X23_LIBRARY x23_exceptions)

add_xdr(xdrtest xdrtest.x)

set(TEST_EXECUTABLES)
macro(add_x23_test TEST_NAME)
  add_executable(test_${TEST_NAME} ${EXCLUDE_TOKEN} ${TEST_NAME}.cc
    ${ARGN})
  target_link_libraries(test_${TEST_NAME} ${X23_LIBRARY} xdrtest)
  use_x23(test_${TEST_NAME})
  add_test(NAME ${TEST_NAME} COMMAND test_${TEST_NAME})
  list(APPEND TEST_EXECUTABLES test_${TEST_NAME})
endmacro()

add_x23_test(affinity)
add_x23_test(callback)
add_x23_test(cleanup)
add_x23_test(compiler_roundtrip compiler.x)

# x23c --c: the generated C, checked against the C++ codec, and compiled as
# freestanding C11 with warnings as errors.
add_custom_command(
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/c_backend.h
  COMMAND ${X23C_EXECUTABLE} --c -o ${CMAKE_CURRENT_BINARY_DIR}/c_backend.h
          ${CMAKE_CURRENT_SOURCE_DIR}/c_backend.x
  DEPENDS ${X23C_EXECUTABLE} c_backend.x
  COMMENT "Generating C header from c_backend.x"
)
add_x23_test(c_backend c_backend.x ${CMAKE_CURRENT_BINARY_DIR}/c_backend.h)
include(CheckLanguage)
check_language(C)
if(CMAKE_C_COMPILER)
  enable_language(C)
  add_library(c_backend_c OBJECT ${EXCLUDE_TOKEN} c_backend_check.c
    ${CMAKE_CURRENT_BINARY_DIR}/c_backend.h)
  set_target_properties(c_backend_c PROPERTIES
    C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
  # A parent project's C++-only options (hogd's -stdlib=libc++) reach C
  # sources too, where Clang reports them as unused.
  target_compile_options(c_backend_c PRIVATE
    -ffreestanding -Wall -Wextra -Wpedantic -Werror
    $<$<C_COMPILER_ID:Clang>:-Wno-unused-command-line-argument>)
  target_include_directories(c_backend_c PRIVATE
    ${X23_SOURCE_DIR} ${X23_BINARY_DIR})
  list(APPEND TEST_EXECUTABLES c_backend_c)
endif()
add_x23_test(corosleep)
add_x23_test(corowake)
add_x23_test(event)
# event's last case spins on yield(), so a round costs a scheduler timeslice
# rather than microseconds on a loaded host; it blew the schedule's 100s under
# `ctest --parallel` in #4152.
set_tests_properties(event PROPERTIES TIMEOUT 300)
add_x23_test(format)
add_x23_test(heap)
add_x23_test(marshal)
add_x23_test(rpc)
add_x23_test(uvec)
add_executable(test_rpcstress ${EXCLUDE_TOKEN} rpcstress.cc)
target_link_libraries(test_rpcstress ${X23_LIBRARY} xdrtest)
use_x23(test_rpcstress)
list(APPEND TEST_EXECUTABLES test_rpcstress)
foreach(scenario bare fanout teardown writebuf shutdown)
  add_test(NAME rpcstress_${scenario}
    COMMAND test_rpcstress -s ${scenario} -d 5 -t 8)
  set_tests_properties(rpcstress_${scenario} PROPERTIES
    TIMEOUT 60 RESOURCE_LOCK rpcstress)
endforeach()

add_x23_test(poll_zombie)
set_tests_properties(poll_zombie PROPERTIES TIMEOUT 10)

add_x23_test(poll_writer_zombie)
set_tests_properties(poll_writer_zombie PROPERTIES TIMEOUT 10)

add_x23_test(abort_zombie)
set_tests_properties(abort_zombie PROPERTIES TIMEOUT 10)

add_x23_test(abort_live)
set_tests_properties(abort_live PROPERTIES TIMEOUT 10)

add_x23_test(writebuf_fd_poison)
set_tests_properties(writebuf_fd_poison PROPERTIES TIMEOUT 15)

add_x23_test(writebuf_stale_worker)
set_tests_properties(writebuf_stale_worker PROPERTIES TIMEOUT 15)

add_x23_test(poll_writer_uaf)
set_tests_properties(poll_writer_uaf PROPERTIES TIMEOUT 15)

# Reproducers for a clang 22 coroutine codegen regression (see the header
# comments): the .destroy clone of a MaybeAsync-returning coroutine destroys
# an uninitialized copy of the ramp's return-object temporary.  Expected to
# fail (SIGSEGV) on toolchains carrying the bug, e.g. Homebrew clang 22.1.5;
# passes on clang 21.  The _standalone variant uses only standard headers so
# it can be handed to LLVM verbatim.
add_x23_test(coro_return_object_destroy)
set_tests_properties(coro_return_object_destroy PROPERTIES TIMEOUT 15)
# add_x23_test(coro_return_object_destroy_standalone)
# set_tests_properties(coro_return_object_destroy_standalone PROPERTIES TIMEOUT 15)

add_executable(test_canary ${EXCLUDE_TOKEN} canary.cc)
target_link_libraries(test_canary ${X23_LIBRARY})
list(APPEND TEST_EXECUTABLES test_canary)
# Not registered as a ctest -- long-running soak test for coroutine frame
# integrity.  Deterministic coverage is in the detached gtest instead.

add_executable(test_rpc_dispatch_race ${EXCLUDE_TOKEN} rpc_dispatch_race.cc)
target_link_libraries(test_rpc_dispatch_race ${X23_LIBRARY} xdrtest)
use_x23(test_rpc_dispatch_race)
list(APPEND TEST_EXECUTABLES test_rpc_dispatch_race)
add_test(NAME rpc_dispatch_race COMMAND test_rpc_dispatch_race -d 5 -t 8)
set_tests_properties(rpc_dispatch_race PROPERTIES TIMEOUT 60)

add_executable(test_shutdown_race ${EXCLUDE_TOKEN} shutdown_race.cc)
target_link_libraries(test_shutdown_race ${X23_LIBRARY} xdrtest)
use_x23(test_shutdown_race)
list(APPEND TEST_EXECUTABLES test_shutdown_race)
# Not registered as a ctest -- this test deliberately uses an aggressive
# shutdown path (no poison, no fail) that triggers a known destruction
# ordering race.  Build-only; run manually with MALLOC_PERTURB_=85.

add_x23_test(rpcthroughput)
add_x23_test(srpcthroughput latency.h)
add_x23_test(namespace_check xdr_namespace_test1.x xdr_namespace_test2.x xdr_namespace_test3.x)

if(GOOGLETEST_PATH)
include_directories(${GOOGLETEST_PATH}/googletest/include)
set(GTEST_ALL ${GOOGLETEST_PATH}/googletest/src/gtest-all.cc)
set_source_files_properties(${GTEST_ALL} PROPERTIES
  INCLUDE_DIRECTORIES "${GOOGLETEST_PATH}/googletest")
macro(add_x23_gtest TEST_NAME)
  add_x23_test(${TEST_NAME}
    ${GTEST_ALL} ${GOOGLETEST_PATH}/googletest/src/gtest_main.cc)
endmacro()
else()
macro(add_x23_gtest TEST_NAME)
endmacro()
endif()

add_x23_gtest(str_cstr)
add_x23_gtest(cxs_serialize_test)
add_x23_gtest(compat_probe)
add_x23_gtest(deserialize)
add_x23_gtest(decode_limits)
add_x23_gtest(recursion_composition)
add_x23_gtest(serialize)
add_x23_gtest(no_exceptions)
if(TARGET test_no_exceptions)
  target_compile_options(test_no_exceptions PRIVATE -fno-exceptions)
  target_sources(test_no_exceptions PRIVATE
    ${X23_SOURCE_DIR}/x23/serialize.cc
    ${X23_SOURCE_DIR}/x23/serialize_cxs.cc)
endif()
add_x23_gtest(event_edges)
add_x23_test(event_setup_no_exceptions)
target_compile_options(test_event_setup_no_exceptions PRIVATE -fno-exceptions)
target_sources(test_event_setup_no_exceptions PRIVATE
  ${X23_SOURCE_DIR}/x23/event.cc
  ${X23_SOURCE_DIR}/x23/event_impl.cc
  ${X23_SOURCE_DIR}/x23/signal.cc
  ${X23_SOURCE_DIR}/x23/threadpool.cc)
set_tests_properties(event_setup_no_exceptions PROPERTIES TIMEOUT 30)
add_x23_gtest(poll_status)
if(TARGET test_poll_status)
  target_compile_options(test_poll_status PRIVATE -fno-exceptions)
  target_sources(test_poll_status PRIVATE
    ${X23_SOURCE_DIR}/x23/event.cc
    ${X23_SOURCE_DIR}/x23/event_impl.cc
    ${X23_SOURCE_DIR}/x23/signal.cc
    ${X23_SOURCE_DIR}/x23/threadpool.cc)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(USE_EPOLL)
      target_link_options(test_poll_status PRIVATE -Wl,--wrap=epoll_wait)
    else()
      target_link_options(test_poll_status PRIVATE -Wl,--wrap=poll)
    endif()
  endif()
  set_tests_properties(poll_status PROPERTIES TIMEOUT 30)
endif()
if(GOOGLETEST_PATH AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
    AND HAVE_SCHED_GETCPU AND HAVE_SCHED_SETAFFINITY)
  add_x23_gtest(cpumap)
  target_sources(test_cpumap PRIVATE ${X23_SOURCE_DIR}/x23/cpumap.cc)
  target_compile_options(test_cpumap PRIVATE -fno-exceptions)
  target_link_libraries(test_cpumap ${CMAKE_DL_LIBS})
endif()
if(GOOGLETEST_PATH AND USE_EPOLL)
  add_x23_gtest(event_faults)
  target_link_options(test_event_faults PRIVATE
    -Wl,--wrap=epoll_create1 -Wl,--wrap=eventfd
    -Wl,--wrap=epoll_ctl -Wl,--wrap=epoll_wait
    -Wl,--wrap=fcntl -Wl,--wrap=setsockopt
    -Wl,--wrap=getsockopt -Wl,--wrap=getpeername)
  set_tests_properties(event_faults PROPERTIES TIMEOUT 30)
endif()
add_x23_gtest(err)
add_x23_gtest(fileio)
add_x23_gtest(sockio)
add_x23_gtest(sockio_no_exceptions)
if(TARGET test_sockio_no_exceptions)
  target_compile_options(test_sockio_no_exceptions PRIVATE -fno-exceptions)
  add_library(sockio_no_exceptions_compile OBJECT EXCLUDE_FROM_ALL
    ${X23_SOURCE_DIR}/x23/sockio.cc)
  target_link_libraries(sockio_no_exceptions_compile PRIVATE ${X23_LIBRARY})
  target_compile_options(sockio_no_exceptions_compile PRIVATE -fno-exceptions)
  add_dependencies(test_sockio_no_exceptions sockio_no_exceptions_compile)
endif()
if(GOOGLETEST_PATH AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_options(test_sockio PRIVATE
    -Wl,--wrap=fcntl -Wl,--wrap=socket -Wl,--wrap=setsockopt
    -Wl,--wrap=bind -Wl,--wrap=listen)
  target_link_options(test_sockio_no_exceptions PRIVATE -Wl,--wrap=inet_ntop)
endif()
add_x23_gtest(multiclient)
add_x23_gtest(nmvec)
add_x23_gtest(max_message_size)
add_x23_gtest(srpc_sockio_regression)
add_x23_gtest(shutdown)
add_x23_gtest(sync)
add_x23_gtest(async)
add_x23_gtest(async_no_exceptions)
if(TARGET test_async_no_exceptions)
  target_compile_options(test_async_no_exceptions PRIVATE -fno-exceptions)
  target_sources(test_async_no_exceptions PRIVATE ${X23_SOURCE_DIR}/x23/corotrace.cc)
  set_tests_properties(async_no_exceptions PROPERTIES TIMEOUT 60)
endif()
add_x23_gtest(death_test)
add_x23_gtest(corosync)
add_x23_gtest(blocking_lock)
add_x23_gtest(threadpool)
add_x23_test(threadpool_no_exceptions)
target_compile_options(test_threadpool_no_exceptions PRIVATE -fno-exceptions)
target_sources(test_threadpool_no_exceptions PRIVATE ${X23_SOURCE_DIR}/x23/threadpool.cc)
set_tests_properties(threadpool_no_exceptions PROPERTIES TIMEOUT 60)
add_x23_gtest(detached)
add_x23_gtest(dag)
add_x23_gtest(uiobuf)
add_x23_gtest(xdr)
add_x23_gtest(refcnt)
add_x23_gtest(vec)
add_x23_gtest(rpc_common)
add_x23_gtest(rpc_logging_no_exceptions)
if(TARGET test_rpc_logging_no_exceptions)
  target_compile_options(test_rpc_logging_no_exceptions PRIVATE -fno-exceptions)
  target_sources(test_rpc_logging_no_exceptions PRIVATE ${X23_SOURCE_DIR}/x23/rpc_common.cc)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(test_rpc_logging_no_exceptions PRIVATE
      -Wl,--wrap=getpeername -Wl,--wrap=getsockname
      -Wl,--wrap=inet_ntop -Wl,--wrap=gethostname)
  endif()
endif()
add_x23_gtest(testlock)
add_x23_gtest(signal)
add_x23_gtest(signal_status)
if(TARGET test_signal_status)
  target_compile_options(test_signal_status PRIVATE -fno-exceptions)
  set_tests_properties(signal_status PROPERTIES TIMEOUT 60)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(test_signal_status PRIVATE
      -Wl,--wrap=pipe -Wl,--wrap=fcntl -Wl,--wrap=sigaction)
  endif()
endif()
add_x23_gtest(rpc_dispatch)
add_x23_gtest(xidmap)
add_x23_gtest(rpc_client)
add_x23_gtest(rpc_no_exceptions)
if(TARGET test_rpc_no_exceptions)
  target_compile_options(test_rpc_no_exceptions PRIVATE -fno-exceptions)
  target_sources(test_rpc_no_exceptions PRIVATE
    ${X23_SOURCE_DIR}/x23/rpc.cc ${X23_SOURCE_DIR}/x23/rpc_common.cc)
  set_tests_properties(rpc_no_exceptions PROPERTIES TIMEOUT 60)
endif()
add_x23_gtest(rpc_setup_no_exceptions)
if(TARGET test_rpc_setup_no_exceptions)
  target_compile_options(test_rpc_setup_no_exceptions PRIVATE -fno-exceptions)
  target_sources(test_rpc_setup_no_exceptions PRIVATE ${X23_SOURCE_DIR}/x23/rpc.cc)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(test_rpc_setup_no_exceptions PRIVATE -Wl,--wrap=fcntl)
  endif()
endif()
add_x23_gtest(rpc_reader)
add_x23_gtest(srpc_no_exceptions)
if(TARGET test_srpc_no_exceptions)
  target_compile_options(test_srpc_no_exceptions PRIVATE -fno-exceptions)
  target_sources(test_srpc_no_exceptions PRIVATE
    ${X23_SOURCE_DIR}/x23/srpc.cc ${X23_SOURCE_DIR}/x23/rpc_common.cc)
  set_tests_properties(srpc_no_exceptions PROPERTIES TIMEOUT 60)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(test_srpc_no_exceptions PRIVATE
      -Wl,--wrap=fcntl -Wl,--wrap=setsockopt)
  endif()
endif()
if(GOOGLETEST_PATH AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_x23_gtest(srpc)
  target_link_options(test_srpc PRIVATE
    -Wl,--wrap=socket -Wl,--wrap=connect -Wl,--wrap=setsockopt
    -Wl,--wrap=read -Wl,--wrap=writev -Wl,--wrap=shutdown)
  set_tests_properties(srpc PROPERTIES TIMEOUT 60)
endif()
add_x23_gtest(debug)
add_x23_gtest(progname)

if(GOOGLETEST_PATH)
set_tests_properties(async corosync testlock signal rpc_dispatch rpc_client
  rpc_reader PROPERTIES TIMEOUT 60)
set_tests_properties(event_edges PROPERTIES TIMEOUT 30 ENVIRONMENT "X23SERVER_TRACE=2")
set_tests_properties(shutdown PROPERTIES TIMEOUT 10)
# threadpool's DestructionWakeupStress builds 10000 pools and its cost tracks
# the host's CPU count: 33s on its own on a slow CI runner (#4224).  The test
# catches a lost wakeup, which hangs outright, so a larger budget still works.
set_tests_properties(threadpool PROPERTIES TIMEOUT 180)
endif()

if(BENCHMARK_PATH)
add_executable(bench bench.cc)
use_x23(bench)
target_link_libraries(bench ${X23_LIBRARY} benchmark::benchmark xdrtest)
endif()

option(BUILD_FUZZERS "Build fuzz targets" OFF)
if(BUILD_FUZZERS)
  add_executable(fuzz_deserialize EXCLUDE_FROM_ALL fuzz_deserialize.cc)
  target_link_libraries(fuzz_deserialize ${X23_LIBRARY} xdrtest)
  use_x23(fuzz_deserialize)
  target_compile_options(fuzz_deserialize PRIVATE -fsanitize=fuzzer,address)
  # libclang_rt.fuzzer is built against libstdc++, but this project uses
  # libc++. Suppress automatic stdlib linking and explicitly link both.
  target_link_options(fuzz_deserialize PRIVATE -fsanitize=fuzzer,address -nostdlib++ -lc++ -lstdc++)
endif()

add_x23_gtest(rpc_server_status)
if(TARGET test_rpc_server_status)
  set_tests_properties(rpc_server_status PROPERTIES TIMEOUT 60)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(test_rpc_server_status PRIVATE
      -Wl,--wrap=getpeername -Wl,--wrap=getsockname -Wl,--wrap=setsockopt
      -Wl,--wrap=fcntl -Wl,--wrap=listen)
  endif()
endif()

add_x23_gtest(multiclient_status)
if(TARGET test_multiclient_status)
  set_tests_properties(multiclient_status PROPERTIES TIMEOUT 60)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(test_multiclient_status PRIVATE
      -Wl,--wrap=socket -Wl,--wrap=connect -Wl,--wrap=setsockopt
      -Wl,--wrap=getpeername -Wl,--wrap=fcntl)
  endif()
endif()

add_custom_target(build_tests DEPENDS ${TEST_EXECUTABLES})

add_test(NAME compiler
  COMMAND ${CMAKE_COMMAND}
    "-DX23C=${X23C_EXECUTABLE}"
    "-DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/compiler.x"
    "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/compiler-test"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/compiler.cmake")
set_tests_properties(compiler PROPERTIES TIMEOUT 30)
