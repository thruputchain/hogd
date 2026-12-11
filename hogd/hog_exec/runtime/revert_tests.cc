#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/runtime/gas_cost_table.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/runtime/syscall_entry_outer.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "hogd/hog_exec/runtime/test_util/wire_item.h"
#include "invoke_args.hh"
#include "invoke_flag.hh"
#include "rpc_types.hh"
#include "storage_item.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"

namespace hogd {
// NOLINTBEGIN(bugprone-exception-escape)

// NOLINTNEXTLINE(misc-use-internal-linkage)
class RevertTest : public ::testing::Test,
                   public NativeContractTestFramework {};

// NOLINTBEGIN(bugprone-unchecked-optional-access)

// Check on how a root frame reverts,
// when the reverting frame is the root frame.
TEST_F(RevertTest, RootFrameReverts)
{
  // Native contract with one method.  The method performs a bytestring write,
  // and then the contract reverts.
  // Test should check that the contract executes successfully, and the
  // transaction commits successfully, but the bytestring is not written.

  // Contract address
  ContractAddress contract_addr = make_contract_address(1);

  // Bytestring to write
  auto str_hello = make_bytestring("hello");
  auto key = make_storage_key("test");

  // Deploy contract with one method that writes a bytestring and then reverts
  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns;
  fns.emplace(
      0,
      [str_hello,
       key](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        // Write the bytestring to storage
        auto res = co_await ctx.syscall<SyscallNo::kBytestringSet>(
            key, std::as_bytes(std::span(str_hello)));
        if (!res.has_value() ||
            res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE()
              << "RootFrameReverts: Failed to set bytestring in method 0";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        // Now revert the transaction
        ctx.handler().set_return_buffer(ReturnBuffer{}, true);
        co_return InvokeStatus<void>{};
      });
  auto native_contract = std::make_unique<NativeContract>(std::move(fns));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(native_contract));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  // Deploy contract and grant storage tokens
  auto contract = make_native_contract(0);
  write_contract(contract);
  write_deployment(contract_addr, contract);
  setup_grant_storage_token(contract_addr, 1'000'000'000);

  // Invoke the contract method
  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{.invoked_address = contract_addr,
                                           .entrypoint =
                                               entrypoint_from_method_id(0),
                                           .gas_limit = kDefaultMaxTxGas,
                                           .calldata = {}},
                            .uniquifier = make_new_uniquifier()}},
      *runtime_context);

  // Execute the transaction - it should succeed
  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());

  // Commit the transaction - it should succeed
  auto commit_res = handler.try_commit_transaction()();
  ASSERT_EQ(commit_res, ExecResult::ExecResultTxRootFrameReverted);

  advance_block();

  // Check that the bytestring was NOT written (due to the revert)
  auto data_addrkey = make_contract_data_addrkey(contract_addr, "test");
  auto data_item_opt = lookup_storage_item_from_db(data_addrkey);
  ASSERT_FALSE(data_item_opt.has_value());
}

// Test cross-contract nested frame revert with try_invoke.
//
// Four contracts in a call chain (no reentrance):
//
//   addr_0:0 --try_invoke--> addr_1:0 --try_invoke--> addr_2:0 --try_invoke-->
//   addr_3:0
//                             (reverts)                (writes "test1") (writes
//                             "test2")
//
// addr_1 manually reverts after addr_2's try_invoke succeeds. This should
// undo all state changes from addr_2 and addr_3.
//
// After the revert, addr_0 invokes check methods on addr_2 and addr_3 that
// verify the bytestrings are absent from their own storage.
//
// Post-commit: neither bytestring is written.
TEST_F(RevertTest, NestedFrameWithTryInvokeReverts)
{
  ContractAddress addr_0 = make_contract_address(0);
  ContractAddress addr_1 = make_contract_address(1);
  ContractAddress addr_2 = make_contract_address(2);
  ContractAddress addr_3 = make_contract_address(3);

  auto str_hello = make_bytestring("hello");
  auto str_world = make_bytestring("world");
  auto key1 = make_storage_key("test1");
  auto key2 = make_storage_key("test2");

  // Contract 0 (addr_0): try_invoke addr_1:0, assert frame status Abort,
  // then invoke check methods on addr_2 and addr_3 to verify writes are gone.
  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_0;
  fns_0.emplace(
      0,
      [addr_1, addr_2,
       addr_3](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        // try_invoke addr_1:0
        CopyableInvokeOutputs r1_outputs{};
        auto r1 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::TryInvoke),
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              addr_1, std::span<const std::byte>{}, std::span<uint32_t>{},
              inputs, r1_outputs);
        }();
        if (!r1.has_value()) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        // addr_1 manually reverted, so the invoke succeeds
        // (kSyscallErrorCodeNone) and the child frame status is Abort.
        if (r1.value() != SyscallErrorCode::kSyscallErrorCodeNone ||
            r1_outputs.frame_status != InvocationFrameStatusCode::Abort) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        // Invoke addr_2:1 (check method) to verify "test1" is absent
        auto r2_check =
            co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 1,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::None),
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              addr_2, std::span<const std::byte>{}, std::span<uint32_t>{},
              inputs, CopyableInvokeOutputs{});
        }();
        if (!r2_check.has_value() ||
            r2_check.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE()
              << "NestedFrameWithTryInvokeReverts: addr_2 check failed";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        // Invoke addr_3:1 (check method) to verify "test2" is absent
        auto r3_check =
            co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 1,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::None),
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              addr_3, std::span<const std::byte>{}, std::span<uint32_t>{},
              inputs, CopyableInvokeOutputs{});
        }();
        if (!r3_check.has_value() ||
            r3_check.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE()
              << "NestedFrameWithTryInvokeReverts: addr_3 check failed";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        co_return InvokeStatus<void>{};
      });
  auto contract_0 = std::make_unique<NativeContract>(std::move(fns_0));

  // Contract 1 (addr_1): try_invoke addr_2:0, assert success, then manually
  // revert. This undoes all state changes from addr_2 and addr_3.
  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_1;
  fns_1.emplace(
      0, [addr_2](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto r2 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::TryInvoke),
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              addr_2, std::span<const std::byte>{}, std::span<uint32_t>{},
              inputs, CopyableInvokeOutputs{});
        }();
        if (!r2.has_value()) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (r2.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        // Manually revert -- undoes locks acquired by addr_2 and
        // addr_3
        ctx.handler().set_return_buffer(ReturnBuffer{}, true);
        co_return InvokeStatus<void>{};
      });
  auto contract_1 = std::make_unique<NativeContract>(std::move(fns_1));

  // Contract 2 (addr_2):
  //   method 0: write "hello" to "test1", try_invoke addr_3:0
  //   method 1: check that "test1" is absent (verification after revert)
  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_2;
  fns_2.emplace(0,
                [str_hello, key1, addr_3](NativeSyscallContext &ctx)
                    -> x23::Async<InvokeStatus<void>> {
                  auto res = co_await ctx.syscall<SyscallNo::kBytestringSet>(
                      key1, std::as_bytes(std::span(str_hello)));
                  if (!res.has_value() ||
                      res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
                    ADD_FAILURE()
                        << "NestedFrameWithTryInvokeReverts: Failed to "
                           "set bytestring in contract 2";
                    co_return InvokeError{InvokeErrorCode::Deterministic};
                  }

                  auto r3 = co_await
                      [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
                    CopyableInvokeInputs inputs{
                        .entrypoint_id = 0,
                        .gas_limit = UINT64_MAX,
                        .flags = std::to_underlying(InvokeFlag::TryInvoke),
                    };
                    co_return co_await ctx.syscall<SyscallNo::kInvoke>(
                        addr_3, std::span<const std::byte>{},
                        std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
                  }();
                  if (!r3.has_value()) {
                    co_return InvokeError{InvokeErrorCode::Deterministic};
                  }
                  if (r3.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
                    co_return InvokeError{InvokeErrorCode::Deterministic};
                  }

                  co_return InvokeStatus<void>{};
                });
  fns_2.emplace(
      1, [key1](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        RuntimeMemoryLength written_len = 0;
        auto res = co_await ctx.syscall<SyscallNo::kBytestringGet>(
            key1, std::span<std::byte>{}, written_len);
        if (!res.has_value()) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (res.value() == SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE() << "NestedFrameWithTryInvokeReverts: test1 should be "
                           "absent after revert";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });
  auto contract_2 = std::make_unique<NativeContract>(std::move(fns_2));

  // Contract 3 (addr_3):
  //   method 0: write "world" to "test2"
  //   method 1: check that "test2" is absent (verification after revert)
  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_3;
  fns_3.emplace(0,
                [str_world, key2](NativeSyscallContext &ctx)
                    -> x23::Async<InvokeStatus<void>> {
                  auto res = co_await ctx.syscall<SyscallNo::kBytestringSet>(
                      key2, std::as_bytes(std::span(str_world)));
                  if (!res.has_value() ||
                      res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
                    ADD_FAILURE()
                        << "NestedFrameWithTryInvokeReverts: Failed to "
                           "set bytestring in contract 3";
                    co_return InvokeError{InvokeErrorCode::Deterministic};
                  }
                  co_return InvokeStatus<void>{};
                });
  fns_3.emplace(
      1, [key2](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        RuntimeMemoryLength written_len = 0;
        auto res = co_await ctx.syscall<SyscallNo::kBytestringGet>(
            key2, std::span<std::byte>{}, written_len);
        if (!res.has_value()) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (res.value() == SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE() << "NestedFrameWithTryInvokeReverts: test2 should be "
                           "absent after revert";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });
  auto contract_3 = std::make_unique<NativeContract>(std::move(fns_3));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(contract_0));
  contract_map.emplace(1, std::move(contract_1));
  contract_map.emplace(2, std::move(contract_2));
  contract_map.emplace(3, std::move(contract_3));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  // Deploy all four contracts and grant storage tokens
  ContractAddress addrs[] = {addr_0, addr_1, addr_2, addr_3};
  for (int i = 0; i < 4; ++i) {
    auto c = make_native_contract(i);
    write_contract(c);
    write_deployment(addrs[i], c);
    setup_grant_storage_token(addrs[i], 1'000'000'000);
  }

  // Invoke contract 0 method 0
  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{.invoked_address = addr_0,
                                           .entrypoint =
                                               entrypoint_from_method_id(0),
                                           .gas_limit = kDefaultMaxTxGas,
                                           .calldata = {}},
                            .uniquifier = make_new_uniquifier()}},
      *runtime_context);

  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());

  auto commit_res = handler.try_commit_transaction()();
  ASSERT_EQ(commit_res, ExecResult::ExecResultOK);

  advance_block();

  // Post-commit: neither bytestring should have been written
  auto data_addrkey1 = make_contract_data_addrkey(addr_2, "test1");
  auto data_item1_opt = lookup_storage_item_from_db(data_addrkey1);
  ASSERT_FALSE(data_item1_opt.has_value());

  auto data_addrkey2 = make_contract_data_addrkey(addr_3, "test2");
  auto data_item2_opt = lookup_storage_item_from_db(data_addrkey2);
  ASSERT_FALSE(data_item2_opt.has_value());
}

TEST_F(RevertTest, GetReturnBufferOnFault)
{
  // Two native contracts (no self-reentrance):
  //
  //   addr_fault:0    immediately returns a deterministic fault
  //   addr_caller:0   invokes addr_fault:0, then
  //   syscall_GetReturnedBuffer_inner
  //
  // The caller should observe kSyscallErrorCodeNoReturnBufferAvailable after
  // the nested invoke faults.

  ContractAddress addr_fault = make_contract_address(2);
  ContractAddress addr_caller = make_contract_address(3);

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_fault;
  fns_fault.emplace(0,
                    [](NativeSyscallContext & /*unused*/)
                        -> x23::Async<InvokeStatus<void>> {
                      co_return InvokeError{InvokeErrorCode::Deterministic};
                    });
  auto contract_fault = std::make_unique<NativeContract>(std::move(fns_fault));

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_caller;
  fns_caller.emplace(
      0,
      [addr_fault](
          NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        CopyableInvokeOutputs r0_outputs{};
        auto r0 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::None),
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              addr_fault, std::span<const std::byte>{}, std::span<uint32_t>{},
              inputs, r0_outputs);
        }();
        if (!r0.has_value()) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        // The child frame faulted, so the invoke now succeeds
        // (kSyscallErrorCodeNone) with frame status Fault.
        if (r0.value() != SyscallErrorCode::kSyscallErrorCodeNone ||
            r0_outputs.frame_status != InvocationFrameStatusCode::Fault) {
          ADD_FAILURE() << "GetReturnBufferOnFault: Expected nested invoke "
                           "to report frame status Fault";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        ReturnBuffer buffer;
        RuntimeMemoryLength written_len = 0;
        uint32_t returned_auth_token_start = 0;
        uint32_t returned_auth_token_count = 0;

        auto res = co_await ctx.syscall<SyscallNo::kGetReturnedBuffer>(
            std::as_writable_bytes(std::span(buffer)), written_len,
            returned_auth_token_start, returned_auth_token_count);
        if (!res.has_value()) {
          ADD_FAILURE()
              << "GetReturnBufferOnFault: Failed to get co_return buffer";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (res.value() !=
            SyscallErrorCode::kSyscallErrorCodeNoReturnBufferAvailable) {
          ADD_FAILURE() << "GetReturnBufferOnFault: Expected "
                           "kSyscallErrorCodeNoReturnBufferAvailable, got: "
                        << static_cast<int32_t>(res.value());
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        co_return InvokeStatus<void>{};
      });
  auto contract_caller =
      std::make_unique<NativeContract>(std::move(fns_caller));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(contract_fault));
  contract_map.emplace(1, std::move(contract_caller));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  // Deploy both contracts and grant storage tokens
  ContractAddress addrs[] = {addr_fault, addr_caller};
  for (int i = 0; i < 2; ++i) {
    auto c = make_native_contract(i);
    write_contract(c);
    write_deployment(addrs[i], c);
    setup_grant_storage_token(addrs[i], 1'000'000'000);
  }

  // Invoke caller method 0
  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{.invoked_address = addr_caller,
                                           .entrypoint =
                                               entrypoint_from_method_id(0),
                                           .gas_limit = kDefaultMaxTxGas,
                                           .calldata = {}},
                            .uniquifier = make_new_uniquifier()}},
      *runtime_context);

  // Execute the transaction - it should succeed
  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());

  // Commit the transaction - it should succeed
  auto commit_res = handler.try_commit_transaction()();
  ASSERT_EQ(commit_res, ExecResult::ExecResultOK);

  advance_block();
}

// Regression test for issue 1745: a manually-reverted TryInvoke child that
// wrote storage should report frame status Abort + abort payload regardless of
// whether another transaction holds a conflicting reservation on the
// discarded key.
TEST_F(RevertTest, ManualRevertTryInvokeWithConflictPreservesAbortBuffer)
{
  constexpr ContractAddress kAddrParent = make_contract_address(10);
  constexpr ContractAddress kAddrChild = make_contract_address(11);
  constexpr auto kConflictKey = make_storage_key("conflict_key");

  auto abort_payload = make_bytestring("manual_revert_payload");

  // Parent: TryInvoke the child, then assert frame status Abort + abort
  // payload.
  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_parent;
  fns_parent.emplace(
      0,
      [abort_payload, kAddrChild](
          NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        CopyableInvokeInputs inputs{
            .entrypoint_id = 0,
            .gas_limit = ctx.gas_remaining(),
            .flags = std::to_underlying(InvokeFlag::TryInvoke),
        };
        CopyableInvokeOutputs outputs{};
        auto r = co_await ctx.syscall<SyscallNo::kInvoke>(
            kAddrChild, std::span<const std::byte>{}, std::span<uint32_t>{},
            inputs, outputs);
        if (!r.has_value()) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        // The child manually reverted, so the invoke succeeds
        // (kSyscallErrorCodeNone) and reports frame status Abort.
        if (r.value() != SyscallErrorCode::kSyscallErrorCodeNone ||
            outputs.frame_status != InvocationFrameStatusCode::Abort) {
          ADD_FAILURE() << "Expected frame status Abort, got "
                        << static_cast<int32_t>(outputs.frame_status);
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (outputs.return_buffer_len != abort_payload.size()) {
          ADD_FAILURE() << "Abort payload length mismatch: expected "
                        << abort_payload.size() << ", got "
                        << outputs.return_buffer_len;
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        auto status = ctx.handler().get_return_buffer();
        if (!status.has_value()) {
          co_return status.error().to_invoke_error();
        }
        if (!status.value().has_value()) {
          ADD_FAILURE() << "Abort payload should be available";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        // Compared as ranges: the return buffer and a bytestring are
        // separately bounded XDR types, so they are not the same type.
        if (!std::ranges::equal(*status.value().value(), abort_payload)) {
          ADD_FAILURE() << "Abort payload content mismatch";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });
  auto contract_parent =
      std::make_unique<NativeContract>(std::move(fns_parent));

  // Child: write to kConflictKey, then manually revert with abort payload.
  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_child;
  fns_child.emplace(
      0,
      [abort_payload, kConflictKey](
          NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto child_data = make_bytestring("child_state");
        auto res = co_await ctx.syscall<SyscallNo::kBytestringSet>(
            kConflictKey, std::as_bytes(std::span(child_data)));
        if (!res.has_value() ||
            res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        ReturnBuffer buffer(abort_payload.begin(), abort_payload.end());
        ctx.handler().set_return_buffer(std::move(buffer), true);
        co_return InvokeStatus<void>{};
      });
  auto contract_child = std::make_unique<NativeContract>(std::move(fns_child));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(contract_parent));
  contract_map.emplace(1, std::move(contract_child));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  auto parent_xdr = make_native_contract(0);
  auto child_xdr = make_native_contract(1);
  write_contract(parent_xdr);
  write_contract(child_xdr);
  write_deployment(kAddrParent, parent_xdr);
  write_deployment(kAddrChild, child_xdr);
  setup_grant_storage_token(kAddrParent, 1'000'000'000);
  setup_grant_storage_token(kAddrChild, 1'000'000'000);

  // Create a conflicting reservation on kConflictKey from another transaction.
  auto conflict_addrkey =
      make_contract_data_addrkey(kAddrChild, "conflict_key");
  auto locker_tx = make_new_per_tx_db_proxy();
  locker_tx.add_delta(conflict_addrkey, make_bytestring_delta("locker"),
                      std::to_underlying(StorageDeltaFlags::None));
  auto lock_res = locker_tx.try_push_current_subtransaction()();
  ASSERT_TRUE(lock_res.has_value());
  ASSERT_TRUE(lock_res.value());

  // Run the parent transaction — should succeed with child frame status Abort.
  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{.invoked_address = kAddrParent,
                                           .entrypoint =
                                               entrypoint_from_method_id(0),
                                           .gas_limit = kDefaultMaxTxGas,
                                           .calldata = {}},
                            .uniquifier = make_new_uniquifier()}},
      *runtime_context);
  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());
  ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);

  // Clean up the locker transaction.
  ASSERT_TRUE(locker_tx.abort_transaction()().has_value());

  advance_block();

  // The child's discarded write should not be committed.
  auto child_item = lookup_storage_item_from_db(conflict_addrkey);
  ASSERT_FALSE(child_item.has_value());
}

// Regression test for issue 1745: proposal mode should not log a
// nondeterministic bit for a manually-reverted TryInvoke child's discarded
// writes, and validation mode should agree.
TEST_F(RevertTest, ManualRevertTryInvokeProposalValidationAgreement)
{
  constexpr ContractAddress kAddrParent = make_contract_address(20);
  constexpr ContractAddress kAddrChild = make_contract_address(21);
  constexpr auto kWriteKey = make_storage_key("write_key");

  // Parent: TryInvoke the child.
  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_parent;
  fns_parent.emplace(
      0,
      [kAddrChild](
          NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        CopyableInvokeInputs inputs{
            .entrypoint_id = 0,
            .gas_limit = ctx.gas_remaining(),
            .flags = std::to_underlying(InvokeFlag::TryInvoke),
        };
        CopyableInvokeOutputs outputs{};
        auto r = co_await ctx.syscall<SyscallNo::kInvoke>(
            kAddrChild, std::span<const std::byte>{}, std::span<uint32_t>{},
            inputs, outputs);
        if (!r.has_value()) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        // The child manually reverted, so the invoke succeeds
        // (kSyscallErrorCodeNone) and reports frame status
        // Abort.
        if (r.value() != SyscallErrorCode::kSyscallErrorCodeNone ||
            outputs.frame_status != InvocationFrameStatusCode::Abort) {
          ADD_FAILURE() << "Expected frame status Abort, got "
                        << static_cast<int32_t>(outputs.frame_status);
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });
  auto contract_parent =
      std::make_unique<NativeContract>(std::move(fns_parent));

  // Child: write to storage, then manually revert.
  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_child;
  fns_child.emplace(
      0,
      [kWriteKey](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto data = make_bytestring("written");
        auto res = co_await ctx.syscall<SyscallNo::kBytestringSet>(
            kWriteKey, std::as_bytes(std::span(data)));
        if (!res.has_value() ||
            res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        ctx.handler().set_return_buffer(ReturnBuffer{}, true);
        co_return InvokeStatus<void>{};
      });
  auto contract_child = std::make_unique<NativeContract>(std::move(fns_child));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(contract_parent));
  contract_map.emplace(1, std::move(contract_child));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  auto parent_xdr = make_native_contract(0);
  auto child_xdr = make_native_contract(1);
  write_contract(parent_xdr);
  write_contract(child_xdr);
  write_deployment(kAddrParent, parent_xdr);
  write_deployment(kAddrChild, child_xdr);
  setup_grant_storage_token(kAddrParent, 1'000'000'000);
  setup_grant_storage_token(kAddrChild, 1'000'000'000);

  Transaction tx{.invocation =
                     Invocation{.invoked_address = kAddrParent,
                                .entrypoint = entrypoint_from_method_id(0),
                                .gas_limit = kDefaultMaxTxGas,
                                .calldata = {}},
                 .uniquifier = make_new_uniquifier()};

  // Proposal mode: run and extract proposal data.
  auto proposal_handler = make_new_system_call_handler(tx, *runtime_context);
  auto proposal_res = proposal_handler.root_invoke()();
  ASSERT_TRUE(proposal_res.is_root_success());
  auto proposal_data = proposal_handler.extract_proposal_data();
  ASSERT_TRUE(proposal_handler.abort_transaction()().has_value());

  // No nondeterministic bit should have been logged.
  EXPECT_EQ(proposal_data.nondeterministic_bit_count, 0U);

  // Validation mode: replay with the proposal data.
  discard_block(BlockExecutionMode::kBlockExecutionModeValidation);

  auto validation_handler =
      make_new_system_call_handler_validation(tx, *runtime_context,
                                              proposal_data);
  auto validation_res = validation_handler.root_invoke()();
  ASSERT_TRUE(validation_res.is_root_success());
  ASSERT_EQ(validation_handler.try_commit_transaction()(),
            ExecResult::ExecResultOK);
}

// A key's load is charged once per transaction, even when a reverted frame
// drops the view and a later frame has to load the key over again.
//
//   addr_0:0
//     --try_invoke--> addr_1:0   reads K -- the transaction's first touch, so
//                                it pays kDBRPCCost -- then manually reverts
//     --try_invoke--> addr_1:1   reads K again. The reverted frame took its
//                                view with it, so this really does load a
//                                second time, but the block's snapshot cache
//                                is not rolled back and serves it. That is not
//                                a second database read and is not charged.
//
// Both reads live in addr_1 because a storage key is scoped to the contract
// that reads it; the same key string in addr_0 would be a different key.
TEST_F(RevertTest, RepeatedLoadAfterRevertChargedOnce)
{
  ContractAddress addr_0 = make_contract_address(0);
  ContractAddress addr_1 = make_contract_address(1);
  auto key = make_storage_key("cold");

  // Seed the key so the loads have a real row to find.
  write_item(make_contract_data_addrkey(addr_1, "cold"),
             make_bytestring_item(make_bytestring("value")));

  // addr_0: two try_invokes of addr_1, each of which reverts.
  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_0;
  fns_0.emplace(
      0, [addr_1](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        for (uint32_t method : {0U, 1U}) {
          CopyableInvokeOutputs outputs{};
          auto r =
              co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
            CopyableInvokeInputs inputs{
                .entrypoint_id = method,
                .gas_limit = UINT64_MAX,
                .flags = std::to_underlying(InvokeFlag::TryInvoke),
            };
            co_return co_await ctx.syscall<SyscallNo::kInvoke>(
                addr_1, std::span<const std::byte>{}, std::span<uint32_t>{},
                inputs, outputs);
          }();
          if (!r.has_value() ||
              r.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
            ADD_FAILURE() << "RepeatedLoadAfterRevertChargedOnce: try_invoke "
                          << method << " did not return cleanly";
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }
          if (outputs.frame_status != InvocationFrameStatusCode::Abort) {
            ADD_FAILURE() << "RepeatedLoadAfterRevertChargedOnce: method "
                          << method << " should have reverted";
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }
        }
        co_return InvokeStatus<void>{};
      });
  auto contract_0 = std::make_unique<NativeContract>(std::move(fns_0));

  // addr_1: read the key, check what the load cost, revert.
  auto read_and_revert = [key](GasAmount expected_load_gas, char const *what) {
    return [key, expected_load_gas,
            what](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
      auto read = co_await ctx.handler().get_bytestring(key);
      if (!read.has_value() || !read.value().result.has_value()) {
        ADD_FAILURE() << "RepeatedLoadAfterRevertChargedOnce: " << what
                      << " read failed";
        co_return InvokeError{InvokeErrorCode::Deterministic};
      }
      EXPECT_EQ(read.value().load_gas, expected_load_gas)
          << "RepeatedLoadAfterRevertChargedOnce: " << what;
      ctx.handler().set_return_buffer(ReturnBuffer{}, true);
      co_return InvokeStatus<void>{};
    };
  };

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_1;
  fns_1.emplace(0, read_and_revert(kDBRPCCost, "first touch"));
  fns_1.emplace(1, read_and_revert(0, "re-load after revert"));
  auto contract_1 = std::make_unique<NativeContract>(std::move(fns_1));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(contract_0));
  contract_map.emplace(1, std::move(contract_1));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  ContractAddress addrs[] = {addr_0, addr_1};
  for (int i = 0; i < 2; ++i) {
    auto c = make_native_contract(i);
    write_contract(c);
    write_deployment(addrs[i], c);
    setup_grant_storage_token(addrs[i], 1'000'000'000);
  }

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{.invoked_address = addr_0,
                                           .entrypoint =
                                               entrypoint_from_method_id(0),
                                           .gas_limit = kDefaultMaxTxGas,
                                           .calldata = {}},
                            .uniquifier = make_new_uniquifier()}},
      *runtime_context);

  ASSERT_TRUE(handler.root_invoke()().is_root_success());
  ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
}

// A delete masks the key from the frame stack, so a read behind it answers
// without reaching the database and pays no load. Reverting the frame takes
// the delete with it, and the next read is the transaction's first real load.
//
//   addr_0:0
//     --try_invoke--> addr_1:0   deletes K, then reads it: the read is served
//                                by the DeletedItem view, so it costs nothing.
//                                Manually reverts.
//     --invoke------> addr_1:1   reads K: the delete is gone, so this loads
//                                for the first time and pays kDBRPCCost.
//
// This is the case the charge has to get right in the other direction from
// RepeatedLoadAfterRevertChargedOnce: an earlier touch that never reached the
// database must not consume the transaction's one paid load.
TEST_F(RevertTest, DeleteMasksLoadUntilFrameReverts)
{
  ContractAddress addr_0 = make_contract_address(0);
  ContractAddress addr_1 = make_contract_address(1);
  auto key = make_storage_key("cold");

  write_item(make_contract_data_addrkey(addr_1, "cold"),
             make_bytestring_item(make_bytestring("value")));

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_0;
  fns_0.emplace(
      0, [addr_1](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        CopyableInvokeOutputs deleting{};
        auto r0 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::TryInvoke),
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              addr_1, std::span<const std::byte>{}, std::span<uint32_t>{},
              inputs, deleting);
        }();
        if (!r0.has_value() ||
            r0.value() != SyscallErrorCode::kSyscallErrorCodeNone ||
            deleting.frame_status != InvocationFrameStatusCode::Abort) {
          ADD_FAILURE() << "DeleteMasksLoadUntilFrameReverts: the deleting "
                           "frame should have reverted";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        auto r1 = co_await [&]() -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = 1,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::None),
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              addr_1, std::span<const std::byte>{}, std::span<uint32_t>{},
              inputs, CopyableInvokeOutputs{});
        }();
        if (!r1.has_value() ||
            r1.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE() << "DeleteMasksLoadUntilFrameReverts: the reading "
                           "frame did not return cleanly";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });
  auto contract_0 = std::make_unique<NativeContract>(std::move(fns_0));

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_1;
  // Method 0: delete, read behind the delete, revert.
  fns_1.emplace(
      0, [key](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto del = co_await ctx.syscall<SyscallNo::kDeleteObject>(key);
        if (!del.has_value() ||
            del.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE() << "DeleteMasksLoadUntilFrameReverts: delete failed";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        auto read = co_await ctx.handler().get_bytestring(key);
        if (!read.has_value()) {
          ADD_FAILURE() << "DeleteMasksLoadUntilFrameReverts: read behind the "
                           "delete failed with a system error";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        // The delete is what the read finds, so the key reads as absent.
        EXPECT_FALSE(read.value().result.has_value());
        EXPECT_EQ(read.value().load_gas, 0U)
            << "DeleteMasksLoadUntilFrameReverts: a read served by the "
               "DeletedItem view reaches no database";

        ctx.handler().set_return_buffer(ReturnBuffer{}, true);
        co_return InvokeStatus<void>{};
      });
  // Method 1: read after the delete has been rolled back.
  fns_1.emplace(
      1, [key](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto read = co_await ctx.handler().get_bytestring(key);
        if (!read.has_value() || !read.value().result.has_value()) {
          ADD_FAILURE() << "DeleteMasksLoadUntilFrameReverts: the key should "
                           "be back after the revert";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        EXPECT_EQ(read.value().load_gas, kDBRPCCost)
            << "DeleteMasksLoadUntilFrameReverts: the masked read did not "
               "reach the database, so this one is the first load";
        co_return InvokeStatus<void>{};
      });
  auto contract_1 = std::make_unique<NativeContract>(std::move(fns_1));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(contract_0));
  contract_map.emplace(1, std::move(contract_1));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  ContractAddress addrs[] = {addr_0, addr_1};
  for (int i = 0; i < 2; ++i) {
    auto c = make_native_contract(i);
    write_contract(c);
    write_deployment(addrs[i], c);
    setup_grant_storage_token(addrs[i], 1'000'000'000);
  }

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{.invoked_address = addr_0,
                                           .entrypoint =
                                               entrypoint_from_method_id(0),
                                           .gas_limit = kDefaultMaxTxGas,
                                           .calldata = {}},
                            .uniquifier = make_new_uniquifier()}},
      *runtime_context);

  ASSERT_TRUE(handler.root_invoke()().is_root_success());
  ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
}

// The queue syscalls charge the first-touch load of a key's committed item, as
// the bytestring reads do: once per transaction, and only for a read that
// reaches the database.
//
//   K1 (absent): insert loads it; a second insert finds the in-frame queue.
//   K2 (absent): a peek loads it; a consume after that loads nothing.
//   K3 (absent): delete, then insert: the replacement queue needs no committed
//                item, so inserting, peeking and consuming its own entry load
//                nothing. Only the read past it, which reaches concurrent
//                entries, loads K3.
//   K4: a bytestring written in this frame is not a queue: no load.
TEST_F(RevertTest, QueueSyscallsChargeFirstTouchLoad)
{
  ContractAddress addr_0 = make_contract_address(0);
  auto k1 = make_storage_key("q1");
  auto k2 = make_storage_key("q2");
  auto k3 = make_storage_key("q3");
  auto k4 = make_storage_key("q4");

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_0;
  fns_0.emplace(
      0,
      [k1, k2, k3,
       k4](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto &handler = ctx.handler();
        const std::array<std::byte, 1> entry{std::byte{7}};

        auto insert = [&](StorageKeyContractData const &key)
            -> x23::Async<std::optional<GasAmount>> {
          auto r = co_await handler.retrocausal_queue_insert(key, entry);
          if (!r.has_value() || !r.value().result.has_value()) {
            co_return std::nullopt;
          }
          co_return r.value().load_gas;
        };

        EXPECT_EQ(co_await insert(k1), kDBRPCCost) << "cold insert loads K1";
        EXPECT_EQ(co_await insert(k1), 0U) << "K1's queue is in the frame";

        auto peek =
            co_await handler.retrocausal_queue_consume(k2, /*peek=*/true);
        if (!peek.has_value()) {
          ADD_FAILURE() << "peek of K2 failed with a system error";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        EXPECT_FALSE(peek.value().result.has_value()) << "K2 is empty";
        EXPECT_EQ(peek.value().load_gas, kDBRPCCost) << "cold peek loads K2";
        auto consume =
            co_await handler.retrocausal_queue_consume(k2, /*peek=*/false);
        if (!consume.has_value()) {
          ADD_FAILURE() << "consume of K2 failed with a system error";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        EXPECT_EQ(consume.value().load_gas, 0U) << "K2 is already loaded";

        auto del = co_await ctx.syscall<SyscallNo::kDeleteObject>(k3);
        if (!del.has_value() ||
            del.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE() << "delete of K3 failed";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        EXPECT_EQ(co_await insert(k3), 0U)
            << "the replacement queue loads nothing";
        // Each read of K3 checks both what it returns and what it loads: its
        // own entry (7) or no entry, and the load gas.
        auto read_k3 = [&](bool peek, std::optional<uint8_t> expected_entry,
                           GasAmount expected_gas,
                           std::string_view what) -> x23::Async<void> {
          auto r = co_await handler.retrocausal_queue_consume(k3, peek);
          if (!r.has_value()) {
            ADD_FAILURE() << what << ": system error";
            co_return;
          }
          auto const &result = r.value().result;
          if (expected_entry.has_value()) {
            EXPECT_TRUE(result.has_value() && result.value().size() == 1 &&
                        result.value()[0] == *expected_entry)
                << what;
          }
          else {
            EXPECT_TRUE(
                !result.has_value() &&
                result.error().code() ==
                    SyscallErrorCode::kSyscallErrorCodeNoRetrocausalQueueEntry)
                << what;
          }
          EXPECT_EQ(r.value().load_gas, expected_gas) << what;
        };
        co_await read_k3(/*peek=*/true, 7, 0,
                         "peeking K3's own entry loads nothing");
        co_await read_k3(/*peek=*/false, 7, 0,
                         "consuming K3's own entry loads nothing");
        co_await read_k3(/*peek=*/true, std::nullopt, kDBRPCCost,
                         "a read past K3's own entries loads its concurrent "
                         "entries");
        co_await read_k3(/*peek=*/false, std::nullopt, 0,
                         "K3 is already loaded");

        if (!ctx.handler()
                 .set_bytestring(k4, std::as_bytes(std::span(entry)))
                 .has_value()) {
          ADD_FAILURE() << "write of K4 failed with a system error";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        auto not_queue =
            co_await handler.retrocausal_queue_consume(k4, /*peek=*/true);
        if (!not_queue.has_value()) {
          ADD_FAILURE() << "peek of K4 failed with a system error";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        EXPECT_FALSE(not_queue.value().result.has_value());
        EXPECT_EQ(not_queue.value().load_gas, 0U)
            << "a bytestring in the frame is not a queue and loads nothing";
        co_return InvokeStatus<void>{};
      });

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::make_unique<NativeContract>(std::move(fns_0)));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  auto c = make_native_contract(0);
  write_contract(c);
  write_deployment(addr_0, c);
  setup_grant_storage_token(addr_0, 1'000'000'000);

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx = Transaction{.invocation =
                                Invocation{.invoked_address = addr_0,
                                           .entrypoint =
                                               entrypoint_from_method_id(0),
                                           .gas_limit = kDefaultMaxTxGas,
                                           .calldata = {}},
                            .uniquifier = make_new_uniquifier()}},
      *runtime_context);

  ASSERT_TRUE(handler.root_invoke()().is_root_success());
}

// NOLINTEND(bugprone-unchecked-optional-access)

// NOLINTEND(bugprone-exception-escape)
} // namespace hogd
