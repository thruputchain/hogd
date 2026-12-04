// A queue entry inserted under a permanent exclusive lock is not readable by a
// later transaction in the same block.
//
// A transaction that inserts into queue K with the ExclusiveLock storage flag
// commits K as kFinalizedPermamentExclusiveLock: HogDb refuses every later lock
// request on K for the rest of the block. Validators replay a later
// transaction's concurrent read of K by pushing an observation-only delta on K,
// and that push needs a lock on K. So if the proposer let a later transaction
// read the entry (a peek, or a consume inside a TryInvoke child whose push then
// conflicts and is rolled back while the observation stays with the
// transaction), the proposer would commit that transaction and every validator
// would reject it with ExecResultTxNonDeterministicError.
//
// The read must therefore see what the block can admit: nothing. The unlocked
// control shows an ordinary insert stays readable and replays cleanly.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/precompiles/native_contract_builder.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "invoke_args.hh"
#include "invoke_flag.hh"
#include "retrocausal_queue.hh"
#include "rpc_types.hh"
#include "storage_item.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"

namespace hogd {

// NOLINTBEGIN(bugprone-exception-escape,bugprone-unchecked-optional-access)

namespace {

constexpr ContractAddress kQueueOwner =
    NativeContractTestFramework::make_contract_address(0);
constexpr ContractAddress kDriver =
    NativeContractTestFramework::make_contract_address(1);

constexpr StorageKeyContractData kQueueKey =
    NativeContractTestFramework::make_storage_key("rcq_px");

constexpr uint8_t kEntry = 0x51;

// kQueueOwner methods.
enum QueueOwnerMethod : Runtime::MethodID {
  // Insert calldata[0] into K; if calldata[1] is nonzero, also set the
  // ExclusiveLock storage flag on K.
  kInsert = 0,
  // Peek K and record what the read returned.
  kPeek = 1,
  // Destructively consume K and record what the read returned.
  kConsume = 2,
};

// kDriver methods.
enum DriverMethod : Runtime::MethodID {
  // TryInvoke kQueueOwner.kConsume and record whether the child succeeded.
  kTryConsume = 0,
};

} // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage)
class RcqPermanentExclusiveReadTest : public ::testing::TestWithParam<bool>,
                                      public NativeContractTestFramework {
public:
  RcqPermanentExclusiveReadTest()
    : NativeContractTestFramework(
          false, BlockExecutionMode::kBlockExecutionModeProposal)
  {}

  void SetUp() override
  {
    auto owner_xdr = make_native_contract(0);
    write_contract(owner_xdr);
    write_deployment(kQueueOwner, owner_xdr);
    auto driver_xdr = make_native_contract(1);
    write_contract(driver_xdr);
    write_deployment(kDriver, driver_xdr);
    setup_grant_storage_token(kQueueOwner, 1'000'000'000);
    // Pays for the replay-nonce record of the transactions it roots.
    setup_grant_storage_token(kDriver, 1'000'000'000);
  }

  // What the most recent kPeek / kConsume read returned: the entry's single
  // byte, or the syscall error code when there was no entry.
  struct Read {
    std::optional<uint8_t> entry;
    std::optional<SyscallErrorCode> error;
  };
  std::optional<Read> peeked_;
  std::optional<Read> consumed_;
  // Whether the most recent kTryConsume child frame succeeded.
  std::optional<bool> try_consume_ok_;

  void clear_observations()
  {
    peeked_.reset();
    consumed_.reset();
    try_consume_ok_.reset();
  }

  static x23::Async<InvokeStatus<Read>> read_queue(NativeSyscallContext &ctx,
                                                   bool peek)
  {
    uint8_t byte = 0;
    RuntimeMemoryLength len = 0;
    auto res = co_await ctx.syscall<SyscallNo::kRetrocausalQueueConsume>(
        kQueueKey, peek, std::as_writable_bytes(std::span(&byte, 1)), len);
    if (!res.has_value()) {
      co_return NativeContractBuilder::host_fn_error_conversion(res.error());
    }
    if (res.value() == SyscallErrorCode::kSyscallErrorCodeNone) {
      if (len != 1) {
        co_return InvokeError{InvokeErrorCode::Deterministic};
      }
      co_return Read{.entry = byte};
    }
    co_return Read{.error = res.value()};
  }

  std::unique_ptr<NativeContext> make_context()
  {
    std::unordered_map<Runtime::MethodID, NativeContract::function_t> owner;
    owner.emplace(
        kInsert,
        [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          auto const &cd = ctx.handler().get_calldata();
          if (cd.size() != 2) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }
          uint8_t entry = cd[0];
          auto ins = co_await ctx.syscall<SyscallNo::kRetrocausalQueueInsert>(
              kQueueKey, std::as_bytes(std::span(&entry, 1)));
          if (!ins.has_value()) {
            co_return NativeContractBuilder::host_fn_error_conversion(
                ins.error());
          }
          if (ins.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }
          if (cd[1] != 0) {
            auto flags = co_await ctx.syscall<SyscallNo::kSetStorageFlags>(
                kQueueKey,
                std::to_underlying(StorageDeltaFlags::ExclusiveLock));
            if (!flags.has_value()) {
              co_return NativeContractBuilder::host_fn_error_conversion(
                  flags.error());
            }
            if (flags.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
              co_return InvokeError{InvokeErrorCode::Deterministic};
            }
          }
          co_return InvokeStatus<void>{};
        });
    owner.emplace(kPeek,
                  [this](NativeSyscallContext &ctx)
                      -> x23::Async<InvokeStatus<void>> {
                    auto read = co_await read_queue(ctx, /*peek=*/true);
                    if (!read.has_value()) {
                      co_return read.error();
                    }
                    peeked_ = read.value();
                    co_return InvokeStatus<void>{};
                  });
    owner.emplace(kConsume,
                  [this](NativeSyscallContext &ctx)
                      -> x23::Async<InvokeStatus<void>> {
                    auto read = co_await read_queue(ctx, /*peek=*/false);
                    if (!read.has_value()) {
                      co_return read.error();
                    }
                    consumed_ = read.value();
                    co_return InvokeStatus<void>{};
                  });

    std::unordered_map<Runtime::MethodID, NativeContract::function_t> driver;
    driver.emplace(
        kTryConsume,
        [this](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = kConsume,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::TryInvoke),
          };
          CopyableInvokeOutputs outputs{};
          auto res = co_await ctx.syscall<SyscallNo::kInvoke>(
              kQueueOwner, std::span<const std::byte>{}, std::span<uint32_t>{},
              inputs, outputs);
          if (!res.has_value()) {
            co_return NativeContractBuilder::host_fn_error_conversion(
                res.error());
          }
          if (res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }
          // The driver commits whether or not the child did: the child's
          // outcome, which TryInvoke reports in frame_status, is what the
          // test inspects.
          try_consume_ok_ =
              outputs.frame_status == InvocationFrameStatusCode::Return;
          co_return InvokeStatus<void>{};
        });

    std::unordered_map<int32_t, std::unique_ptr<NativeContract>> cmap;
    cmap.emplace(0, std::make_unique<NativeContract>(std::move(owner)));
    cmap.emplace(1, std::make_unique<NativeContract>(std::move(driver)));
    return std::make_unique<NativeContext>(std::move(cmap));
  }

  Transaction make_tx(ContractAddress const &addr, Runtime::MethodID method,
                      std::vector<uint8_t> const &calldata = {})
  {
    return Transaction{
        .invocation =
            Invocation{.invoked_address = addr,
                       .entrypoint = entrypoint_from_method_id(method),
                       .gas_limit = kDefaultMaxTxGas,
                       .calldata = Calldata(calldata.begin(), calldata.end())},
        .uniquifier = make_new_uniquifier()};
  }

  struct ProposalRun {
    ExecResult commit = ExecResult::ExecResultUnrecoverable;
    NondeterministicProposalData proposal_data;
  };

  ProposalRun propose(Transaction const &tx, NativeContext &ctx)
  {
    ProposalRun run;
    auto handler = make_new_system_call_handler(tx, ctx);
    EXPECT_TRUE(handler.root_invoke()().is_root_success());
    run.proposal_data = handler.extract_proposal_data();
    run.commit = handler.try_commit_transaction()();
    return run;
  }

  ExecResult validate(Transaction const &tx, NativeContext &ctx,
                      NondeterministicProposalData const &proposal_data)
  {
    auto handler =
        make_new_system_call_handler_validation(tx, ctx, proposal_data);
    EXPECT_TRUE(handler.root_invoke()().is_root_success());
    return handler.try_commit_transaction()();
  }
};

// TX_A inserts {0x51} into K and commits; when the test is parameterized as
// locked, TX_A also sets the ExclusiveLock storage flag on K. TX_B then peeks
// K, and TX_C TryInvokes a consume of K. The proposer must include TX_B and
// TX_C only on reads every validator can replay, so the validation replay of
// the same block commits every transaction and reaches the same state.
TEST_P(RcqPermanentExclusiveReadTest, LaterReadsAgreeWithValidation)
{
  const bool locked = GetParam();
  auto ctx = make_context();
  auto tx_insert =
      make_tx(kQueueOwner, kInsert, {kEntry, static_cast<uint8_t>(locked)});
  auto tx_peek = make_tx(kQueueOwner, kPeek);
  auto tx_try_consume = make_tx(kDriver, kTryConsume);

  auto insert_run = propose(tx_insert, *ctx);
  ASSERT_EQ(insert_run.commit, ExecResult::ExecResultOK);

  auto peek_run = propose(tx_peek, *ctx);
  ASSERT_EQ(peek_run.commit, ExecResult::ExecResultOK);
  ASSERT_TRUE(peeked_.has_value());

  auto try_consume_run = propose(tx_try_consume, *ctx);
  ASSERT_EQ(try_consume_run.commit, ExecResult::ExecResultOK);
  ASSERT_TRUE(try_consume_ok_.has_value());
  ASSERT_TRUE(consumed_.has_value());

  if (locked) {
    // No later transaction in the block can lock K, so none may read the
    // entry: no observation is recorded for a validator to replay.
    EXPECT_FALSE(peeked_->entry.has_value());
    EXPECT_EQ(peeked_->error,
              SyscallErrorCode::kSyscallErrorCodeNoRetrocausalQueueEntry);
    EXPECT_TRUE(peek_run.proposal_data.observed_queue_entry_sequence.empty());

    EXPECT_FALSE(consumed_->entry.has_value());
    EXPECT_EQ(consumed_->error,
              SyscallErrorCode::kSyscallErrorCodeNoRetrocausalQueueEntry);
    EXPECT_TRUE(
        try_consume_run.proposal_data.observed_queue_entry_sequence.empty());
    EXPECT_TRUE(*try_consume_ok_)
        << "a consume that read nothing pushes nothing on K, so it cannot "
           "conflict with the permanent lock";
  }
  else {
    // Control: an ordinary insert is a concurrent entry like any other.
    EXPECT_EQ(peeked_->entry, kEntry);
    ASSERT_EQ(peek_run.proposal_data.observed_queue_entry_sequence.size(), 1U);
    EXPECT_EQ(peek_run.proposal_data.observed_queue_entry_sequence[0],
              QueueEntry{kEntry});

    EXPECT_EQ(consumed_->entry, kEntry);
    EXPECT_TRUE(*try_consume_ok_);
  }

  auto proposal_hash =
      discard_block(BlockExecutionMode::kBlockExecutionModeValidation);

  clear_observations();
  EXPECT_EQ(validate(tx_insert, *ctx, insert_run.proposal_data),
            ExecResult::ExecResultOK);
  EXPECT_EQ(validate(tx_peek, *ctx, peek_run.proposal_data),
            ExecResult::ExecResultOK)
      << "the validator must accept the peek the proposer included";
  EXPECT_EQ(validate(tx_try_consume, *ctx, try_consume_run.proposal_data),
            ExecResult::ExecResultOK)
      << "the validator must accept the TryInvoke consume the proposer "
         "included";

  auto validation_hash =
      discard_block(BlockExecutionMode::kBlockExecutionModeValidation);
  EXPECT_TRUE(proposal_hash == validation_hash)
      << "proposal and validation must commit identical state";
}

INSTANTIATE_TEST_SUITE_P(RcqPermanentExclusiveRead,
                         RcqPermanentExclusiveReadTest, ::testing::Bool(),
                         [](testing::TestParamInfo<bool> const &info) {
                           return info.param ? "Locked" : "Unlocked";
                         });

// NOLINTEND(bugprone-exception-escape,bugprone-unchecked-optional-access)

} // namespace hogd
