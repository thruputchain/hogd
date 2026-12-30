// Traced mock syscalls preserve their outputs and produce serialized traces
// with trace-level logging enabled.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

#include <gtest/gtest.h>

#include "ffi_enums.hh"
#include "hogd/base/types.h"
#include "hogd/test_ffi/test_bindings.h"
#include "hogd/test_ffi/tests/test_ffi_test_helpers.h"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/cleanup.h"

namespace hogd {
namespace {

ForeignHostFnResult
call_get_calldata(std::span<std::byte> output_buffer,
                  RuntimeMemoryLength &output_written_len,
                  uint32_t &output_auth_token_count)
{
  return mock_syscall_entrypoint(
      std::to_underlying(SyscallNo::kGetCalldata),
      reinterpret_cast<uint64_t>(output_buffer.data()), output_buffer.size(),
      reinterpret_cast<uint64_t>(&output_written_len),
      reinterpret_cast<uint64_t>(&output_auth_token_count), 0, 0, 0);
}

} // namespace

TEST(TestBindingsTest, TracedMockSyscallRunsTraceDiagnosticsWithoutCrashing)
{
  enable_syscall_logging(kTestFFILogLevelTrace);
  x23::Defer reset_logging(
      [] { enable_syscall_logging(kTestFFILogLevelError); });

  auto *db = make_db();
  ASSERT_NE(db, nullptr);
  x23::Defer d([db] { free_db(db); });

  auto *rc = make_runtime_context();
  ASSERT_NE(rc, nullptr);
  x23::Defer d2([rc] { close_runtime_context(rc); });

  auto handler = make_mocked_handler(db, rc);
  ASSERT_EQ(handler.ffi_error_code, kTestFFIErrorCodeNone);
  ASSERT_NE(handler.syscall_handler, nullptr);
  x23::Defer d3([&] { close_syscall_handler(handler.syscall_handler); });

  Calldata calldata = {0x42, 0x11, 0x22, 0x33};
  Invocation invocation = {
      .invoked_address = ContractAddress{0x42},
      .entrypoint = entrypoint_from_method_id(0x1234),
      .gas_limit = 1'000'000,
      .calldata = calldata,
  };
  ASSERT_EQ(open_frame(handler.syscall_handler, invocation),
            kTestFFIErrorCodeNone);
  ASSERT_EQ(push_context(handler.syscall_handler), kTestFFIErrorCodeNone);

  std::array<std::byte, 4096> output{};
  RuntimeMemoryLength written_len = 0;
  uint32_t auth_token_count = 0;
  auto result = call_get_calldata(output, written_len, auth_token_count);

  // The syscall ran to completion through the trace-diagnostic paths.
  EXPECT_EQ(result.panic,
            std::to_underlying(HostFnErrorCode::NoneOrRecoverable));
  EXPECT_EQ(result.result_code,
            std::to_underlying(SyscallErrorCode::kSyscallErrorCodeNone));
  EXPECT_EQ(written_len, calldata.size());
  EXPECT_EQ(output[0], std::byte{0x42});
  EXPECT_EQ(output[1], std::byte{0x11});
  EXPECT_EQ(auth_token_count, 0U);

  ASSERT_EQ(pop_context(), kTestFFIErrorCodeNone);
  auto finish_res =
      finish_mock_invocation_frame(handler.syscall_handler,
                                   std::to_underlying(InvokeErrorCode::None));
  EXPECT_EQ(finish_res.ffi_error_code, kTestFFIErrorCodeNone);
  // Tracing was enabled, so the finished frame carries a serialized trace that
  // includes the GetCalldata syscall record.
  EXPECT_NE(finish_res.serialized_trace.data, nullptr);
  EXPECT_GT(finish_res.serialized_trace.len, 0U);
  free_ffi_data_buffer(finish_res.serialized_output);
  free_ffi_data_buffer(finish_res.serialized_trace);
  free_ffi_data_buffer(finish_res.serialized_events);
}

} // namespace hogd
