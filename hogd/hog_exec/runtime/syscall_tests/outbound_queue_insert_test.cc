// OutboundQueueInsert: each call counts one insert into the current contract's
// outbound queue. The count reaches HogDb as a kDeltaTypeOutboundQueueInsert
// delta carrying the transaction's running total, which HogDb holds against
// the contract's per-block limit. hog_exec refuses an insert once the contract
// has made that many in the transaction, and a frame that aborts takes its
// inserts with it.
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>

#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/genesis/genesis_configuration.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "invoke_args.hh"
#include "invoke_flag.hh"
#include "network_config.hh"
#include "outbound_queue.hh"
#include "rpc_types.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/vec.h"

namespace hogd {
// NOLINTBEGIN(bugprone-exception-escape)

namespace {

constexpr uint32_t kBlockLimit = 2;

constexpr ContractAddress kSender =
    NativeContractTestFramework::make_contract_address(0);
constexpr ContractAddress kDriver =
    NativeContractTestFramework::make_contract_address(1);

// Sender entrypoints.
constexpr uint32_t kInsertOnce = 0;
constexpr uint32_t kInsertTwice = 1;
constexpr uint32_t kInsertThreeTimes = 2;
constexpr uint32_t kInsertTwiceThenFail = 3;
// Driver entrypoint: try_invokes kInsertTwiceThenFail, then kInsertTwice.
constexpr uint32_t kDriveAbortThenInsert = 0;
// Driver entrypoint: try_invokes kInsertOnce twice.
constexpr uint32_t kDriveTwoInserts = 1;

NetworkConfig
config_with_limit(uint32_t limit)
{
  NetworkConfig config = stock_network_config();
  NetworkConfigParams::set_param(
      config, ConfigParamID::kConfigParamMaxOutboundQueueBlockEntries, limit);
  return config;
}

// The outbound message [sender] sends with the id whose bytes are all [tag],
// as insert() makes them.
OutboundMessage
message(ContractAddress const &sender, uint8_t tag)
{
  OutboundMessage out{.sender = sender, .message_id = {}};
  out.message_id.fill(tag);
  return out;
}

// Calls OutboundQueueInsert [n] times and returns the last call's code,
// stopping at the first that is not kSyscallErrorCodeNone.
x23::Async<HostFnStatus<SyscallErrorCode>>
insert(NativeSyscallContext &ctx, uint32_t n)
{
  OutboundMessageId id{};
  HostFnStatus<SyscallErrorCode> last{SyscallErrorCode::kSyscallErrorCodeNone};
  for (uint32_t i = 0; i < n; ++i) {
    id.fill(static_cast<uint8_t>(i));
    last = co_await ctx.syscall<SyscallNo::kOutboundQueueInsert>(id);
    if (!last.has_value() ||
        last.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return last;
    }
  }
  co_return last;
}

// A sender entrypoint that inserts [n] times, then succeeds or fails.
NativeContract::function_t
inserts_then(uint32_t n, bool fail)
{
  return
      [n, fail](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto r = co_await insert(ctx, n);
        if (fail || !r.has_value() ||
            r.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      };
}

// A sender entrypoint whose third insert must be refused.
x23::Async<InvokeStatus<void>>
third_insert_refused(NativeSyscallContext &ctx)
{
  auto first_two = co_await insert(ctx, kBlockLimit);
  if (!first_two.has_value() ||
      first_two.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
    co_return InvokeError{InvokeErrorCode::Deterministic};
  }
  OutboundMessageId id{};
  auto third = co_await ctx.syscall<SyscallNo::kOutboundQueueInsert>(id);
  if (!third.has_value() ||
      third.value() != SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput) {
    co_return InvokeError{InvokeErrorCode::Deterministic};
  }
  co_return InvokeStatus<void>{};
}

x23::Async<HostFnStatus<SyscallErrorCode>>
try_invoke_sender(NativeSyscallContext &ctx, uint32_t entrypoint)
{
  CopyableInvokeInputs inputs{
      .entrypoint_id = entrypoint,
      .gas_limit = UINT64_MAX,
      .flags = std::to_underlying(InvokeFlag::TryInvoke),
  };
  co_return co_await ctx.syscall<SyscallNo::kInvoke>(
      kSender, std::span<const std::byte>{}, std::span<uint32_t>{}, inputs,
      CopyableInvokeOutputs{});
}

// The driver. A try_invoke reports a child's failure in its outputs, not its
// return code, so this only checks that both calls went through; the test
// tells the outcomes apart by what commits.
x23::Async<InvokeStatus<void>>
drive_abort_then_insert(NativeSyscallContext &ctx)
{
  for (uint32_t entrypoint : {kInsertTwiceThenFail, kInsertTwice}) {
    auto r = co_await try_invoke_sender(ctx, entrypoint);
    if (!r.has_value() ||
        r.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
  }
  co_return InvokeStatus<void>{};
}

// The driver's second entrypoint: two children, each inserting once.
x23::Async<InvokeStatus<void>>
drive_two_inserts(NativeSyscallContext &ctx)
{
  for (int i = 0; i < 2; ++i) {
    auto r = co_await try_invoke_sender(ctx, kInsertOnce);
    if (!r.has_value() ||
        r.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
  }
  co_return InvokeStatus<void>{};
}

} // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage)
class OutboundQueueInsertTest : public ::testing::Test,
                                public NativeContractTestFramework {
protected:
  OutboundQueueInsertTest()
    : NativeContractTestFramework(
          false, BlockExecutionMode::kBlockExecutionModeProposal, true,
          std::nullopt, config_with_limit(kBlockLimit))
  {
    std::unordered_map<Runtime::MethodID, NativeContract::function_t> sender;
    sender.emplace(kInsertOnce, inserts_then(1, false));
    sender.emplace(kInsertTwice, inserts_then(2, false));
    sender.emplace(kInsertThreeTimes, third_insert_refused);
    sender.emplace(kInsertTwiceThenFail, inserts_then(2, true));
    std::unordered_map<Runtime::MethodID, NativeContract::function_t> driver;
    driver.emplace(kDriveAbortThenInsert, drive_abort_then_insert);
    driver.emplace(kDriveTwoInserts, drive_two_inserts);

    std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contracts;
    contracts.emplace(0, std::make_unique<NativeContract>(std::move(sender)));
    contracts.emplace(1, std::make_unique<NativeContract>(std::move(driver)));
    context_ = std::make_unique<NativeContext>(std::move(contracts));

    ContractAddress const addrs[] = {kSender, kDriver};
    for (int32_t i = 0; i < 2; ++i) {
      auto contract = make_native_contract(i);
      write_contract(contract);
      write_deployment(addrs[i], contract);
      setup_grant_storage_token(addrs[i], 1'000'000'000);
    }
  }

  Transaction make_tx(ContractAddress const &address, uint32_t entrypoint)
  {
    return Transaction{.invocation =
                           Invocation{.invoked_address = address,
                                      .entrypoint =
                                          entrypoint_from_method_id(entrypoint),
                                      .gas_limit = kDefaultMaxTxGas,
                                      .calldata = {}},
                       .uniquifier = make_new_uniquifier()};
  }

  // Runs one transaction that enters [address] at [entrypoint] and returns
  // its result.
  ExecResult run(ContractAddress const &address, uint32_t entrypoint)
  {
    auto handler =
        make_new_system_call_handler(make_tx(address, entrypoint), *context_);
    if (!handler.root_invoke()().is_root_success()) {
      return ExecResult::ExecResultTxRootFrameReverted;
    }
    return handler.try_commit_transaction()();
  }

  std::unique_ptr<NativeContext> context_;
};

// The inserts reach HogDb: once a block holds the sender's limit, HogDb
// refuses another transaction's insert, so the proposer leaves it out.
TEST_F(OutboundQueueInsertTest, InsertsCountTowardTheBlockLimit)
{
  ASSERT_EQ(run(kSender, kInsertTwice), ExecResult::ExecResultOK);
  EXPECT_EQ(run(kSender, kInsertOnce),
            ExecResult::ExecResultTxNonDeterministicError);

  // A new block starts from an empty outbox.
  advance_block();
  EXPECT_EQ(run(kSender, kInsertOnce), ExecResult::ExecResultOK);
}

// One transaction alone cannot go past the limit: the insert that would is
// refused.
TEST_F(OutboundQueueInsertTest, InsertPastTheLimitIsRefused)
{
  EXPECT_EQ(run(kSender, kInsertThreeTimes), ExecResult::ExecResultOK);
}

// A failed try_invoke discards its inserts: they count neither toward the
// transaction's limit nor toward the block's. The driver's first child inserts
// twice and fails; its second inserts twice and succeeds. Had the first
// child's inserts counted, the second's would have been refused, it would have
// failed, and nothing would have committed.
TEST_F(OutboundQueueInsertTest, AbortedFrameDiscardsItsInserts)
{
  auto handler =
      make_new_system_call_handler(make_tx(kDriver, kDriveAbortThenInsert),
                                   *context_);
  ASSERT_TRUE(handler.root_invoke()().is_root_success());
  // Only the second child's messages go to the event server.
  EXPECT_EQ(handler.get_most_recent_frame_outbound_messages(),
            (x23::Vec<OutboundMessage>{message(kSender, 0),
                                       message(kSender, 1)}));
  ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
  // The block holds the second child's two inserts, which is the limit.
  EXPECT_EQ(run(kSender, kInsertOnce),
            ExecResult::ExecResultTxNonDeterministicError);
}

// Two successful children insert once each. The second inherits the first's
// count and pushes a running total of 2, which replaces the first push's 1: the
// block then holds the limit. Had a child reset the count, the block would hold
// 1; had it double-counted, the second insert would have been refused and the
// block would hold 1 again. A validator, which pushes only the root with the
// final count, accepts the transaction and reaches the proposer's state.
TEST_F(OutboundQueueInsertTest, SuccessiveChildrenCarryTheRunningTotal)
{
  const Transaction tx = make_tx(kDriver, kDriveTwoInserts);
  NondeterministicProposalData proposal_data;
  {
    auto handler = make_new_system_call_handler(tx, *context_);
    ASSERT_TRUE(handler.root_invoke()().is_root_success());
    // Both children's messages, in order, go to the event server.
    EXPECT_EQ(handler.get_most_recent_frame_outbound_messages(),
              (x23::Vec<OutboundMessage>{message(kSender, 0),
                                         message(kSender, 0)}));
    proposal_data = handler.extract_proposal_data();
    ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
  }
  EXPECT_EQ(run(kSender, kInsertOnce),
            ExecResult::ExecResultTxNonDeterministicError);
  auto proposed =
      discard_block(BlockExecutionMode::kBlockExecutionModeValidation);

  auto handler =
      make_new_system_call_handler_validation(tx, *context_, proposal_data);
  ASSERT_TRUE(handler.root_invoke()().is_root_success());
  EXPECT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
  EXPECT_EQ(discard_block(), proposed);
}

// NOLINTEND(bugprone-exception-escape)
} // namespace hogd
