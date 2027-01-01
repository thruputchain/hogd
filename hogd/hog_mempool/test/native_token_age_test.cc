#include <gtest/gtest.h>

#include <utility>
#include <vector>

#include "db_sched.hh"
#include "hogd/base/chunked_vector.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_mempool/block_transfers.h"
#include "hogd/hog_mempool/scheduler.h"
#include "hogd/xdr/signed_transaction_hash.h"
#include "sched_db.hh"
#include "sched_gateway.hh"
#include "transaction.hh"
#include "types.hh"

namespace hogd {
namespace {

class NativeTokenAgeTest : public testing::Test {
protected:
  Scheduler scheduler{10};
  const ContractAddress account{1};

  void transfer(BlockHeight height, int128_t delta)
  {
    std::vector<DeltaChunk> chunks;
    chunks.push_back(
        {Delta{.address = account, .native_token_delta = to_xdr(delta)}});
    scheduler.process_transfers(
        BlockTransfers{.block = height,
                       .deltas =
                           ChunkedVector<DeltaChunk>(std::move(chunks))})();
  }

  NativeTokenAge age()
  {
    auto [cached, lock] = scheduler.get_cached_native_token_age(account);
    return *cached;
  }
};

TEST_F(NativeTokenAgeTest, OnlyCommittedDeltasChangeRecoveredBalance)
{
  DbBalancePage page{};
  page.balances.push_back(
      {.address = account, .amount = to_xdr(uint128_t{100})});
  scheduler.restore_balances(page);
  transfer(14, 100);
  auto current = age();
  EXPECT_EQ(from_xdr(current.num_native_tokens[kNativeTokenAgeGroupReceived]),
            200U);
  EXPECT_EQ(current.average_ages[kNativeTokenAgeGroupReceived], 12);

  SignedTransaction tx{};
  tx.tx.invocation.invoked_address = account;
  tx.tx.invocation.gas_limit = 40;
  scheduler.apply_committed_block_native_token_ages({tx}, 15)();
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
  EXPECT_EQ(first.address, account);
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

TEST_F(NativeTokenAgeTest, AbandonDiscardsSpeculativeAges)
{
  DbBalancePage page{};
  page.balances.push_back(
      {.address = account, .amount = to_xdr(uint128_t{100})});
  scheduler.restore_balances(page);
  SignedTransaction tx{};
  tx.tx.invocation.invoked_address = account;
  tx.tx.invocation.gas_limit = 40;
  tx.tx.uniquifier.block_expiry_height = 20;
  const auto outcomes = scheduler.add_txs({tx}, {sha256(tx.tx)})();
  ASSERT_EQ(outcomes.size(), 1U);
  ASSERT_EQ(outcomes.front(),
            SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  const auto before = age();
  scheduler.start_pending_nomination(1);
  x23::XdrVec<TransactionHash> hashes;
  SignedTransactionHashBatch signed_hashes;
  x23::XdrVec<SignedTransaction> txs;
  scheduler.schedule(1, hashes, signed_hashes, txs);
  ASSERT_EQ(txs.size(), 1U);
  scheduler.abandon_pending_nomination(1);
  EXPECT_EQ(age(), before);
}

TEST_F(NativeTokenAgeTest, ZeroBalanceIsDistinctFromMissing)
{
  SignedTransaction tx{};
  tx.tx.invocation.invoked_address = account;
  tx.tx.uniquifier.block_expiry_height = 20;
  auto submit = [&] { return scheduler.add_txs({tx}, {sha256(tx.tx)})(); };
  const auto missing = submit();
  ASSERT_EQ(missing.size(), 1U);
  EXPECT_EQ(missing.front(),
            SchedGatewaySubmitOutcome::SchedGatewaySubmitUnfunded);
  transfer(11, 0);
  const auto funded = submit();
  ASSERT_EQ(funded.size(), 1U);
  EXPECT_EQ(funded.front(),
            SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  EXPECT_EQ(age(), (NativeTokenAge{.address = account}));
}

} // namespace
} // namespace hogd
