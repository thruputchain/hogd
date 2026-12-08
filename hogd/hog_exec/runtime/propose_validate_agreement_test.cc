#include <gtest/gtest.h>

#include <cstddef>
#include <initializer_list>
#include <limits>
#include <memory>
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
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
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

// What an honest proposer commits, a validator has to accept.
//
// A proposer and a validator hand hogdb the same transaction in different
// shapes. The proposer pushes a subtransaction for every TryInvoke child that
// succeeds and once more for the root frame, with every modified item again.
// The validator pushes once, at the root, and adds the queue entries the
// proposer's execution observed. hogdb keeps state between the pushes of one
// transaction, so the two shapes do not have to meet the same locks or
// reserve the same amounts.
//
// Each test runs transactions in proposal mode, takes the nondeterministic
// proposal data they produced, and replays the ones the proposer committed in
// validation mode against the same state. The proposer must not report a
// transaction as unrecoverable, the validator must commit everything the
// proposer committed, and both must reach the same state.
//
// block_replay_test.cc in hog_db scripts the same cases against hogdb alone
// and searches for more at random.
// NOLINTNEXTLINE(misc-use-internal-linkage)
class ProposeValidateAgreementTest : public ::testing::Test,
                                     public NativeContractTestFramework {
public:
  ProposeValidateAgreementTest()
    : NativeContractTestFramework(
          false, BlockExecutionMode::kBlockExecutionModeProposal)
  {}

protected:
  // The root frame of every transaction runs here. It stores nothing; it only
  // invokes the owner, and it pays for the replay nonce.
  static constexpr ContractAddress kDriver = make_contract_address(0);
  // Holds the item, so its balance is what the item's price is locked against.
  static constexpr ContractAddress kOwner = make_contract_address(1);

  static constexpr Runtime::MethodID kDelete = 0;
  static constexpr Runtime::MethodID kInsert = 1;
  static constexpr Runtime::MethodID kWriteByte = 2;
  static constexpr Runtime::MethodID kInsertAndConsume = 3;
  static constexpr Runtime::MethodID kDeleteAndInsert = 4;
  static constexpr Runtime::MethodID kExclusiveInsert = 5;
  static constexpr Runtime::MethodID kPeek = 6;
  static constexpr Runtime::MethodID kConsume = 7;
  static constexpr Runtime::MethodID kClearFlags = 8;

  static constexpr uint8_t kPlain = 0;
  static constexpr uint8_t kTry = 1;
  // A TryInvoke whose frame may come back as a fault.
  static constexpr uint8_t kTryMayFail = 2;

  static AddressAndKey item_addrkey()
  {
    return make_contract_data_addrkey(kOwner, "item");
  }

  template<typename... Fns>
  static std::unique_ptr<NativeContract> make_contract(Fns &&...fns)
  {
    std::unordered_map<Runtime::MethodID, NativeContract::function_t> map;
    Runtime::MethodID id = 0;
    (map.emplace(id++, std::forward<Fns>(fns)), ...);
    return std::make_unique<NativeContract>(std::move(map));
  }

  static InvokeStatus<void> finish(HostFnStatus<SyscallErrorCode> const &res)
  {
    if (!res.has_value() ||
        res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
      return InvokeError{InvokeErrorCode::Deterministic};
    }
    return InvokeStatus<void>{};
  }

  static std::unique_ptr<NativeContext> make_context()
  {
    // Calldata is a list of (how to invoke, owner method) pairs. Each method
    // is invoked at the owner and has to return, unless invoked with
    // kTryMayFail.
    auto driver = make_contract(
        [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          // A copy: invoking pushes a frame, which moves this one.
          const Calldata script = ctx.handler().get_calldata();
          for (size_t i = 0; i + 1 < script.size(); i += 2) {
            const InvokeFlag flag =
                script[i] == kPlain ? InvokeFlag::None : InvokeFlag::TryInvoke;
            CopyableInvokeOutputs outs{};
            CopyableInvokeInputs in{
                .entrypoint_id = script[i + 1],
                .gas_limit = std::numeric_limits<GasAmount>::max(),
                .flags = static_cast<InvokeFlagSet>(std::to_underlying(flag)),
            };
            auto r = co_await ctx.syscall<SyscallNo::kInvoke>(
                kOwner, std::span<const std::byte>{}, std::span<uint32_t>{}, in,
                outs);
            if (!r.has_value() ||
                r.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
              co_return InvokeError{InvokeErrorCode::Deterministic};
            }
            if (outs.frame_status != InvocationFrameStatusCode::Return &&
                script[i] != kTryMayFail) {
              co_return InvokeError{InvokeErrorCode::Deterministic};
            }
          }
          co_return InvokeStatus<void>{};
        });
    auto owner = make_contract(
        // kDelete
        [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          co_return finish(co_await ctx.syscall<SyscallNo::kDeleteObject>(
              item_addrkey().key.contract_data_key()));
        },
        // kInsert
        [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          const uint8_t entry = 0xa1;
          co_return finish(
              co_await ctx.syscall<SyscallNo::kRetrocausalQueueInsert>(
                  item_addrkey().key.contract_data_key(),
                  std::as_bytes(std::span(&entry, 1))));
        },
        // kWriteByte
        [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          const uint8_t value = 0x07;
          co_return finish(co_await ctx.syscall<SyscallNo::kBytestringSet>(
              item_addrkey().key.contract_data_key(),
              std::as_bytes(std::span(&value, 1))));
        },
        // kInsertAndConsume: the entry inserted is the one consumed.
        [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          const auto key = item_addrkey().key.contract_data_key();
          const uint8_t entry = 0xb2;
          if (auto r = finish(
                  co_await ctx.syscall<SyscallNo::kRetrocausalQueueInsert>(
                      key, std::as_bytes(std::span(&entry, 1))));
              !r.has_value()) {
            co_return r;
          }
          uint8_t out = 0;
          RuntimeMemoryLength written = 0;
          auto consumed =
              co_await ctx.syscall<SyscallNo::kRetrocausalQueueConsume>(
                  key, false, std::as_writable_bytes(std::span(&out, 1)),
                  written);
          if (!consumed.has_value() ||
              consumed.value() != SyscallErrorCode::kSyscallErrorCodeNone ||
              written != 1 || out != entry) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }
          co_return InvokeStatus<void>{};
        },
        // kDeleteAndInsert
        [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          const auto key = item_addrkey().key.contract_data_key();
          if (auto r =
                  finish(co_await ctx.syscall<SyscallNo::kDeleteObject>(key));
              !r.has_value()) {
            co_return r;
          }
          const uint8_t entry = 0xc3;
          co_return finish(
              co_await ctx.syscall<SyscallNo::kRetrocausalQueueInsert>(
                  key, std::as_bytes(std::span(&entry, 1))));
        },
        // kExclusiveInsert: an insert, and the ExclusiveLock storage flag on
        // the key, which travels with the key's next push.
        [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          const auto key = item_addrkey().key.contract_data_key();
          const uint8_t entry = 0xd4;
          if (auto r = finish(
                  co_await ctx.syscall<SyscallNo::kRetrocausalQueueInsert>(
                      key, std::as_bytes(std::span(&entry, 1))));
              !r.has_value()) {
            co_return r;
          }
          co_return finish(co_await ctx.syscall<SyscallNo::kSetStorageFlags>(
              key, StorageDeltaFlagSet{
                       std::to_underlying(StorageDeltaFlags::ExclusiveLock)}));
        },
        // kPeek: whatever is at the head of the queue, if anything.
        [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          uint8_t out = 0;
          RuntimeMemoryLength written = 0;
          auto peeked =
              co_await ctx.syscall<SyscallNo::kRetrocausalQueueConsume>(
                  item_addrkey().key.contract_data_key(), true,
                  std::as_writable_bytes(std::span(&out, 1)), written);
          if (!peeked.has_value()) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }
          co_return InvokeStatus<void>{};
        },
        // kConsume: the head of the queue, which has to be there.
        [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          uint8_t out = 0;
          RuntimeMemoryLength written = 0;
          auto consumed =
              co_await ctx.syscall<SyscallNo::kRetrocausalQueueConsume>(
                  item_addrkey().key.contract_data_key(), false,
                  std::as_writable_bytes(std::span(&out, 1)), written);
          if (!consumed.has_value() ||
              consumed.value() != SyscallErrorCode::kSyscallErrorCodeNone ||
              written != 1) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }
          co_return InvokeStatus<void>{};
        },
        // kClearFlags
        [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          co_return finish(co_await ctx.syscall<SyscallNo::kClearStorageFlags>(
              item_addrkey().key.contract_data_key()));
        });
    std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
    contract_map.emplace(0, std::move(driver));
    contract_map.emplace(1, std::move(owner));
    return std::make_unique<NativeContext>(std::move(contract_map));
  }

  // The owner holds [owner_balance] and, if [with_item], a 40-byte bytestring
  // at the item's key, priced 12400 under the default cost model. A queue of
  // one entry is priced 12008.
  void seed(int128_t owner_balance, bool with_item = true)
  {
    auto driver = make_native_contract(0);
    write_contract(driver);
    write_deployment(kDriver, driver);
    setup_grant_storage_token(kDriver, 1'000'000'000);

    auto owner = make_native_contract(1);
    write_contract(owner);
    write_deployment(kOwner, owner);
    setup_grant_storage_token(kOwner, owner_balance);

    if (with_item) {
      WireStorageItem item(StorageItemType::kItemTypeBytestring);
      item.bytestring().resize(40, 0x42);
      write_item(item_addrkey(), item);
    }

    context_ = make_context();
  }

  Transaction
  make_script_tx(std::initializer_list<std::pair<uint8_t, uint32_t>> steps)
  {
    Calldata script;
    for (auto const &[flags, method] : steps) {
      script.push_back(flags);
      script.push_back(static_cast<uint8_t>(method));
    }
    return Transaction{.invocation =
                           Invocation{.invoked_address = kDriver,
                                      .entrypoint =
                                          entrypoint_from_method_id(0),
                                      .gas_limit = kDefaultMaxTxGas,
                                      .calldata = std::move(script)},
                       .uniquifier = make_new_uniquifier()};
  }

  // Runs [txs] in order as a proposer and then replays the ones it committed,
  // in the same order and against the same state, as a validator.
  //
  // A proposer whose root push conflicts leaves the transaction out of its
  // block (ExecResultTxNonDeterministicError), and then there is nothing for a
  // validator to disagree with. Any other result than a commit fails the test,
  // because nothing here is malformed. The validator has to commit every
  // transaction the proposer committed and reach the same state.
  //
  // Leaves what the proposer returned for each transaction in proposed_.
  void expect_validators_agree(std::vector<Transaction> const &txs)
  {
    proposed_.clear();
    std::vector<size_t> committed;
    std::vector<NondeterministicProposalData> proposal_data;
    for (size_t i = 0; i < txs.size(); ++i) {
      auto handler = make_new_system_call_handler(txs[i], *context_);
      ASSERT_TRUE(handler.root_invoke()().is_root_success());
      auto data = handler.extract_proposal_data();
      const ExecResult result = handler.try_commit_transaction()();
      proposed_.push_back(result);
      if (result == ExecResult::ExecResultTxNonDeterministicError) {
        continue;
      }
      ASSERT_EQ(result, ExecResult::ExecResultOK)
          << "the proposer could not finish transaction " << i;
      committed.push_back(i);
      proposal_data.push_back(std::move(data));
    }
    auto proposed =
        discard_block(BlockExecutionMode::kBlockExecutionModeValidation);

    for (size_t n = 0; n < committed.size(); ++n) {
      auto handler =
          make_new_system_call_handler_validation(txs[committed[n]], *context_,
                                                  proposal_data[n]);
      ASSERT_TRUE(handler.root_invoke()().is_root_success());
      ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK)
          << "the validator refuses transaction " << committed[n]
          << ", which the proposer committed";
    }
    auto validated = discard_block();
    EXPECT_EQ(proposed, validated)
        << "the validator reached a different state than the proposer";
  }

  std::unique_ptr<RuntimeContext> context_;
  // What the proposer of the last expect_validators_agree returned for each
  // transaction.
  std::vector<ExecResult> proposed_;
};

//
// What a queue change reserves.
//
// The owner holds 5000 and a bytestring priced 12400. A transaction deletes
// the bytestring in a TryInvoke child and then inserts into a queue at the
// same key; the queue is priced 12008, so the transaction refunds its owner
// 392.
//
// The proposer pushes the deletion when the child returns. Its root push then
// finds the transaction's own change of another type at the key, which makes
// the queue change exclusive (ItemChange::narrow), and an exclusive queue
// lock reserves the queue's price net of the item it replaces: nothing. The
// validator pushes the insert alone, takes the shared queue lock, which
// reserves the queue's full price, and cannot cover it.
//
TEST_F(ProposeValidateAgreementTest, QueueInsertAfterTryInvokedDelete)
{
  seed(5000);
  expect_validators_agree(
      {make_script_tx({{kTry, kDelete}, {kPlain, kInsert}})});
}

// The same after any other change of type in the child.
TEST_F(ProposeValidateAgreementTest, QueueInsertAfterTryInvokedBytestringWrite)
{
  seed(5000);
  expect_validators_agree(
      {make_script_tx({{kTry, kWriteByte}, {kPlain, kInsert}})});
}

// The same without a change of type: the child inserts with the ExclusiveLock
// storage flag set and the transaction clears the flag afterwards. A change
// that follows an exclusive one stays exclusive (#3006), and the validator
// sees only the unflagged insert.
TEST_F(ProposeValidateAgreementTest, QueueInsertWithExclusiveFlagClearedLater)
{
  seed(5000);
  expect_validators_agree(
      {make_script_tx({{kTry, kExclusiveInsert}, {kPlain, kClearFlags}})});
}

// Control: an owner that can cover either reservation.
TEST_F(ProposeValidateAgreementTest, QueueInsertAfterTryInvokedDeleteRichOwner)
{
  seed(1'000'000'000);
  expect_validators_agree(
      {make_script_tx({{kTry, kDelete}, {kPlain, kInsert}})});
  EXPECT_EQ(proposed_, std::vector{ExecResult::ExecResultOK});
}

// Control: without the TryInvoke the proposer pushes once, as a validator
// does, and refuses the transaction itself.
TEST_F(ProposeValidateAgreementTest, QueueInsertAfterPlainInvokedDelete)
{
  seed(5000);
  expect_validators_agree(
      {make_script_tx({{kPlain, kDelete}, {kPlain, kInsert}})});
  EXPECT_EQ(proposed_,
            std::vector{ExecResult::ExecResultTxNonDeterministicError});
}

//
// What a later push of a queue may drop.
//
// A TryInvoke child inserts an entry and consumes it again, so what it pushes
// says only that the transaction consumes. The transaction then deletes the
// key and inserts into it again, which starts a fresh queue that has consumed
// nothing: the root push carries an insert and no consume.
// RetrocausalQueueIt::narrow fails a push that drops an earlier consume with
// kInvalidExecutorBehavior, and the proposer reports the transaction as
// unrecoverable.
//
TEST_F(ProposeValidateAgreementTest, QueueRecreatedAfterTryInvokedSelfConsume)
{
  seed(1'000'000'000, /*with_item=*/false);
  expect_validators_agree({make_script_tx(
      {{kTry, kInsertAndConsume}, {kPlain, kDeleteAndInsert}})});
  EXPECT_EQ(proposed_, std::vector{ExecResult::ExecResultOK});
}

//
// Who may read a queue that is locked exclusively.
//
// The first transaction inserts an entry with the ExclusiveLock storage flag
// set, which leaves the key refusing every later request of the block. hogdb
// still serves the entry to other transactions, which read without a lock.
// The second transaction peeks at it and writes nothing. The proposer commits
// it without asking for the key. The validator has to submit the observation
// to have it checked, and that request is refused.
//
TEST_F(ProposeValidateAgreementTest, PeekAtEntryInsertedUnderExclusiveLock)
{
  seed(1'000'000'000, /*with_item=*/false);
  expect_validators_agree({make_script_tx({{kPlain, kExclusiveInsert}}),
                           make_script_tx({{kPlain, kPeek}})});
}

// The same read by a TryInvoke child that consumes the entry. In the
// proposer the child's push conflicts and the child fails; what it read stays
// recorded for the transaction.
TEST_F(ProposeValidateAgreementTest,
       TryInvokedConsumeOfEntryInsertedUnderExclusiveLock)
{
  seed(1'000'000'000, /*with_item=*/false);
  expect_validators_agree({make_script_tx({{kPlain, kExclusiveInsert}}),
                           make_script_tx({{kTryMayFail, kConsume}})});
}

// Control: without the flag the observation shares the queue's lock.
TEST_F(ProposeValidateAgreementTest, PeekAtEntryInsertedWithoutExclusiveLock)
{
  seed(1'000'000'000, /*with_item=*/false);
  expect_validators_agree(
      {make_script_tx({{kPlain, kInsert}}), make_script_tx({{kPlain, kPeek}})});
  EXPECT_EQ(proposed_,
            (std::vector{ExecResult::ExecResultOK, ExecResult::ExecResultOK}));
}

// NOLINTEND(bugprone-exception-escape)
} // namespace hogd
