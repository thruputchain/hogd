// A transaction may recreate a queue whose consume an earlier push recorded.
//
// The proposer pushes a subtransaction for every TryInvoke child that
// succeeds, then once more for the root frame. Here a TryInvoke child inserts
// an entry into queue K and consumes it again, so its push on K carries a
// consume. The root frame then deletes K and inserts into it again, which
// builds a fresh queue (RetrocausalQueueItem::make_fully_consumed_item). When
// K held nothing at block start, that queue has consumed nothing and the root
// push carries an insert and no consume.
//
// HogDb used to refuse that push as kInvalidExecutorBehavior, which the
// executor reports as ExecResultUnrecoverable and the mempool turns into a
// CHECK failure. A validator pushes once, at the root, so it never saw the
// earlier consume and committed the transaction.
//
// The proposer must commit what the validator commits, reach the same state,
// and leave K's consumer slot to the next transaction of the block. The
// control starts with a live entry in K: the child consumes that entry, and
// the recreated queue keeps a consume of every past block.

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
    NativeContractTestFramework::make_storage_key("rcq_recreate");

// In K before the block, for the control.
constexpr uint8_t kPastEntry = 0x61;
// Inserted by the TryInvoke child, which then consumes from K.
constexpr uint8_t kChildEntry = 0x62;
// Inserted into the recreated K by the root frame.
constexpr uint8_t kRootEntry = 0x63;

// kQueueOwner methods. Each takes the entry it inserts as calldata[0].
enum QueueOwnerMethod : Runtime::MethodID {
  kInsert = 0,
  // Insert, then destructively consume K and record the entry read.
  kInsertAndConsume = 1,
  // Delete K, then insert into it again.
  kDeleteAndInsert = 2,
  // Destructively consume K and record the entry read; takes no calldata.
  kConsume = 3,
};

// kDriver methods.
enum DriverMethod : Runtime::MethodID {
  // TryInvoke kQueueOwner.kInsertAndConsume, then invoke
  // kQueueOwner.kDeleteAndInsert. Fails unless both frames return.
  kRecreate = 0,
};

} // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage)
class RcqRecreateAfterConsumeTest : public ::testing::TestWithParam<bool>,
                                    public NativeContractTestFramework {
public:
  RcqRecreateAfterConsumeTest()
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

  // Entries the owner's consumes read, in order.
  std::vector<uint8_t> consumed_;

  static InvokeStatus<void> check(HostFnStatus<SyscallErrorCode> const &r)
  {
    if (!r.has_value()) {
      return NativeContractBuilder::host_fn_error_conversion(r.error());
    }
    if (r.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
      return InvokeError{InvokeErrorCode::Deterministic};
    }
    return InvokeStatus<void>{};
  }

  static x23::Async<InvokeStatus<void>> insert(NativeSyscallContext &ctx)
  {
    auto const &cd = ctx.handler().get_calldata();
    if (cd.size() != 1) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    uint8_t entry = cd[0];
    co_return check(co_await ctx.syscall<SyscallNo::kRetrocausalQueueInsert>(
        kQueueKey, std::as_bytes(std::span(&entry, 1))));
  }

  x23::Async<InvokeStatus<void>> consume(NativeSyscallContext &ctx)
  {
    uint8_t byte = 0;
    RuntimeMemoryLength len = 0;
    auto r = check(co_await ctx.syscall<SyscallNo::kRetrocausalQueueConsume>(
        kQueueKey, /*peek=*/false, std::as_writable_bytes(std::span(&byte, 1)),
        len));
    if (!r.has_value()) {
      co_return r;
    }
    if (len != 1) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    consumed_.push_back(byte);
    co_return InvokeStatus<void>{};
  }

  // Invokes kQueueOwner.method with entry as calldata; fails unless the
  // child frame returns.
  static x23::Async<InvokeStatus<void>> invoke_owner(NativeSyscallContext &ctx,
                                                     Runtime::MethodID method,
                                                     uint8_t entry,
                                                     InvokeFlag flag)
  {
    CopyableInvokeInputs inputs{
        .entrypoint_id = method,
        .gas_limit = UINT64_MAX,
        .flags = static_cast<InvokeFlagSet>(std::to_underlying(flag)),
    };
    CopyableInvokeOutputs outputs{};
    auto r = check(co_await ctx.syscall<SyscallNo::kInvoke>(
        kQueueOwner, std::as_bytes(std::span(&entry, 1)), std::span<uint32_t>{},
        inputs, outputs));
    if (!r.has_value()) {
      co_return r;
    }
    if (outputs.frame_status != InvocationFrameStatusCode::Return) {
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return InvokeStatus<void>{};
  }

  std::unique_ptr<NativeContext> make_context()
  {
    std::unordered_map<Runtime::MethodID, NativeContract::function_t> owner;
    owner.emplace(kInsert,
                  [](NativeSyscallContext &ctx)
                      -> x23::Async<InvokeStatus<void>> {
                    co_return co_await insert(ctx);
                  });
    owner.emplace(kInsertAndConsume,
                  [this](NativeSyscallContext &ctx)
                      -> x23::Async<InvokeStatus<void>> {
                    auto r = co_await insert(ctx);
                    if (!r.has_value()) {
                      co_return r;
                    }
                    co_return co_await consume(ctx);
                  });
    owner.emplace(
        kDeleteAndInsert,
        [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          auto r =
              check(co_await ctx.syscall<SyscallNo::kDeleteObject>(kQueueKey));
          if (!r.has_value()) {
            co_return r;
          }
          co_return co_await insert(ctx);
        });
    owner.emplace(kConsume,
                  [this](NativeSyscallContext &ctx)
                      -> x23::Async<InvokeStatus<void>> {
                    co_return co_await consume(ctx);
                  });

    std::unordered_map<Runtime::MethodID, NativeContract::function_t> driver;
    driver.emplace(
        kRecreate,
        [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          auto r = co_await invoke_owner(ctx, kInsertAndConsume, kChildEntry,
                                         InvokeFlag::TryInvoke);
          if (!r.has_value()) {
            co_return r;
          }
          co_return co_await invoke_owner(ctx, kDeleteAndInsert, kRootEntry,
                                          InvokeFlag::None);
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

// TX_A runs kRecreate, and the validation replay of the block must commit it
// and reach the proposer's state. With a fresh K, TX_A's root push drops the
// consume of its child's push; TX_B then consumes K in the same block, which
// needs the consumer slot that child claimed. With a past entry, TX_A's
// recreated queue consumes that entry's block, so TX_A keeps the slot and no
// other transaction of the block may consume.
TEST_P(RcqRecreateAfterConsumeTest, ProposerCommitsWhatValidatorCommits)
{
  const bool past_entry = GetParam();
  auto ctx = make_context();

  if (past_entry) {
    auto seed = make_tx(kQueueOwner, kInsert, {kPastEntry});
    ASSERT_EQ(propose(seed, *ctx).commit, ExecResult::ExecResultOK);
    advance_block();
  }

  auto tx_recreate = make_tx(kDriver, kRecreate);
  auto tx_consume = make_tx(kQueueOwner, kConsume);
  // Consumes take past-block entries first, then the transaction's own.
  const uint8_t child_read = past_entry ? kPastEntry : kChildEntry;

  consumed_.clear();
  auto recreate_run = propose(tx_recreate, *ctx);
  ASSERT_EQ(recreate_run.commit, ExecResult::ExecResultOK)
      << "the proposer must commit a transaction the validator commits";
  ASSERT_EQ(consumed_, std::vector<uint8_t>{child_read});

  std::optional<ProposalRun> consume_run;
  if (!past_entry) {
    consume_run = propose(tx_consume, *ctx);
    ASSERT_EQ(consume_run->commit, ExecResult::ExecResultOK)
        << "TX_A committed without consuming, so K's consumer slot is free";
    EXPECT_EQ(consumed_, (std::vector<uint8_t>{child_read, kRootEntry}));
  }

  auto proposal_hash =
      discard_block(BlockExecutionMode::kBlockExecutionModeValidation);

  consumed_.clear();
  EXPECT_EQ(validate(tx_recreate, *ctx, recreate_run.proposal_data),
            ExecResult::ExecResultOK);
  if (consume_run.has_value()) {
    EXPECT_EQ(validate(tx_consume, *ctx, consume_run->proposal_data),
              ExecResult::ExecResultOK);
    EXPECT_EQ(consumed_, (std::vector<uint8_t>{child_read, kRootEntry}));
  }
  else {
    EXPECT_EQ(consumed_, std::vector<uint8_t>{child_read});
  }

  auto validation_hash =
      discard_block(BlockExecutionMode::kBlockExecutionModeValidation);
  EXPECT_TRUE(proposal_hash == validation_hash)
      << "proposal and validation must commit identical state";
}

INSTANTIATE_TEST_SUITE_P(RcqRecreateAfterConsume, RcqRecreateAfterConsumeTest,
                         ::testing::Bool(),
                         [](testing::TestParamInfo<bool> const &info) {
                           return info.param ? "PastEntry" : "FreshQueue";
                         });

// NOLINTEND(bugprone-exception-escape,bugprone-unchecked-optional-access)

} // namespace hogd
