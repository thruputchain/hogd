// Regression test for issue #2789.
//
// A child mock contract that fails with Unrecoverable must end the parent's
// transaction with a structured FFI error and leave the handler closeable. The
// tests drive the child Invoke through mock_syscall_entrypoint(kInvoke, ...),
// the same syscall_Invoke_inner()() body an RV32 parent reaches through its
// trampoline.

#include <cstdint>
#include <utility>

#include <gtest/gtest.h>

#include "ffi_enums.hh"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/test_ffi/mock_contract.h"
#include "hogd/test_ffi/test_bindings.h"
#include "hogd/test_ffi/tests/test_ffi_test_helpers.h"
#include "invoke_args.hh"
#include "invoke_flag.hh"
#include "syscall.hh"
#include "transaction.hh"
#include "types.hh"

namespace hogd {
namespace {

// What the parent observed from its child Invoke syscall, recorded by the
// parent callback so the test can assert on it after root_invoke() returns.
struct ChildInvokeObservation {
  bool syscall_ran = false;
  int32_t panic = 0;
  int32_t result_code = 0;
};

// Context handed to the parent mock callback: which child to invoke, with
// which flags, and where to record what came back.
struct ParentContext {
  ContractAddress child_addr;
  InvokeFlagSet flags;
  ChildInvokeObservation observation;
};

// Parent mock contract: issues one child Invoke syscall through the public
// mock syscall entrypoint (the same syscall_Invoke_inner()() body an RV32
// parent reaches) and records the result rather than interpreting it, so
// the test can assert on the raw host-function status.
ForeignInvokeResult
parent_invokes_child(void *foreign_context, uint64_t /*method_number*/)
{
  auto *ctx = static_cast<ParentContext *>(foreign_context);

  CopyableInvokeInputs inputs{
      .entrypoint_id = 0x1234,
      .gas_limit = UINT64_MAX,
      .flags = ctx->flags,
  };
  CopyableInvokeOutputs outputs{};
  Calldata empty_calldata;

  auto result = mock_syscall_entrypoint(
      std::to_underlying(SyscallNo::kInvoke),
      reinterpret_cast<uint64_t>(ctx->child_addr.data()),
      reinterpret_cast<uint64_t>(empty_calldata.data()), empty_calldata.size(),
      0, 0, reinterpret_cast<uint64_t>(&inputs),
      reinterpret_cast<uint64_t>(&outputs));

  ctx->observation = ChildInvokeObservation{
      .syscall_ran = true,
      .panic = result.panic,
      .result_code = result.result_code,
  };

  // Propagate the child's failure, as a real guest parent does implicitly: an
  // Unrecoverable host-function error traps an RV32 parent's execution. A
  // mock parent has no guest execution to trap, so it declares
  // the same outcome itself.
  return ForeignInvokeResult{
      .panic = std::to_underlying(InvokeErrorCode::Unrecoverable)};
}

ForeignInvokeResult
child_returns_unrecoverable(void * /*unused*/, uint64_t /*method_number*/)
{
  return ForeignInvokeResult{
      .panic = std::to_underlying(InvokeErrorCode::Unrecoverable)};
}

ForeignInvokeResult
child_returns_none(void * /*unused*/, uint64_t /*method_number*/)
{
  return ForeignInvokeResult{.panic =
                                 std::to_underlying(InvokeErrorCode::None)};
}

ForeignInvokeResult
child_returns_deterministic(void * /*unused*/, uint64_t /*method_number*/)
{
  return ForeignInvokeResult{
      .panic = std::to_underlying(InvokeErrorCode::Deterministic)};
}

// Parent + failing child deployed on a real (non-mocked) handler, ready for
// root_invoke().
struct InvokeHarness {
  void *db = nullptr;
  void *rc = nullptr;
  void *syscall_handler = nullptr;
};

InvokeHarness
setup(ParentContext *parent_ctx, ForeignEntryPoint child_entry_point)
{
  InvokeHarness h;
  h.db = make_db();
  EXPECT_NE(h.db, nullptr);
  h.rc = make_runtime_context();
  EXPECT_NE(h.rc, nullptr);

  ContractAddress parent_addr{};
  parent_ctx->child_addr = ContractAddress{};
  parent_ctx->child_addr[0] = 1;

  deploy_mock_contract(h.db, h.rc, /*mock_id=*/0, parent_invokes_child,
                       parent_ctx, parent_addr);
  EXPECT_EQ(setup_grant_contract_storage_tokens(h.db, parent_addr.data(),
                                                1'000'000'000),
            kTestFFIErrorCodeNone);

  deploy_mock_contract(h.db, h.rc, /*mock_id=*/1, child_entry_point, nullptr,
                       parent_ctx->child_addr);
  EXPECT_EQ(setup_grant_contract_storage_tokens(h.db,
                                                parent_ctx->child_addr.data(),
                                                1'000'000'000),
            kTestFFIErrorCodeNone);

  EXPECT_EQ(advance_new_block(h.db, nullptr), kTestFFIErrorCodeNone);

  SignedTransaction stx{
      .tx = {.invocation =
                 {
                     .invoked_address = parent_addr,
                     .entrypoint = entrypoint_from_method_id(0),
                     .gas_limit = kDefaultMaxTxGas,
                     .calldata = {},
                 },
             .uniquifier = {.block_expiry_height = INT64_MAX, .nonce = 0}},
      .signatures = {},
  };
  h.syscall_handler = make_syscall_handler(h.db, h.rc, stx);
  EXPECT_NE(h.syscall_handler, nullptr);
  return h;
}

void
teardown(InvokeHarness &h)
{
  EXPECT_EQ(close_syscall_handler(h.syscall_handler), kTestFFIErrorCodeNone);
  EXPECT_EQ(close_runtime_context(h.rc), kTestFFIErrorCodeNone);
  EXPECT_EQ(free_db(h.db), kTestFFIErrorCodeNone);
}

// Run a parent that invokes a failing child, and check both what the parent
// saw from the syscall and what the caller got back from root_invoke().
void
expect_child_failure_is_unrecoverable(InvokeFlagSet flags)
{
  ParentContext ctx{.child_addr = {}, .flags = flags, .observation = {}};
  auto h = setup(&ctx, child_returns_unrecoverable);

  auto result = root_invoke(h.syscall_handler, /*enable_tracing=*/0);

  // The parent runs to completion and sees an Unrecoverable host-function error
  // for the child frame.
  EXPECT_TRUE(ctx.observation.syscall_ran);
  EXPECT_EQ(ctx.observation.panic,
            std::to_underlying(HostFnErrorCode::Unrecoverable));

  // An Unrecoverable child ends the whole transaction, so the caller gets a
  // structured FFI error.
  // TryInvoke does not contain it either: containment covers a child that
  // faulted deterministically, not a system failure.
  EXPECT_EQ(result.ffi_error_code, kTestFFIErrorCodeUnrecoverableError);
  free_ffi_data_buffer(result.serialized_output);
  free_ffi_data_buffer(result.serialized_trace);
  free_ffi_data_buffer(result.serialized_events);

  // The handler is still closeable: the frame failed through the normal error
  // path, so finish_frame() and the mock-runtime stack pop of #2470 both ran.
  teardown(h);
}

} // namespace

TEST(TestBindingsTest, MockContractInvokeReportsCallbackResult)
{
  auto invoke_with = [](ForeignEntryPoint entry_point) {
    return MockContract(entry_point, nullptr).invoke(/*method_id=*/0x1234);
  };

  EXPECT_TRUE(invoke_with(child_returns_none).has_value());

  auto deterministic = invoke_with(child_returns_deterministic);
  ASSERT_FALSE(deterministic.has_value());
  EXPECT_EQ(deterministic.error().code(), InvokeErrorCode::Deterministic);

  auto unrecoverable = invoke_with(child_returns_unrecoverable);
  ASSERT_FALSE(unrecoverable.has_value());
  EXPECT_EQ(unrecoverable.error().code(), InvokeErrorCode::Unrecoverable);
}

TEST(TestBindingsTest, NestedInvokeUnrecoverableChildEndsTransaction)
{
  expect_child_failure_is_unrecoverable(InvokeFlagSet{});
}

TEST(TestBindingsTest, TryInvokeDoesNotContainUnrecoverableChild)
{
  expect_child_failure_is_unrecoverable(
      std::to_underlying(InvokeFlag::TryInvoke));
}

} // namespace hogd
