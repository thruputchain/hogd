#include <gtest/gtest.h>

#include <sys/mman.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/log.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/runtime/gas_cost_table.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "invoke_args.hh"
#include "invoke_flag.hh"
#include "rpc_types.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/cleanup.h"

namespace hogd {
// NOLINTBEGIN(bugprone-exception-escape)

// NOLINTNEXTLINE(misc-use-internal-linkage)
class InvokeErrorHandlingTest : public ::testing::Test,
                                public NativeContractTestFramework {
public:
  InvokeErrorHandlingTest()
    : NativeContractTestFramework(
          false, BlockExecutionMode::kBlockExecutionModeProposal)
  {}

protected:
  void SetUp() override {}
};

// Tests to make sure that InvokeError codes are properly passed back to the
// caller.
TEST_F(InvokeErrorHandlingTest, InvokeErrorCodes)
{
  // Not a coroutine: a pure enum-to-status mapping with nothing to await.
  auto inner_func = [](InvokeErrorCode enum_code) -> InvokeStatus<void> {
    // Using a switch, so that the compiler will warn when an enum value is
    // missing
    switch (enum_code) {
    case InvokeErrorCode::None:
      return InvokeStatus<void>{};
    case InvokeErrorCode::Deterministic:
      return InvokeError{InvokeErrorCode::Deterministic};
    case InvokeErrorCode::OutOfGas:
      return InvokeError{InvokeErrorCode::OutOfGas};
    case InvokeErrorCode::Abandon:
      return InvokeError{InvokeErrorCode::Abandon};
    case InvokeErrorCode::ValidationFailure:
      return InvokeError{InvokeErrorCode::ValidationFailure};
    case InvokeErrorCode::Unrecoverable:
      return InvokeError{InvokeErrorCode::Unrecoverable};
    }

    // GCC with -Werror in CI doesn't recognize the above switch as exhaustive,
    panic("Unhandled enum value");
  };

  constexpr ContractAddress kCalleeAddress = make_contract_address(0);
  constexpr ContractAddress kOrchestratorAddress = make_contract_address(1);

  // Callee: methods that return each InvokeError code. Orchestrator: invokes
  // those methods on the callee contract (no self-reentrance).
  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_callee;
  fns_callee.emplace(0,
                     [&](NativeSyscallContext & /*unused*/)
                         -> x23::Async<InvokeStatus<void>> {
                       co_return inner_func(InvokeErrorCode::None);
                     });
  fns_callee.emplace(1,
                     [&](NativeSyscallContext & /*unused*/)
                         -> x23::Async<InvokeStatus<void>> {
                       co_return inner_func(InvokeErrorCode::Deterministic);
                     });
  fns_callee.emplace(2,
                     [&](NativeSyscallContext & /*unused*/)
                         -> x23::Async<InvokeStatus<void>> {
                       co_return inner_func(InvokeErrorCode::OutOfGas);
                     });
  fns_callee.emplace(3,
                     [&](NativeSyscallContext & /*unused*/)
                         -> x23::Async<InvokeStatus<void>> {
                       co_return inner_func(InvokeErrorCode::Abandon);
                     });
  fns_callee.emplace(4,
                     [&](NativeSyscallContext & /*unused*/)
                         -> x23::Async<InvokeStatus<void>> {
                       co_return inner_func(InvokeErrorCode::ValidationFailure);
                     });
  fns_callee.emplace(5,
                     [&](NativeSyscallContext & /*unused*/)
                         -> x23::Async<InvokeStatus<void>> {
                       co_return inner_func(InvokeErrorCode::Unrecoverable);
                     });
  auto callee_contract =
      std::make_unique<NativeContract>(std::move(fns_callee));

  std::unordered_map<Runtime::MethodID, NativeContract::function_t>
      fns_orchestrator;
  fns_orchestrator.emplace(
      0,
      [kCalleeAddress](
          NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto r = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = 0,
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              kCalleeAddress, std::span<const std::byte>{},
              std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
        }();
        if (!r.has_value() ||
            r.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE() << "Invoke 0 did not co_return success";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        CopyableInvokeOutputs r2_outputs{};
        auto r2 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 1,
              .gas_limit = UINT64_MAX,
              .flags = 0,
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              kCalleeAddress, std::span<const std::byte>{},
              std::span<uint32_t>{}, inputs, r2_outputs);
        }();
        // A child that traps: the syscall succeeds (a frame ran) and reports
        // the fault via frame_status.
        if (!r2.has_value() ||
            r2.value() != SyscallErrorCode::kSyscallErrorCodeNone ||
            r2_outputs.frame_status != InvocationFrameStatusCode::Fault) {
          ADD_FAILURE() << "Invoke 1 (child trap) should report frame_status "
                           "Fault with code None";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        // Out of gas in the child is also a Fault frame_status (the syscall
        // itself still succeeds in the caller).
        CopyableInvokeOutputs r3_outputs{};
        auto r3 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 2,
              .gas_limit = 12345,
              .flags = 0,
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              kCalleeAddress, std::span<const std::byte>{},
              std::span<uint32_t>{}, inputs, r3_outputs);
        }();
        if (!r3.has_value() ||
            r3.value() != SyscallErrorCode::kSyscallErrorCodeNone ||
            r3_outputs.frame_status != InvocationFrameStatusCode::Fault) {
          ADD_FAILURE() << "Invoke 2 (out of gas) should report frame_status "
                           "Fault with code None";
          co_return InvokeError{InvokeErrorCode::OutOfGas};
        }

        auto r4 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 3,
              .gas_limit = UINT64_MAX,
              .flags = 0,
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              kCalleeAddress, std::span<const std::byte>{},
              std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
        }();
        if (r4.has_value() ||
            r4.error() != HostFnError{HostFnErrorCode::Abandon}) {
          ADD_FAILURE() << "Invoke 3 did not co_return abort transaction";
          co_return InvokeError{InvokeErrorCode::Abandon};
        }

        auto r5 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 4,
              .gas_limit = UINT64_MAX,
              .flags = 0,
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              kCalleeAddress, std::span<const std::byte>{},
              std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
        }();
        if (r5.has_value() ||
            r5.error() != HostFnError{HostFnErrorCode::ValidationFailure}) {
          ADD_FAILURE() << "Invoke 4 did not co_return validation failure";
          co_return InvokeError{InvokeErrorCode::ValidationFailure};
        }

        auto r6 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 5,
              .gas_limit = UINT64_MAX,
              .flags = 0,
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              kCalleeAddress, std::span<const std::byte>{},
              std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
        }();
        if (r6.has_value() ||
            r6.error() != HostFnError{HostFnErrorCode::Unrecoverable}) {
          ADD_FAILURE() << "Invoke 5 did not co_return unrecoverable";
          co_return InvokeError{InvokeErrorCode::Unrecoverable};
        }

        co_return InvokeStatus<void>{};
      });
  auto orchestrator_contract =
      std::make_unique<NativeContract>(std::move(fns_orchestrator));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(callee_contract));
  contract_map.emplace(1, std::move(orchestrator_contract));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  auto callee_xdr = make_native_contract(0);
  write_contract(callee_xdr);
  write_deployment(kCalleeAddress, callee_xdr);

  auto orchestrator_xdr = make_native_contract(1);
  write_contract(orchestrator_xdr);
  write_deployment(kOrchestratorAddress, orchestrator_xdr);

  // The orchestrator is the root invoked address; committing its transaction
  // consumes a replay-cache entry charged to it. It commits one transaction
  // (N=1), so grant the single-consume cost.
  setup_grant_storage_token(kOrchestratorAddress,
                            replay_cache_cost_charged(1) * 1);

  // now invoke the contract
  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx =
                Transaction{
                    .invocation =
                        Invocation{
                            .invoked_address = kOrchestratorAddress,
                            .entrypoint = entrypoint_from_method_id(0),
                            .gas_limit = kDefaultMaxTxGas,
                            .calldata = {},
                        },
                    .uniquifier = make_new_uniquifier(),
                }},
        *runtime_context);

    auto res = handler.root_invoke()();
    ASSERT_TRUE(res.is_root_success());
    auto r = handler.try_commit_transaction()();
    ASSERT_EQ(r, ExecResult::ExecResultOK);
  }
}

// Test that invalid InvokeFlag bits are rejected
TEST_F(InvokeErrorHandlingTest, InvalidInvokeFlagsRejected)
{
  auto native_contract_xdr = make_native_contract(0);
  auto native_contract_address = make_contract_address(0);
  auto target_xdr = make_native_contract(1);
  auto target_address = make_contract_address(1);

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_target;
  fns_target.emplace(0,
                     [](NativeSyscallContext & /*unused*/)
                         -> x23::Async<InvokeStatus<void>> {
                       co_return InvokeStatus<void>{};
                     });
  auto target_contract =
      std::make_unique<NativeContract>(std::move(fns_target));

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_caller;
  fns_caller.emplace(
      0, [&](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        // Valid flags should succeed
        auto r1 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::TryInvoke),
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              target_address, std::span<const std::byte>{},
              std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
        }();
        if (!r1.has_value() ||
            r1.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE() << "Valid flag TryInvoke should succeed";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        auto r2 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::ReadOnly),
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              target_address, std::span<const std::byte>{},
              std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
        }();
        if (!r2.has_value() ||
            r2.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE() << "Valid flag ReadOnly should succeed";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        // Combined valid flags should succeed
        auto r3 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::TryInvoke) |
                       std::to_underlying(InvokeFlag::ReadOnly),
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              target_address, std::span<const std::byte>{},
              std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
        }();
        if (!r3.has_value() ||
            r3.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE()
              << "Combined valid flags TryInvoke|ReadOnly should succeed";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        // Invalid flag bit (0x4 = DelegateCall, not yet implemented)
        auto r4 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = 0x4,
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              target_address, std::span<const std::byte>{},
              std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
        }();
        if (!r4.has_value() ||
            r4.value() !=
                SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput) {
          ADD_FAILURE() << "Flag 0x4 should be rejected";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        // Arbitrary garbage bits
        auto r5 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = 0xFF,
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              target_address, std::span<const std::byte>{},
              std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
        }();
        if (!r5.has_value() ||
            r5.value() !=
                SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput) {
          ADD_FAILURE() << "Garbage flag bits 0xFF should be rejected";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        // High bits set
        auto r6 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = 0x7FFF'FFFF,
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              target_address, std::span<const std::byte>{},
              std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
        }();
        if (!r6.has_value() ||
            r6.value() !=
                SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput) {
          ADD_FAILURE() << "High flag bits should be rejected";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        co_return InvokeStatus<void>{};
      });
  auto caller_contract =
      std::make_unique<NativeContract>(std::move(fns_caller));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(caller_contract));
  contract_map.emplace(1, std::move(target_contract));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));
  write_contract(native_contract_xdr);
  write_deployment(native_contract_address, native_contract_xdr);
  write_contract(target_xdr);
  write_deployment(target_address, target_xdr);
  // The committed transaction consumes a replay nonce charged to the invoked
  // address; grant it the cost.
  setup_grant_storage_token(native_contract_address,
                            replay_cache_cost_charged(1));

  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx =
                Transaction{
                    .invocation =
                        Invocation{
                            .invoked_address = native_contract_address,
                            .entrypoint = entrypoint_from_method_id(0),
                            .gas_limit = kDefaultMaxTxGas,
                            .calldata = {},
                        },
                    .uniquifier = make_new_uniquifier(),
                }},
        *runtime_context);

    auto res = handler.root_invoke()();
    ASSERT_TRUE(res.is_root_success());
    auto r = handler.try_commit_transaction()();
    ASSERT_EQ(r, ExecResult::ExecResultOK);
  }
}

TEST_F(InvokeErrorHandlingTest, EmptyOwnedAuthTokenSpan)
{
  constexpr ContractAddress kCalleeAddress = make_contract_address(0);
  constexpr ContractAddress kCallerAddress = make_contract_address(1);

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_callee2;
  fns_callee2.emplace(0,
                      [](NativeSyscallContext & /*unused*/)
                          -> x23::Async<InvokeStatus<void>> {
                        co_return InvokeStatus<void>{};
                      });
  auto callee_contract =
      std::make_unique<NativeContract>(std::move(fns_callee2));

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_caller2;
  fns_caller2.emplace(
      0,
      [kCalleeAddress](
          NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        CopyableInvokeInputs inputs{
            .entrypoint_id = 0,
            .gas_limit = UINT64_MAX,
            .flags = std::to_underlying(InvokeFlag::None),
        };
        auto r = co_await ctx.syscall<SyscallNo::kInvoke>(
            kCalleeAddress, std::span<const std::byte>{}, std::span<uint32_t>{},
            inputs, CopyableInvokeOutputs{});
        if (!r.has_value() ||
            r.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE() << "Invoke with an empty auth-token span failed";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });
  auto caller_contract =
      std::make_unique<NativeContract>(std::move(fns_caller2));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(callee_contract));
  contract_map.emplace(1, std::move(caller_contract));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  auto callee_xdr = make_native_contract(0);
  write_contract(callee_xdr);
  write_deployment(kCalleeAddress, callee_xdr);

  auto caller_xdr = make_native_contract(1);
  write_contract(caller_xdr);
  write_deployment(kCallerAddress, caller_xdr);

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx =
              Transaction{
                  .invocation =
                      Invocation{
                          .invoked_address = kCallerAddress,
                          .entrypoint = entrypoint_from_method_id(0),
                          .gas_limit = kDefaultMaxTxGas,
                          .calldata = {},
                      },
                  .uniquifier = make_new_uniquifier(),
              }},
      *runtime_context);

  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());
}

// === Post-redesign Invoke frame-status semantics ===
//
// The frame outcome (Return/Abort/Fault) is reported through
// CopyableInvokeOutputs.frame_status, NOT the SyscallErrorCode. Any child frame
// that actually RAN makes Invoke return kSyscallErrorCodeNone; the success vs.
// revert vs. fault distinction lives in frame_status. A nonzero error code now
// means only "the call was rejected before a child frame ran" and is a no-op.

// A child that manually reverts: Invoke returns None, frame_status == Abort,
// and the abort buffer remains readable via GetReturnedBuffer.
TEST_F(InvokeErrorHandlingTest, ManualRevertReportsFrameStatusAbort)
{
  constexpr ContractAddress kCalleeAddress = make_contract_address(0);
  constexpr ContractAddress kOrchestratorAddress = make_contract_address(1);
  constexpr std::string_view kRevertPayload = "REVERTED!";

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_callee;
  fns_callee.emplace(0,
                     [kRevertPayload](NativeSyscallContext &ctx)
                         -> x23::Async<InvokeStatus<void>> {
                       ReturnBuffer buffer;
                       buffer.resize_uninitialized(kRevertPayload.size());
                       std::memcpy(buffer.data(), kRevertPayload.data(),
                                   kRevertPayload.size());
                       ctx.handler().set_return_buffer(std::move(buffer), true,
                                                       {});
                       co_return InvokeStatus<void>{};
                     });
  auto callee_contract =
      std::make_unique<NativeContract>(std::move(fns_callee));

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_orch;
  fns_orch.emplace(
      0,
      [kCalleeAddress, kRevertPayload](
          NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        CopyableInvokeInputs inputs{.entrypoint_id = 0,
                                    .gas_limit = UINT64_MAX,
                                    .flags = 0};
        CopyableInvokeOutputs outputs{};
        auto r = co_await ctx.syscall<SyscallNo::kInvoke>(
            kCalleeAddress, std::span<const std::byte>{}, std::span<uint32_t>{},
            inputs, outputs);
        EXPECT_TRUE(r.has_value());
        if (r.has_value()) {
          EXPECT_EQ(r.value(), SyscallErrorCode::kSyscallErrorCodeNone);
        }
        EXPECT_EQ(outputs.frame_status, InvocationFrameStatusCode::Abort);
        EXPECT_EQ(static_cast<size_t>(outputs.return_buffer_len),
                  kRevertPayload.size());
        EXPECT_EQ(outputs.returned_auth_token_count, 0U);

        auto status = ctx.handler().get_return_buffer();
        EXPECT_TRUE(status.has_value());
        if (status.has_value() && (*status).has_value()) {
          EXPECT_EQ((**status)->size(), kRevertPayload.size());
          EXPECT_EQ(std::memcmp((**status)->data(), kRevertPayload.data(),
                                kRevertPayload.size()),
                    0);
        }
        else {
          ADD_FAILURE() << "abort buffer should be readable after revert";
        }
        co_return InvokeStatus<void>{};
      });
  auto orchestrator_contract =
      std::make_unique<NativeContract>(std::move(fns_orch));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(callee_contract));
  contract_map.emplace(1, std::move(orchestrator_contract));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  auto callee_xdr = make_native_contract(0);
  write_contract(callee_xdr);
  write_deployment(kCalleeAddress, callee_xdr);
  auto orchestrator_xdr = make_native_contract(1);
  write_contract(orchestrator_xdr);
  write_deployment(kOrchestratorAddress, orchestrator_xdr);

  // The orchestrator is the root invoked address; committing its transaction
  // consumes one replay-cache entry charged to it.
  setup_grant_storage_token(kOrchestratorAddress, replay_cache_cost_charged(1));

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{
                                    .invoked_address = kOrchestratorAddress,
                                    .entrypoint = entrypoint_from_method_id(0),
                                    .gas_limit = kDefaultMaxTxGas,
                                    .calldata = {}},
                            .uniquifier = make_new_uniquifier()}},
      *runtime_context);
  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());
  ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
}

// A child that traps/faults: Invoke returns None, frame_status == Fault, and
// GetReturnedBuffer reports no buffer available.
TEST_F(InvokeErrorHandlingTest, ChildFaultReportsFrameStatusFault)
{
  constexpr ContractAddress kCalleeAddress = make_contract_address(0);
  constexpr ContractAddress kOrchestratorAddress = make_contract_address(1);

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_callee;
  fns_callee.emplace(
      0, [](NativeSyscallContext & /*ctx*/) -> x23::Async<InvokeStatus<void>> {
        co_return InvokeError{InvokeErrorCode::Deterministic};
      });
  auto callee_contract =
      std::make_unique<NativeContract>(std::move(fns_callee));

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_orch;
  fns_orch.emplace(
      0,
      [kCalleeAddress](
          NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        CopyableInvokeInputs inputs{.entrypoint_id = 0,
                                    .gas_limit = UINT64_MAX,
                                    .flags = 0};
        CopyableInvokeOutputs outputs{};
        auto r = co_await ctx.syscall<SyscallNo::kInvoke>(
            kCalleeAddress, std::span<const std::byte>{}, std::span<uint32_t>{},
            inputs, outputs);
        EXPECT_TRUE(r.has_value());
        if (r.has_value()) {
          EXPECT_EQ(r.value(), SyscallErrorCode::kSyscallErrorCodeNone);
        }
        EXPECT_EQ(outputs.frame_status, InvocationFrameStatusCode::Fault);
        EXPECT_EQ(static_cast<size_t>(outputs.return_buffer_len), 0U);
        EXPECT_EQ(outputs.returned_auth_token_count, 0U);

        auto status = ctx.handler().get_return_buffer();
        EXPECT_TRUE(status.has_value());
        if (status.has_value()) {
          EXPECT_FALSE((*status).has_value());
          if (!(*status).has_value()) {
            EXPECT_EQ(
                (*status).error().code(),
                SyscallErrorCode::kSyscallErrorCodeNoReturnBufferAvailable);
          }
        }
        co_return InvokeStatus<void>{};
      });
  auto orchestrator_contract =
      std::make_unique<NativeContract>(std::move(fns_orch));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(callee_contract));
  contract_map.emplace(1, std::move(orchestrator_contract));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  auto callee_xdr = make_native_contract(0);
  write_contract(callee_xdr);
  write_deployment(kCalleeAddress, callee_xdr);
  auto orchestrator_xdr = make_native_contract(1);
  write_contract(orchestrator_xdr);
  write_deployment(kOrchestratorAddress, orchestrator_xdr);

  // The orchestrator is the root invoked address; committing its transaction
  // consumes one replay-cache entry charged to it.
  setup_grant_storage_token(kOrchestratorAddress, replay_cache_cost_charged(1));

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{
                                    .invoked_address = kOrchestratorAddress,
                                    .entrypoint = entrypoint_from_method_id(0),
                                    .gas_limit = kDefaultMaxTxGas,
                                    .calldata = {}},
                            .uniquifier = make_new_uniquifier()}},
      *runtime_context);
  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());
  ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
}

// Issue #1909, locked in as working-as-intended: an Invoke rejected before a
// child frame runs (here, an undeployed target) returns a nonzero error code
// and is a no-op on the parent's most-recent-child return slot, so
// GetReturnedBuffer still returns the buffer from the prior child that ran.
TEST_F(InvokeErrorHandlingTest, RejectedInvokeIsNoOpOnPriorReturnBuffer)
{
  constexpr ContractAddress kCalleeAddress = make_contract_address(0);
  constexpr ContractAddress kOrchestratorAddress = make_contract_address(1);
  constexpr ContractAddress kMissingAddress = make_contract_address(2);
  constexpr std::string_view kPayload = "OK!!";

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_callee;
  fns_callee.emplace(
      0,
      [kPayload](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        ReturnBuffer buffer;
        buffer.resize_uninitialized(kPayload.size());
        std::memcpy(buffer.data(), kPayload.data(), kPayload.size());
        ctx.handler().set_return_buffer(std::move(buffer), false, {});
        co_return InvokeStatus<void>{};
      });
  auto callee_contract =
      std::make_unique<NativeContract>(std::move(fns_callee));

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_orch;
  fns_orch.emplace(
      0,
      [kCalleeAddress, kMissingAddress,
       kPayload](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        // 1) A child that runs and returns normally seeds the slot.
        CopyableInvokeInputs ok_inputs{.entrypoint_id = 0,
                                       .gas_limit = UINT64_MAX,
                                       .flags = 0};
        CopyableInvokeOutputs ok_outputs{};
        auto r1 = co_await ctx.syscall<SyscallNo::kInvoke>(
            kCalleeAddress, std::span<const std::byte>{}, std::span<uint32_t>{},
            ok_inputs, ok_outputs);
        EXPECT_TRUE(r1.has_value());
        if (r1.has_value()) {
          EXPECT_EQ(r1.value(), SyscallErrorCode::kSyscallErrorCodeNone);
        }
        EXPECT_EQ(ok_outputs.frame_status, InvocationFrameStatusCode::Return);
        EXPECT_EQ(static_cast<size_t>(ok_outputs.return_buffer_len),
                  kPayload.size());

        // 2) An invoke rejected before a child frame runs (undeployed target).
        CopyableInvokeInputs bad_inputs{.entrypoint_id = 0,
                                        .gas_limit = UINT64_MAX,
                                        .flags = 0};
        CopyableInvokeOutputs bad_outputs{};
        auto r2 = co_await ctx.syscall<SyscallNo::kInvoke>(
            kMissingAddress, std::span<const std::byte>{},
            std::span<uint32_t>{}, bad_inputs, bad_outputs);
        EXPECT_TRUE(r2.has_value());
        if (r2.has_value()) {
          EXPECT_EQ(r2.value(),
                    SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput);
        }

        // 3) The prior child's co_return buffer is still readable (no-op on
        // slot).
        auto status = ctx.handler().get_return_buffer();
        EXPECT_TRUE(status.has_value());
        if (status.has_value() && (*status).has_value()) {
          EXPECT_EQ((**status)->size(), kPayload.size());
          EXPECT_EQ(std::memcmp((**status)->data(), kPayload.data(),
                                kPayload.size()),
                    0);
        }
        else {
          ADD_FAILURE() << "prior child co_return buffer should survive a "
                           "rejected invoke";
        }
        co_return InvokeStatus<void>{};
      });
  auto orchestrator_contract =
      std::make_unique<NativeContract>(std::move(fns_orch));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(callee_contract));
  contract_map.emplace(1, std::move(orchestrator_contract));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  auto callee_xdr = make_native_contract(0);
  write_contract(callee_xdr);
  write_deployment(kCalleeAddress, callee_xdr);
  auto orchestrator_xdr = make_native_contract(1);
  write_contract(orchestrator_xdr);
  write_deployment(kOrchestratorAddress, orchestrator_xdr);

  // The orchestrator is the root invoked address; committing its transaction
  // consumes one replay-cache entry charged to it.
  setup_grant_storage_token(kOrchestratorAddress, replay_cache_cost_charged(1));

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{
                                    .invoked_address = kOrchestratorAddress,
                                    .entrypoint = entrypoint_from_method_id(0),
                                    .gas_limit = kDefaultMaxTxGas,
                                    .calldata = {}},
                            .uniquifier = make_new_uniquifier()}},
      *runtime_context);
  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());
  ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
}

// Issue #2973: a self-invoke is rejected as kReentrance *before* the host
// materializes the caller's calldata. A rejected invoke reports gas 0, so a
// pre-rejection copy would be host allocation/memcpy work, proportional to a
// contract-chosen length, that a contract could repeat for free.
//
// Statement order is not otherwise observable, so the probe is a calldata span
// the host cannot possibly copy: one byte longer than Calldata's maximum size.
// Reaching the copy throws x23::XdrLengthError out of the syscall body, which
// wrap_after_parse turns into HostFnErrorCode::Unrecoverable -- so the pre-fix
// ordering fails this test with a structured error rather than a crash, and the
// span itself is never read either way. Only a native caller can build a span
// that long (rv32 spans are u32-bounded), which is exactly why it
// works as an ordering probe rather than as a reachable guest input.
//
// The span still has to describe real memory: forming one over a range that
// does not exist is undefined even if no element is read, and a hardened
// standard library would abort here rather than at the assertion below. So
// reserve the range PROT_NONE -- address space only, nothing committed, and
// nothing ever read from it.
TEST_F(InvokeErrorHandlingTest, SelfInvokeRejectedBeforeCalldataCopy)
{
  constexpr ContractAddress kSelfAddress = make_contract_address(0);

  size_t const uncopyable_len = Calldata::max_size() + 1;
  void *reservation = mmap(nullptr, uncopyable_len, PROT_NONE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (reservation == MAP_FAILED) {
    GTEST_SKIP() << "could not reserve " << uncopyable_len
                 << " bytes of address space for the uncopyable-span probe";
  }
  x23::Defer unmap([&] { munmap(reservation, uncopyable_len); });
  std::span<const std::byte> const uncopyable_calldata(
      static_cast<std::byte const *>(reservation), uncopyable_len);

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_self;
  fns_self.emplace(
      0,
      [kSelfAddress, uncopyable_calldata](
          NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        CopyableInvokeInputs inputs{.entrypoint_id = 0,
                                    .gas_limit = UINT64_MAX,
                                    .flags = 0};
        CopyableInvokeOutputs outputs{};

        auto const gas_before = ctx.total_gas_consumed();
        auto r = co_await ctx.syscall<SyscallNo::kInvoke>(kSelfAddress,
                                                          uncopyable_calldata,
                                                          std::span<uint32_t>{},
                                                          inputs, outputs);
        auto const gas_after = ctx.total_gas_consumed();

        if (!r.has_value()) {
          ADD_FAILURE() << "self-invoke failed while handling its calldata "
                           "instead of being rejected as reentrant";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        EXPECT_EQ(r.value(), SyscallErrorCode::kSyscallErrorCodeReentrance);
        // The rejection still does no work -- no child frame, no calldata
        // copied -- but it is no longer free: the caller crossed into the host
        // to ask, and pays kSyscallBaseCost for that. Otherwise a contract
        // could spin on rejected reentrant invokes at no cost.
        EXPECT_EQ(gas_after, gas_before + kSyscallBaseCost);
        co_return InvokeStatus<void>{};
      });
  auto self_contract = std::make_unique<NativeContract>(std::move(fns_self));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(self_contract));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  auto self_xdr = make_native_contract(0);
  write_contract(self_xdr);
  write_deployment(kSelfAddress, self_xdr);

  // The self-invoking contract is the root invoked address; committing its
  // transaction consumes one replay-cache entry charged to it.
  setup_grant_storage_token(kSelfAddress, replay_cache_cost_charged(1));

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{.invoked_address = kSelfAddress,
                                           .entrypoint =
                                               entrypoint_from_method_id(0),
                                           .gas_limit = kDefaultMaxTxGas,
                                           .calldata = {}},
                            .uniquifier = make_new_uniquifier()}},
      *runtime_context);
  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());
  ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
}

// #4949: Invoke pays for the calldata it copies, even when invoke() then
// rejects the call. An undeployed target is rejected only after the copy, so it
// is the case that used to be free (#4793).
TEST_F(InvokeErrorHandlingTest, InvokeChargesForCalldataCopied)
{
  constexpr ContractAddress kCallerAddress = make_contract_address(0);
  constexpr ContractAddress kMissingAddress = make_contract_address(1);
  constexpr size_t kCalldataLen = 1024;

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns;
  fns.emplace(0,
              [kMissingAddress](
                  NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
                const std::array<std::byte, kCalldataLen> calldata{};
                CopyableInvokeInputs inputs{.entrypoint_id = 0,
                                            .gas_limit = UINT64_MAX,
                                            .flags = 0};
                CopyableInvokeOutputs outputs{};

                auto const gas_before = ctx.total_gas_consumed();
                auto r = co_await ctx.syscall<SyscallNo::kInvoke>(
                    kMissingAddress, std::span<const std::byte>(calldata),
                    std::span<uint32_t>{}, inputs, outputs);
                EXPECT_TRUE(r.has_value());
                if (r.has_value()) {
                  EXPECT_EQ(
                      r.value(),
                      SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput);
                }
                EXPECT_EQ(ctx.total_gas_consumed(),
                          gas_before + kSyscallBaseCost +
                              GasCost::guest_buffer_copy(kCalldataLen));
                co_return InvokeStatus<void>{};
              });

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::make_unique<NativeContract>(std::move(fns)));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  auto caller_xdr = make_native_contract(0);
  write_contract(caller_xdr);
  write_deployment(kCallerAddress, caller_xdr);
  setup_grant_storage_token(kCallerAddress, replay_cache_cost_charged(1));

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{.invoked_address = kCallerAddress,
                                           .entrypoint =
                                               entrypoint_from_method_id(0),
                                           .gas_limit = kDefaultMaxTxGas,
                                           .calldata = {}},
                            .uniquifier = make_new_uniquifier()}},
      *runtime_context);
  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());
  ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
}

// NOLINTEND(bugprone-exception-escape)
} // namespace hogd
