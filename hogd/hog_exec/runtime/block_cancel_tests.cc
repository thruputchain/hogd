#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>

#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/native_contracts_test.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "invoke_args.hh"
#include "invoke_flag.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/cleanup.h"

namespace hogd {
// NOLINTBEGIN(bugprone-exception-escape)

// Tests to make sure that cancelling a block in the db is handled gracefully.

// NOLINTNEXTLINE(misc-use-internal-linkage)
class BlockCancelTest : public NativeContractsTest {
protected:
  static constexpr ContractAddress kContractAddress = make_contract_address(0);
};

// Test that runs the root_invoke portion of a transaction,
// then fails when the db has advanced beyond the transaction's block.
TEST_F(BlockCancelTest, CancelBlockBeforeCommit)
{
  // Create a simple native contract that does nothing
  deploy(
      [](NativeSyscallContext & /*unused*/) -> x23::Async<InvokeStatus<void>> {
        co_return InvokeStatus<void>{};
      });
  auto handler = make_handler(kContractAddress);

  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());

  // Advance the block - this closes and commits the current block,
  // making the transaction's block no longer current
  advance_block();

  // Try to commit the transaction - this should fail because the block
  // the transaction was created for is no longer current
  auto commit_res = handler.try_commit_transaction()();
  ASSERT_EQ(commit_res, ExecResult::ExecResultSystemError);
}

// Companion to CancelBlockBeforeCommit, but the root frame faults
// (Deterministic) so the transaction takes the body-discarded commit path
// (commit_body_discarded) instead of the success commit. Advancing the block
// here surfaces the staleness at the subtransaction *push* step
// (try_push_current_subtransaction), which already aborts the open HogDb
// InvokeTX. The force_commit_or_abort guard escalates the destructor's
// committed-or-aborted invariant to a hard panic, so any InvokeTX leak on this
// path fails the test loudly.
//
// Note: this does NOT cover the commit_transaction() failure branch in
// commit_body_discarded -- that branch only fires when the block is cancelled
// in the narrow window *between* a successful push and the commit (a concurrent
// consensus race), which is not reproducible in this single-threaded harness.
// That branch's fix mirrors the verified push-failure and success-commit paths.
TEST_F(BlockCancelTest, CancelBlockBeforeCommitDiscardedBody)
{
  x23::Defer<> force_commit_guard = SystemCallHandler::force_commit_or_abort();

  // A native contract whose root entrypoint faults deterministically.
  deploy(
      [](NativeSyscallContext & /*unused*/) -> x23::Async<InvokeStatus<void>> {
        co_return InvokeError{InvokeErrorCode::Deterministic};
      });
  auto handler = make_handler(kContractAddress);

  // Root frame faults: the body is discarded, but the transaction must still
  // commit its side-records (replay nonce) via commit_body_discarded.
  auto res = handler.root_invoke()();
  ASSERT_FALSE(res.is_root_success());

  // Advance the block so the discarded-body commit hits a stale block.
  advance_block();

  // The stale-block commit failure must surface as a system error and leave
  // the handler cleanly aborted (enforced by the destructor invariant under
  // the force_commit_or_abort guard).
  auto commit_res = handler.try_commit_transaction()();
  ASSERT_EQ(commit_res, ExecResult::ExecResultSystemError);
}

// Gracefully handle an error found at try_commit_transaction time.
// Caller try_invokes a writer contract (no self-reentrance).
TEST_F(BlockCancelTest, CancelDuringTryCommit)
{
  static constexpr ContractAddress kWriter = make_contract_address(0);
  static constexpr ContractAddress kCaller = make_contract_address(1);

  deploy(
      [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto key = make_storage_key("test");
        auto res = co_await ctx.syscall<SyscallNo::kBytestringSet>(
            key, std::as_bytes(std::span{"hello"}));
        if (!res.has_value() ||
            res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        co_return InvokeStatus<void>{};
      },
      [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        CopyableInvokeInputs inputs{
            .entrypoint_id = 0,
            .gas_limit = UINT64_MAX,
            .flags = std::to_underlying(InvokeFlag::TryInvoke),
        };
        CopyableInvokeOutputs outputs{};
        auto r0 = co_await ctx.syscall<SyscallNo::kInvoke>(
            kWriter, std::span<const std::byte>{}, std::span<uint32_t>{},
            inputs, outputs);

        if (r0.has_value() || r0.error().code() != HostFnErrorCode::Abandon) {
          ADD_FAILURE() << "Expected try_invoke to abandon the block";
          co_return InvokeError{InvokeErrorCode::Unrecoverable};
        }

        co_return InvokeError{InvokeErrorCode::Abandon};
      });
  auto handler = make_handler(kCaller);

  // keep a reference to the storage snapshot cache to avoid invalidating it
  // when the block is advanced
  std::shared_ptr<StorageSnapshotCache> storage_snapshot_cache =
      get_storage_snapshot_cache();
  // Advance the block - this closes and commits the current block,
  // making the transaction's block no longer current
  advance_block();
  auto res = handler.root_invoke()();

  ASSERT_FALSE(res.result_.has_value());
  ASSERT_EQ(res.result_.error(), InvokeError{InvokeErrorCode::Abandon});
}

// NOLINTEND(bugprone-exception-escape)
} // namespace hogd
