#include <gtest/gtest.h>

#include <chrono>
#include <utility>
#include <vector>

#include "consensus.hh"
#include "db_sched.hh"
#include "hogd/base/chunked_vector.h"
#include "hogd/base/test.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_mempool/age_store.h"
#include "hogd/hog_mempool/block_transfers.h"
#include "hogd/hog_mempool/scheduler.h"
#include "sched_db.hh"
#include "sched_gateway.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/corosync.h"

namespace hogd {
namespace {

void
apply_delta(Scheduler &scheduler, const ContractAddress &account,
            BlockHeight height, int128_t delta)
{
  std::vector<DeltaChunk> chunks;
  chunks.push_back(
      {Delta{.address = account, .native_token_delta = to_xdr(delta)}});
  scheduler.process_transfers(
      BlockTransfers{.block = height,
                     .deltas = ChunkedVector<DeltaChunk>(std::move(chunks))})();
}

TEST(SchedulerAgeStoreTest, RecoversAllGroupsAndDiscardsUncheckpointedWrites)
{
  TmpDir dir;
  const AgeStoreConfig config{.path = dir.directory(),
                              .capacity_bytes = 64_MiB};
  const ContractAddress account{1};
  const ContractAddress zero{2};
  ConsensusValue tip{};
  tip.proposal_header.block_height = 10;
  NativeTokenAge expected{};
  {
    auto store = SchedulerAgeStore::open(config, tip);
    ASSERT_TRUE(store.has_value()) << store.error();
    ASSERT_FALSE((*store)->recovered_tip());
    Scheduler scheduler(10, std::move(*store));
    DbBalancePage page{};
    page.balances.push_back(
        {.address = account, .amount = to_xdr(uint128_t{100})});
    scheduler.restore_balances(page);
    scheduler.checkpoint_ages(tip)();

    SignedTransaction tx{};
    tx.tx.invocation.invoked_address = account;
    tx.tx.invocation.gas_limit = 40;
    scheduler.apply_committed_block_native_token_ages({tx}, 11)();
    apply_delta(scheduler, account, 11, 25);
    apply_delta(scheduler, zero, 11, 0);
    tip.prev_hash = sha256(tip);
    tip.proposal_header.block_height = 11;
    scheduler.checkpoint_ages(tip)();
    {
      auto [age, lock] = scheduler.get_cached_native_token_age(account);
      expected = *age;
    }
    EXPECT_EQ(from_xdr(
                  expected.num_native_tokens[kNativeTokenAgeGroupToSchedule]),
              60U);
    EXPECT_EQ(
        from_xdr(
            expected.num_native_tokens[kNativeTokenAgeGroupAlreadyScheduled]),
        40U);
    EXPECT_EQ(from_xdr(
                  expected.num_native_tokens[kNativeTokenAgeGroupReceived]),
              25U);
    EXPECT_EQ(expected.average_ages[kNativeTokenAgeGroupToSchedule], 10);
    apply_delta(scheduler, account, 12, -5);
  }
  auto store = SchedulerAgeStore::open(config, tip);
  ASSERT_TRUE(store.has_value()) << store.error();
  ASSERT_TRUE((*store)->recovered_tip());
  EXPECT_EQ((*store)->read(zero), (NativeTokenAge{.address = zero}));
  Scheduler scheduler(11, std::move(*store));
  {
    auto [age, lock] = scheduler.get_cached_native_token_age(account);
    EXPECT_EQ(*age, expected);
  }
  apply_delta(scheduler, account, 12, -25);
  auto [age, lock] = scheduler.get_cached_native_token_age(account);
  EXPECT_EQ(from_xdr(age->num_native_tokens[kNativeTokenAgeGroupReceived]), 0U);
  EXPECT_EQ(from_xdr(
                age->num_native_tokens[kNativeTokenAgeGroupAlreadyScheduled]),
            40U);
}

x23::Async<void>
queue_tip(Scheduler &scheduler, const ConsensusValue &tip)
{
  x23::CoroGuard guard;
  co_await guard(scheduler.pending_native_token_age_update_lock_);
  scheduler.queue_age_checkpoint(tip, guard);
}

TEST(SchedulerAgeStoreTest, BackgroundWriterCoalescesAndDrainsOnShutdown)
{
  TmpDir dir;
  const AgeStoreConfig config{.path = dir.directory(),
                              .capacity_bytes = 64_MiB};
  const ContractAddress account{1};
  ConsensusValue tip{};
  {
    auto store = SchedulerAgeStore::open(config, tip);
    ASSERT_TRUE(store.has_value()) << store.error();
    const auto *reader = store->get();
    Scheduler scheduler(0, std::move(*store));
    for (BlockHeight height = 1; height <= 3; ++height) {
      tip.proposal_header.block_height = height;
      queue_tip(scheduler, tip)();
      apply_delta(scheduler, account, height, 10);
      scheduler.transfer_finished_.store(height);
    }
    ASSERT_TRUE(wait_for_condition(
        [&] {
          const auto row = reader->read(account);
          return row &&
                 from_xdr(
                     row->num_native_tokens[kNativeTokenAgeGroupReceived]) ==
                     30;
        },
        std::chrono::seconds(10)));

    tip.proposal_header.block_height = 4;
    queue_tip(scheduler, tip)();
    apply_delta(scheduler, account, 4, -5);
    scheduler.transfer_finished_.store(4);
  }
  auto store = SchedulerAgeStore::open(config, tip);
  ASSERT_TRUE(store.has_value()) << store.error();
  ASSERT_TRUE((*store)->recovered_tip());
  const auto row = (*store)->read(account);
  if (!row) {
    FAIL() << "missing checkpointed account";
  }
  EXPECT_EQ(from_xdr(row->num_native_tokens[kNativeTokenAgeGroupReceived]),
            25U);
}

TEST(SchedulerAgeStoreTest, ParallelCheckpointKeepsLastUpdateForEachAccount)
{
  TmpDir dir;
  const AgeStoreConfig config{.path = dir.directory(),
                              .capacity_bytes = 64_MiB};
  ConsensusValue tip{};
  DeltaChunk deltas;
  for (size_t i = 0; i < 1024; ++i) {
    ContractAddress account{};
    account[0] = static_cast<unsigned char>(i);
    account[1] = static_cast<unsigned char>(i >> 8);
    deltas.push_back(
        {.address = account,
         .native_token_delta = to_xdr(static_cast<int128_t>(i + 1))});
  }
  {
    auto store = SchedulerAgeStore::open(config, tip);
    ASSERT_TRUE(store.has_value()) << store.error();
    Scheduler scheduler(0, std::move(*store));
    for (BlockHeight height = 1; height <= 2; ++height) {
      tip.proposal_header.block_height = height;
      scheduler.process_transfers(
          BlockTransfers{.block = height,
                         .deltas = ChunkedVector<DeltaChunk>(
                             std::vector<DeltaChunk>{deltas})})();
    }
    scheduler.checkpoint_ages(tip)();
  }
  auto store = SchedulerAgeStore::open(config, tip);
  ASSERT_TRUE(store.has_value()) << store.error();
  ASSERT_TRUE((*store)->recovered_tip());
  for (size_t i = 0; i < deltas.size(); ++i) {
    const auto row = (*store)->read(deltas[i].address);
    if (!row) {
      FAIL() << "missing checkpointed account " << i;
    }
    EXPECT_EQ(from_xdr(row->num_native_tokens[kNativeTokenAgeGroupReceived]),
              2 * (i + 1));
  }
}

TEST(SchedulerAgeStoreTest, BackgroundWriterSkipsIncompleteTransferPass)
{
  TmpDir dir;
  const AgeStoreConfig config{.path = dir.directory(),
                              .capacity_bytes = 64_MiB};
  const ContractAddress account{1};
  ConsensusValue tip{};
  {
    auto store = SchedulerAgeStore::open(config, tip);
    ASSERT_TRUE(store.has_value()) << store.error();
    Scheduler scheduler(0, std::move(*store));
    apply_delta(scheduler, account, 0, 100);
    scheduler.checkpoint_ages(tip)();
    scheduler.transfer_finished_.store(0);
    ConsensusValue next = tip;
    next.proposal_header.block_height = 1;
    queue_tip(scheduler, next)();
    apply_delta(scheduler, account, 1, 20);
    // Exit before the callback marks the transfer pass complete.
  }
  auto store = SchedulerAgeStore::open(config, tip);
  ASSERT_TRUE(store.has_value()) << store.error();
  ASSERT_TRUE((*store)->recovered_tip());
  const auto row = (*store)->read(account);
  if (!row) {
    FAIL() << "missing checkpointed account";
  }
  EXPECT_EQ(from_xdr(row->num_native_tokens[kNativeTokenAgeGroupReceived]),
            100U);
}

TEST(SchedulerAgeStoreTest, MismatchedTipReplacesRowsOnlyAfterCompleteRebuild)
{
  TmpDir dir;
  const AgeStoreConfig config{.path = dir.directory(),
                              .capacity_bytes = 64_MiB};
  ConsensusValue first{};
  first.proposal_header.block_height = 7;
  ConsensusValue other = first;
  other.proposal_header.storage_hash[0] = 1;
  const NativeTokenAge stale{.address = ContractAddress{1}};
  const NativeTokenAge replacement{.address = ContractAddress{2}};
  {
    auto store = SchedulerAgeStore::open(config, first);
    ASSERT_TRUE(store.has_value()) << store.error();
    auto second_writer = SchedulerAgeStore::open(config, first);
    EXPECT_FALSE(second_writer.has_value());
    (*store)->stage(stale);
    (*store)->checkpoint(first);
  }
  {
    auto store = SchedulerAgeStore::open(config, other);
    ASSERT_TRUE(store.has_value()) << store.error();
    EXPECT_FALSE((*store)->recovered_tip());
    EXPECT_FALSE((*store)->read(stale.address));
    (*store)->stage(replacement);
    // Interrupt the rebuild before the last page and the marker are synced.
  }
  {
    auto store = SchedulerAgeStore::open(config, first);
    ASSERT_TRUE(store.has_value()) << store.error();
    EXPECT_TRUE((*store)->recovered_tip());
    EXPECT_EQ((*store)->read(stale.address), stale);
    EXPECT_FALSE((*store)->read(replacement.address));
  }
  {
    auto store = SchedulerAgeStore::open(config, other);
    ASSERT_TRUE(store.has_value()) << store.error();
    (*store)->stage(replacement);
    (*store)->checkpoint(other);
  }
  auto store = SchedulerAgeStore::open(config, other);
  ASSERT_TRUE(store.has_value()) << store.error();
  EXPECT_TRUE((*store)->recovered_tip());
  EXPECT_FALSE((*store)->read(stale.address));
  EXPECT_EQ((*store)->read(replacement.address), replacement);
}

class NativeTokenAgeTest : public testing::Test {
protected:
  Scheduler scheduler_{10};
  const ContractAddress account_{1};

  void transfer(BlockHeight height, int128_t delta)
  {
    apply_delta(scheduler_, account_, height, delta);
  }

  NativeTokenAge age()
  {
    auto [cached, lock] = scheduler_.get_cached_native_token_age(account_);
    return *cached;
  }
};

TEST_F(NativeTokenAgeTest, OnlyCommittedDeltasChangeRecoveredBalance)
{
  DbBalancePage page{};
  page.balances.push_back(
      {.address = account_, .amount = to_xdr(uint128_t{100})});
  scheduler_.restore_balances(page);
  transfer(14, 100);
  auto current = age();
  EXPECT_EQ(from_xdr(current.num_native_tokens[kNativeTokenAgeGroupReceived]),
            200U);
  EXPECT_EQ(current.average_ages[kNativeTokenAgeGroupReceived], 12);

  SignedTransaction tx{};
  tx.tx.invocation.invoked_address = account_;
  tx.tx.invocation.gas_limit = 40;
  scheduler_.apply_committed_block_native_token_ages({tx}, 15)();
  transfer(15, -10);
  current = age();
  EXPECT_EQ(from_xdr(current.num_native_tokens[kNativeTokenAgeGroupToSchedule]),
            160U);
  EXPECT_EQ(
      from_xdr(current.num_native_tokens[kNativeTokenAgeGroupAlreadyScheduled]),
      30U);
  EXPECT_EQ(current.average_ages[kNativeTokenAgeGroupAlreadyScheduled], 15);
}

TEST_F(NativeTokenAgeTest, FirstCreditIsAppliedOnce)
{
  transfer(11, 100);
  const auto first = age();
  EXPECT_EQ(first.address, account_);
  EXPECT_EQ(from_xdr(first.num_native_tokens[kNativeTokenAgeGroupReceived]),
            100U);
  EXPECT_EQ(first.average_ages[kNativeTokenAgeGroupReceived], 11);
  transfer(12, -100);
  transfer(13, 50);
  const auto next = age();
  EXPECT_EQ(from_xdr(next.num_native_tokens[kNativeTokenAgeGroupReceived]),
            50U);
  EXPECT_EQ(next.average_ages[kNativeTokenAgeGroupReceived], 13);
}

void
nominate_one_transaction(Scheduler &scheduler, const ContractAddress &account)
{
  SignedTransaction tx{};
  tx.tx.invocation.invoked_address = account;
  tx.tx.invocation.gas_limit = 40;
  tx.tx.uniquifier.block_expiry_height = 20;
  const auto outcomes = scheduler.add_txs({tx}, {sha256(tx.tx)})();
  ASSERT_EQ(outcomes.size(), 1U);
  ASSERT_EQ(outcomes.front(),
            SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  scheduler.start_pending_nomination(1);
  x23::XdrVec<TransactionHash> hashes;
  SignedTransactionHashBatch signed_hashes;
  x23::XdrVec<SignedTransaction> txs;
  scheduler.schedule(1, hashes, signed_hashes, txs);
  ASSERT_EQ(txs.size(), 1U);
}

TEST(SchedulerAgeStoreTest, RestartAfterLocalNomination)
{
  for (const bool commit : {false, true}) {
    TmpDir dir;
    const AgeStoreConfig config{.path = dir.directory(),
                                .capacity_bytes = 64_MiB};
    const ContractAddress account{2};
    ConsensusValue tip{};
    tip.proposal_header.block_height = 10;
    NativeTokenAge expected{};
    {
      auto store = SchedulerAgeStore::open(config, tip);
      ASSERT_TRUE(store.has_value()) << store.error();
      Scheduler scheduler(10, std::move(*store));
      DbBalancePage page{};
      page.balances.push_back(
          {.address = account, .amount = to_xdr(uint128_t{100})});
      scheduler.restore_balances(page);
      scheduler.checkpoint_ages(tip)();
      ASSERT_NO_FATAL_FAILURE(nominate_one_transaction(scheduler, account));
      if (commit) {
        scheduler.commit_pending_nomination(1);
      }
      else {
        scheduler.abandon_pending_nomination(1);
      }
      tip.proposal_header.block_height = 11;
      scheduler.checkpoint_ages(tip)();
      auto [age, lock] = scheduler.get_cached_native_token_age(account);
      expected = *age;
      EXPECT_EQ(
          from_xdr(
              expected.num_native_tokens[kNativeTokenAgeGroupAlreadyScheduled]),
          commit ? 40U : 0U);
    }
    auto store = SchedulerAgeStore::open(config, tip);
    ASSERT_TRUE(store.has_value()) << store.error();
    ASSERT_TRUE((*store)->recovered_tip());
    EXPECT_EQ((*store)->read(account), expected);
  }
}

TEST_F(NativeTokenAgeTest, AbandonDiscardsSpeculativeAges)
{
  DbBalancePage page{};
  page.balances.push_back(
      {.address = account_, .amount = to_xdr(uint128_t{100})});
  scheduler_.restore_balances(page);
  const auto before = age();
  ASSERT_NO_FATAL_FAILURE(nominate_one_transaction(scheduler_, account_));
  scheduler_.abandon_pending_nomination(1);
  EXPECT_EQ(age(), before);
}

TEST_F(NativeTokenAgeTest, ZeroBalanceIsDistinctFromMissing)
{
  SignedTransaction tx{};
  tx.tx.invocation.invoked_address = account_;
  tx.tx.uniquifier.block_expiry_height = 20;
  auto submit = [&] { return scheduler_.add_txs({tx}, {sha256(tx.tx)})(); };
  const auto missing = submit();
  ASSERT_EQ(missing.size(), 1U);
  EXPECT_EQ(missing.front(),
            SchedGatewaySubmitOutcome::SchedGatewaySubmitUnfunded);
  transfer(11, 0);
  const auto funded = submit();
  ASSERT_EQ(funded.size(), 1U);
  EXPECT_EQ(funded.front(),
            SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  EXPECT_EQ(age(), (NativeTokenAge{.address = account_}));
}

} // namespace
} // namespace hogd
