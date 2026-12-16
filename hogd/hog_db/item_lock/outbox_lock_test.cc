#include "hogd/hog_db/item_lock/outbox_lock.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <format>
#include <initializer_list>
#include <memory>
#include <optional>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "db_conflict.hh"
#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/auth_change_subscription_manager.h"
#include "hogd/hog_db/background_commit_worker.h"
#include "hogd/hog_db/block_tx.h"
#include "hogd/hog_db/change_set.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/invoke_tx.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "rpc_types.hh"
#include "storage_item.hh"
#include "types.hh"
#include "x23/tests/death_test.h"

namespace hogd {

namespace {

constexpr StorageCostModel kCostModel = StorageCostModel(12000, 10, 8, 7, 1234);
constexpr BlockHeight kHeight = 2;
// The per-block message limit the lock-level tests run under.
constexpr uint32_t kLimit = 8;

Address
owner()
{
  return make_address(0x0b0c);
}

ItemKey const &
outbox_key()
{
  static const ItemKey key = make_outbox_item_key(owner());
  return key;
}

NetworkConfigParams
params_with_limit(uint32_t limit)
{
  NetworkConfigParams params;
  params.max_outbound_queue_block_entries = limit;
  return params;
}

NetworkConfigParams const &
limit_params()
{
  static const NetworkConfigParams params = params_with_limit(kLimit);
  return params;
}

NetworkConfigParams const &
zero_limit_params()
{
  static const NetworkConfigParams params = params_with_limit(0);
  return params;
}

LockContext
make_context(std::optional<DbConflictCode> *conflict_reason = nullptr,
             NetworkConfigParams const &params = limit_params())
{
  LockContext ctx(nullptr, kHeight, outbox_key(), &kCostModel, &params);
  ctx.conflict_reason = conflict_reason;
  return ctx;
}

// A transaction holding [n] inserts.
OutboxIt
inserts(uint64_t n)
{
  return OutboxIt(n);
}

constexpr StorageDeltaFlagSet kNoFlags =
    std::to_underlying(StorageDeltaFlags::None);

} // namespace

TEST(OutboxKeyTest, DistinctFromOtherKeysOfTheSameAddress)
{
  EXPECT_TRUE(outbox_key().is_outbox());
  EXPECT_EQ(outbox_key(), make_outbox_item_key(owner()));
  EXPECT_NE(outbox_key(), make_outbox_item_key(make_address(0x0b0d)));
  EXPECT_NE(outbox_key(), make_replay_cache_item_key(owner()));
  EXPECT_NE(outbox_key(), make_address_balance_item_key(owner()));
  EXPECT_FALSE(make_replay_cache_item_key(owner()).is_outbox());
  EXPECT_EQ(std::format("{}", outbox_key()), std::format("{}:outbox", owner()));
}

TEST(OutboxItTest, NarrowAlwaysCommutes)
{
  auto later = inserts(3);
  auto narrowed = later.narrow(inserts(1));
  ASSERT_TRUE(narrowed.has_value());
  EXPECT_TRUE(*narrowed);

  ItemChange earlier_change(inserts(1));
  ItemChange later_change(inserts(3));
  ASSERT_TRUE(later_change.narrow(earlier_change).has_value());
  EXPECT_FALSE(later_change.is_exclusive());
  EXPECT_TRUE(later_change.is_outbox());
}

TEST(OutboxItTest, NarrowKeepsTheHighWaterMark)
{
  // A count that drops (inserts discarded with a failed try_invoke) keeps the
  // transaction's peak, which the lock goes on reserving.
  auto later = inserts(2);
  ASSERT_TRUE(later.narrow(inserts(5)).has_value());
  EXPECT_EQ(later.message_count(), 2U);
  EXPECT_EQ(later.max_message_count(), 5U);

  auto latest = inserts(3);
  ASSERT_TRUE(latest.narrow(later).has_value());
  EXPECT_EQ(latest.max_message_count(), 5U);
}

TEST(OutboxLockTest, CommitReleasesTheExcessOverTheHighWaterMark)
{
  OutboxLock lock;
  auto ctx = make_context();

  auto peak = inserts(5);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &peak, ctx).has_value());
  auto dropped = inserts(2);
  ASSERT_TRUE(dropped.narrow(peak).has_value());
  ASSERT_TRUE(lock.try_atomic_change_lock(&peak, &dropped, ctx).has_value());
  // The peak stays held until the transaction commits.
  EXPECT_EQ(lock.held_message_count(), 5U);

  EXPECT_EQ(lock.commit_change(true, 0, dropped, ctx), 0);
  EXPECT_EQ(lock.committed_message_count(), 2U);
  EXPECT_EQ(lock.held_message_count(), 2U);
}

TEST(OutboxLockTest, HoldsAndReleasesWithoutStorageCost)
{
  OutboxLock lock;
  auto ctx = make_context();

  auto a = inserts(2);
  auto b = inserts(1);

  auto r = lock.try_atomic_change_lock(nullptr, &a, ctx);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, 0);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &b, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), 3U);

  // Grow a, then release it.
  auto a2 = inserts(3);
  ASSERT_TRUE(lock.try_atomic_change_lock(&a, &a2, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), 4U);
  ASSERT_TRUE(lock.try_atomic_change_lock(&a2, nullptr, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), 1U);
}

TEST(OutboxLockTest, RefusedPastTheBlockLimit)
{
  OutboxLock lock;
  std::optional<DbConflictCode> reason;
  auto ctx = make_context(&reason);

  auto most = inserts(kLimit - 1);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &most, ctx).has_value());

  auto two = inserts(2);
  auto refused = lock.try_atomic_change_lock(nullptr, &two, ctx);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), HogDbCode::kConflict);
  EXPECT_EQ(reason, DbConflictCode::CapacityExceeded);
  // A refusal changes nothing.
  EXPECT_EQ(lock.held_message_count(), kLimit - 1);

  auto one = inserts(1);
  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &one, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), kLimit);

  // Growing a held change past the limit is refused too.
  auto one_more = inserts(2);
  EXPECT_FALSE(lock.try_atomic_change_lock(&one, &one_more, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), kLimit);

  // Shrinking is always admitted.
  auto none = inserts(0);
  EXPECT_TRUE(lock.try_atomic_change_lock(&most, &none, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), 1U);
}

TEST(OutboxLockTest, ZeroLimitAdmitsNoMessage)
{
  OutboxLock lock;
  std::optional<DbConflictCode> reason;
  auto ctx = make_context(&reason, zero_limit_params());

  auto one = inserts(1);
  EXPECT_FALSE(lock.try_atomic_change_lock(nullptr, &one, ctx).has_value());
  EXPECT_EQ(reason, DbConflictCode::CapacityExceeded);
  auto none = inserts(0);
  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &none, ctx).has_value());
}

TEST(OutboxLockTest, ShrinkNeverChecksTheLimit)
{
  OutboxLock lock;
  auto ctx = make_context();
  auto a = inserts(3);
  auto b = inserts(2);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &a, ctx).has_value());
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &b, ctx).has_value());

  // A shrink passes even where the limit is below what the outbox holds.
  auto no_limit = make_context(nullptr, zero_limit_params());
  EXPECT_TRUE(lock.try_atomic_change_lock(&b, nullptr, no_limit).has_value());
  auto smaller = inserts(1);
  EXPECT_TRUE(lock.try_atomic_change_lock(&a, &smaller, no_limit).has_value());
  EXPECT_EQ(lock.held_message_count(), 1U);
}

TEST(OutboxLockTest, CommittedCountIsTheSumWhateverTheCommitOrder)
{
  auto ctx = make_context();
  for (auto const &order :
       {std::vector<size_t>{0, 1, 2}, {2, 1, 0}, {1, 2, 0}}) {
    OutboxLock lock;
    std::vector<OutboxIt> txs{inserts(2), inserts(1), inserts(4)};
    for (auto &tx : txs) {
      ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &tx, ctx).has_value());
    }
    bool first = true;
    for (size_t i : order) {
      EXPECT_EQ(lock.commit_change(first, 0, txs[i], ctx), 0);
      first = false;
    }
    EXPECT_EQ(lock.committed_message_count(), 7U);
  }
}

TEST(OutboxItemLockTest, ConcurrentInsertersCommitWithoutCost)
{
  ItemLock lock(0);
  auto ctx = make_context();

  ItemChange a(inserts(1));
  ItemChange b(inserts(2));

  auto ra = lock.try_atomic_change_lock(nullptr, &a, ctx);
  ASSERT_TRUE(ra.has_value());
  EXPECT_EQ(*ra, 0);
  auto rb = lock.try_atomic_change_lock(nullptr, &b, ctx);
  ASSERT_TRUE(rb.has_value());
  EXPECT_EQ(*rb, 0);

  auto cb = lock.commit_change(std::move(b), ctx);
  ASSERT_TRUE(cb.has_value());
  EXPECT_EQ(*cb, 0);
  auto ca = lock.commit_change(std::move(a), ctx);
  ASSERT_TRUE(ca.has_value());
  EXPECT_EQ(*ca, 0);

  auto const *outbox = lock.get_inner<OutboxLock>();
  ASSERT_NE(outbox, nullptr);
  EXPECT_EQ(outbox->committed_message_count(), 3U);
}

TEST(OutboxItemLockTest, LimitHoldsAfterFinalize)
{
  ItemLock lock(0);
  std::optional<DbConflictCode> reason;
  auto ctx = make_context(&reason);

  ItemChange first(inserts(kLimit));
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &first, ctx).has_value());
  ASSERT_TRUE(lock.commit_change(std::move(first), ctx).has_value());
  ASSERT_TRUE(lock.is_finalized());

  ItemChange second(inserts(1));
  EXPECT_FALSE(lock.try_atomic_change_lock(nullptr, &second, ctx).has_value());
  EXPECT_EQ(reason, DbConflictCode::CapacityExceeded);
}

// NOLINTNEXTLINE(misc-use-internal-linkage)
class OutboxBlockTest : public testing::Test {
protected:
  void SetUp() override
  {
    auto dir = Directory::open_temporary();
    ASSERT_TRUE(dir.has_value());
    dir_path_ = dir->get_path();
    auto db = Database::open(dir->get_path(),
                             Database::estimate_heap_size(10_MiB), 0);
    ASSERT_TRUE(db.has_value());
    dao_ = std::make_unique<HogDbDAO>(RAMDB(std::move(*db)));
    ASSERT_TRUE(dao_->write_address_balance(owner(), kBalance).has_value());
  }

  void TearDown() override
  {
    dao_.reset();
    std::error_code ignored;
    std::filesystem::remove_all(dir_path_, ignored);
  }

  std::unique_ptr<PerThreadARC<BlockTX>> open_block(
      BlockExecutionMode mode,
      uint32_t max_outbox_block_messages = kDefaultMaxOutboundQueueBlockEntries)
  {
    NetworkConfigParams params;
    params.max_outbound_queue_block_entries = max_outbox_block_messages;
    return std::make_unique<PerThreadARC<BlockTX>>(*dao_, kCostModel,
                                                   background_commit_worker_,
                                                   kHeight, mode, params);
  }

  static std::unique_ptr<InvokeTX> open_tx(PerThreadARC<BlockTX> &block)
  {
    CHECK(block.try_acquire_reference());
    return std::make_unique<InvokeTX>(block);
  }

  static constexpr int128_t kBalance = 1'000'000;
  static constexpr auto kProposal =
      BlockExecutionMode::kBlockExecutionModeProposal;
  static constexpr auto kValidation =
      BlockExecutionMode::kBlockExecutionModeValidation;

  std::filesystem::path dir_path_;
  std::unique_ptr<HogDbDAO> dao_;
  AuthChangeSubscriptionManager subscription_manager_;
  BackgroundCommitWorker background_commit_worker_ =
      BackgroundCommitWorker(subscription_manager_, nullptr);
};

TEST_F(OutboxBlockTest, BlockWritesNothingAndChargesNothing)
{
  const StorageLongHash hash_at_start = dao_->compute_full_db_hash();
  auto block = open_block(kValidation);
  auto tx1 = open_tx(*block);
  auto tx2 = open_tx(*block);

  ASSERT_TRUE(tx1->request_outbox(outbox_key(), 1, kNoFlags).has_value());
  // A later request carries every insert the transaction has made.
  ASSERT_TRUE(tx1->request_outbox(outbox_key(), 2, kNoFlags).has_value());
  ASSERT_TRUE(tx2->request_outbox(outbox_key(), 1, kNoFlags).has_value());
  ASSERT_TRUE(tx1->sync_balance_locks().has_value());
  ASSERT_TRUE(tx2->sync_balance_locks().has_value());
  ASSERT_TRUE(tx2->commit().has_value());
  ASSERT_TRUE(tx1->commit().has_value());

  auto closed = block->get().close(hash_at_start);
  ASSERT_TRUE(closed.has_value()) << std::format("{}", closed.error());
  EXPECT_EQ(*closed, hash_at_start);
  ASSERT_TRUE(block->get().commit().has_value());

  EXPECT_EQ(dao_->compute_full_db_hash(), hash_at_start);
  auto balance = dao_->read_address_balance(owner());
  ASSERT_TRUE(balance.has_value());
  EXPECT_TRUE(*balance == kBalance);
}

TEST_F(OutboxBlockTest, ProposerLeavesOutTransactionOverTheLimit)
{
  auto block = open_block(kProposal, /*max_outbox_block_messages=*/2);
  EXPECT_EQ(block->get().max_outbox_block_messages(), 2U);
  auto tx1 = open_tx(*block);
  auto tx2 = open_tx(*block);

  ASSERT_TRUE(tx1->request_outbox(outbox_key(), 2, kNoFlags).has_value());
  auto refused = tx2->request_outbox(outbox_key(), 1, kNoFlags);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(tx2->conflict_reason_for(refused.error().code()),
            DbConflictCode::CapacityExceeded);
}

// A validator pushes each transaction once, with its final count, so it
// refuses at lock time exactly what takes the block past the limit.
TEST_F(OutboxBlockTest, ValidatorRefusesTransactionOverTheLimit)
{
  auto block = open_block(kValidation, /*max_outbox_block_messages=*/2);
  auto tx1 = open_tx(*block);
  auto tx2 = open_tx(*block);

  ASSERT_TRUE(tx1->request_outbox(outbox_key(), 2, kNoFlags).has_value());
  auto refused = tx2->request_outbox(outbox_key(), 1, kNoFlags);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(tx2->conflict_reason_for(refused.error().code()),
            DbConflictCode::CapacityExceeded);
}

TEST_F(OutboxBlockTest, ValidatorAcceptsBlockAtTheLimit)
{
  const StorageLongHash hash_at_start = dao_->compute_full_db_hash();
  auto block = open_block(kValidation, /*max_outbox_block_messages=*/3);
  auto tx1 = open_tx(*block);
  auto tx2 = open_tx(*block);

  ASSERT_TRUE(tx1->request_outbox(outbox_key(), 2, kNoFlags).has_value());
  ASSERT_TRUE(tx2->request_outbox(outbox_key(), 1, kNoFlags).has_value());
  ASSERT_TRUE(tx1->sync_balance_locks().has_value());
  ASSERT_TRUE(tx2->sync_balance_locks().has_value());
  ASSERT_TRUE(tx2->commit().has_value());
  ASSERT_TRUE(tx1->commit().has_value());

  EXPECT_TRUE(block->get().close(hash_at_start).has_value());
}

// A transaction's count can drop when a try_invoke that inserted fails. It
// holds its peak until it commits, and then only its final count.
TEST_F(OutboxBlockTest, PeakIsHeldUntilCommit)
{
  auto block = open_block(kProposal, /*max_outbox_block_messages=*/5);
  auto tx1 = open_tx(*block);
  auto tx2 = open_tx(*block);

  ASSERT_TRUE(tx1->request_outbox(outbox_key(), 4, kNoFlags).has_value());
  ASSERT_TRUE(tx1->request_outbox(outbox_key(), 2, kNoFlags).has_value());

  auto refused = tx2->request_outbox(outbox_key(), 2, kNoFlags);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(tx2->conflict_reason_for(refused.error().code()),
            DbConflictCode::CapacityExceeded);

  ASSERT_TRUE(tx1->sync_balance_locks().has_value());
  ASSERT_TRUE(tx1->commit().has_value());
  EXPECT_TRUE(tx2->request_outbox(outbox_key(), 2, kNoFlags).has_value());
}

TEST_F(OutboxBlockTest, ZeroCountIsInvalid)
{
  auto block = open_block(kValidation);
  auto tx = open_tx(*block);
  auto refused = tx->request_outbox(outbox_key(), 0, kNoFlags);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), HogDbCode::kInvalidExecutorBehavior);
}

TEST_F(OutboxBlockTest, ExclusiveLockFlagIsDenied)
{
  auto block = open_block(kProposal);
  auto tx = open_tx(*block);
  auto refused =
      tx->request_outbox(outbox_key(), 1,
                         std::to_underlying(StorageDeltaFlags::ExclusiveLock));
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), HogDbCode::kConflict);
  EXPECT_EQ(tx->conflict_reason_for(HogDbCode::kConflict),
            DbConflictCode::ExclusiveLockDenied);
}

TEST_F(OutboxBlockTest, StorageKeyMapsToTheOutbox)
{
  EXPECT_EQ(make_item_key(AddressAndKey{.address = owner().get_raw(),
                                        .key = StorageKey(
                                            StorageKeyType::OutboundQueue)}),
            outbox_key());
}

TEST_F(OutboxBlockTest, RollbackReturnsCapacity)
{
  constexpr uint32_t kBlockLimit = 4;
  auto block = open_block(kProposal, kBlockLimit);
  auto tx1 = open_tx(*block);
  auto tx2 = open_tx(*block);

  ASSERT_TRUE(
      tx1->request_outbox(outbox_key(), kBlockLimit / 2, kNoFlags).has_value());

  int depth = tx1->create_savepoint();
  ASSERT_TRUE(
      tx1->request_outbox(outbox_key(), kBlockLimit, kNoFlags).has_value());

  // tx1 now holds the whole outbox.
  auto refused = tx2->request_outbox(outbox_key(), 1, kNoFlags);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), HogDbCode::kConflict);
  EXPECT_EQ(tx2->conflict_reason_for(HogDbCode::kConflict),
            DbConflictCode::CapacityExceeded);

  // Discard what tx1 did since the savepoint.
  tx1->rollback_to_savepoint(depth - 1);
  EXPECT_TRUE(tx2->request_outbox(outbox_key(), 1, kNoFlags).has_value());
}

// An outbox key only ever holds outbox changes, and an outbox change only ever
// goes to one. Only a buggy executor sends anything else.
TEST_F(OutboxBlockTest, OutboxKeysAndChangesMustMatch)
{
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  auto block = open_block(kProposal);
  auto tx = open_tx(*block);
  X23_EXPECT_DEATH(std::ignore = tx->request_outbox(make_item_key(owner(), 0),
                                                    1, kNoFlags),
                   "CHECK");
  X23_EXPECT_DEATH(std::ignore = tx->request_deletion(outbox_key(), kNoFlags),
                   "CHECK");
}

} // namespace hogd
