#include <gtest/gtest.h>

#include <memory>
#include <utility>

#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/syscall_inner.h"
#include "hogd/hog_exec/runtime/syscall_tests/native_method_test.h"
#include "rpc_types.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "types.hh"
#include "x23/async.h"

namespace hogd {

class SyscallBlockDataTest : public NativeMethodTest {
protected:
  // Runs a transaction whose GetBlockHeight must return [expected].
  void expect_block_height(BlockHeight expected)
  {
    run([expected](
            NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
      BlockHeight block_height = 0;
      auto status =
          co_await ctx.syscall<SyscallNo::kGetBlockHeight>(block_height);
      if (!status.has_value() ||
          status.value() != SyscallErrorCode::kSyscallErrorCodeNone ||
          block_height != expected) {
        co_return InvokeError{InvokeErrorCode::Deterministic};
      }
      co_return InvokeStatus<void>{};
    });
  }
};

// NOLINTBEGIN(bugprone-unchecked-optional-access)

TEST_F(SyscallBlockDataTest, GetBlockHeightSuccess)
{
  // The tx executes in the block being built on top of genesis (committed tip
  // 0), i.e. at executing height 1.
  expect_block_height(1);
}

TEST_F(SyscallBlockDataTest, GetBlockHeightAfterMultipleAdvances)
{
  advance_block();
  advance_block();
  advance_block();

  // After 3 advances from genesis, committed tip is height 3; the tx we run now
  // executes in the block being built on top of it, i.e. at executing height 4.
  expect_block_height(4);
}

// Regression for #2847: GetBlockHeight must report the *executing* block height
// (parent tip + 1), not the last-committed parent tip. A transaction runs in
// the block being built on top of committed height N, i.e. at height N+1, and
// height-gated contract logic (auth-token expiry, timelocks) must observe that.
TEST_F(SyscallBlockDataTest, GetBlockHeightReturnsExecutingHeight)
{
  // Commit heights 1 and 2; the transaction we run now executes in the block
  // being built on top of committed tip 2, i.e. at executing height 3.
  advance_block();
  advance_block();

  BlockHeight expected_height = get_block_number();
  ASSERT_EQ(expected_height, BlockHeight{3});

  expect_block_height(expected_height);
}

// The timepoint comes from the context the block was opened with, not the tip.
TEST_F(SyscallBlockDataTest, GetBlockTimepointReturnsOpenedContext)
{
  constexpr TimePoint kExpectedTimepoint = 1'724'000'000;
  get_storage_snapshot_cache()->set_block_execution_context(
      BlockExecutionContext{.block_height = 1,
                            .block_timepoint = kExpectedTimepoint});

  run([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    TimePoint block_timepoint = 0;
    auto status =
        co_await ctx.syscall<SyscallNo::kGetBlockTimepoint>(block_timepoint);

    if (!status.has_value() ||
        status.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    if (block_timepoint != kExpectedTimepoint) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return InvokeStatus<void>{};
  });
}

// A supplied height disagreeing with the tip means this node is executing a
// different block than it is building. The check lives in load_db_tip(), the
// block's one fallible tip read, so a cache opened with a disputed height
// refuses to load and no contract can ever observe it.
TEST_F(SyscallBlockDataTest, MismatchedContextHeightRefusesTipLoad)
{
  // The tip implies executing height 1 (see GetBlockHeightSuccess above).
  get_storage_snapshot_cache()->set_block_execution_context(
      BlockExecutionContext{.block_height = 99, .block_timepoint = 1});

  // Abandon, not Unrecoverable: the server keys serving on the stated height
  // and cannot tell a disagreeing caller from one whose block the chain
  // moved past, so both refuse the same way (executor_to_db_rpc.x).
  auto res = get_storage_snapshot_cache()->load_db_tip()();
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().code(), SystemErrorCode::Abandon);
  EXPECT_FALSE(get_storage_snapshot_cache()->has_db_tip());
}

// Both syscalls take no inputs, so their whole contribution to a trace is the
// value returned. Pin that it is recorded, and is what the contract saw.
TEST_F(SyscallBlockDataTest, GetBlockHeightIsTraced)
{
  // Built on top of the committed genesis tip (height 0).
  constexpr BlockHeight kExpectedHeight = 1;

  Methods methods;
  methods.emplace(
      0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        BlockHeight block_height = 0;
        auto status =
            co_await ctx.syscall<SyscallNo::kGetBlockHeight>(block_height);
        if (!status.has_value() ||
            status.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });
  deploy(std::move(methods));

  auto handler = make_handler(0);
  handler.enable_tracing();

  ASSERT_TRUE(handler.root_invoke()().is_root_success());
  ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);

  auto const *trace = handler.get_trace();
  ASSERT_NE(trace, nullptr);
  ASSERT_EQ(trace->system_calls.size(), 1U);

  auto const &call = trace->system_calls[0];
  ASSERT_EQ(call.body.syscall_number(), SyscallNo::kGetBlockHeight);
  ASSERT_EQ(call.status.syscall_return_code(),
            SyscallErrorCode::kSyscallErrorCodeNone);

  auto const &traced = call.body.get_block_height();
  ASSERT_NE(traced.outputs, nullptr);
  EXPECT_EQ(traced.outputs->result, kExpectedHeight);
}

TEST_F(SyscallBlockDataTest, GetBlockTimepointIsTraced)
{
  // Distinct value, so a trace echoing the parent's timepoint or a default
  // cannot pass.
  constexpr TimePoint kExpectedTimepoint = 1'724'000'000;
  get_storage_snapshot_cache()->set_block_execution_context(
      BlockExecutionContext{.block_height = 1,
                            .block_timepoint = kExpectedTimepoint});

  Methods methods;
  methods.emplace(
      0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        TimePoint block_timepoint = 0;
        auto status = co_await ctx.syscall<SyscallNo::kGetBlockTimepoint>(
            block_timepoint);
        if (!status.has_value() ||
            status.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });
  deploy(std::move(methods));

  auto handler = make_handler(0);
  handler.enable_tracing();

  ASSERT_TRUE(handler.root_invoke()().is_root_success());
  ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);

  auto const *trace = handler.get_trace();
  ASSERT_NE(trace, nullptr);
  ASSERT_EQ(trace->system_calls.size(), 1U);

  auto const &call = trace->system_calls[0];
  ASSERT_EQ(call.body.syscall_number(), SyscallNo::kGetBlockTimepoint);
  ASSERT_EQ(call.status.syscall_return_code(),
            SyscallErrorCode::kSyscallErrorCodeNone);

  auto const &traced = call.body.get_block_timepoint();
  ASSERT_NE(traced.outputs, nullptr);
  EXPECT_EQ(traced.outputs->block_timepoint, kExpectedTimepoint);
}

// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace hogd
