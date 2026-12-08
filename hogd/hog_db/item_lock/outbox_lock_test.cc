#include "hogd/hog_db/item_lock/outbox_lock.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <filesystem>
#include <format>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "db_conflict.hh"
#include "hog_exec_constants.hh"
#include "hogd/base/io.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/auth_change_subscription_manager.h"
#include "hogd/hog_db/background_commit_worker.h"
#include "hogd/hog_db/block_tx.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/invoke_tx.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/item_lock/pointer_lock.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "rpc_types.hh"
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

LockContext
make_context(std::optional<DbConflictCode> *conflict_reason = nullptr,
             uint32_t limit = kLimit)
{
  LockContext ctx(nullptr, kHeight, outbox_key(), &kCostModel);
  ctx.conflict_reason = conflict_reason;
  ctx.max_outbox_block_messages = limit;
  return ctx;
}

OutboxMessage
message(std::initializer_list<uint8_t> bytes)
{
  OutboxMessage out;
  for (uint8_t b : bytes) {
    out.push_back(std::byte{b});
  }
  return out;
}

OutboxIt
messages(std::initializer_list<OutboxMessage> msgs)
{
  return OutboxIt(std::vector<OutboxMessage>(msgs));
}

OutboxIt
n_messages(size_t n)
{
  return OutboxIt(std::vector<OutboxMessage>(n, message({0x01})));
}

std::vector<OutboxMessage>
to_vectors(std::vector<std::span<const std::byte>> const &views)
{
  std::vector<OutboxMessage> out;
  out.reserve(views.size());
  for (auto view : views) {
    out.emplace_back(view.begin(), view.end());
  }
  return out;
}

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
  auto earlier = messages({message({1})});
  auto narrowed = OutboxIt::narrow(earlier);
  ASSERT_TRUE(narrowed.has_value());
  EXPECT_TRUE(*narrowed);

  ItemChange earlier_change(messages({message({1})}));
  ItemChange later_change(messages({message({1}), message({2, 3})}));
  ASSERT_TRUE(later_change.narrow(earlier_change).has_value());
  EXPECT_FALSE(later_change.is_exclusive());
  EXPECT_TRUE(later_change.is_outbox());
}

TEST(OutboxLockTest, ReservesAndReleasesWithoutStorageCost)
{
  OutboxLock lock;
  auto ctx = make_context();

  auto a = messages({message({1, 2}), message({3})});
  auto b = messages({message({4, 5, 6})});

  auto r = lock.try_atomic_change_lock(nullptr, &a, ctx);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, 0);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &b, ctx).has_value());
  EXPECT_EQ(lock.reserved_message_count(), 3U);

  // Grow a, then release it.
  auto a2 = messages({message({1, 2}), message({3}), message({7})});
  ASSERT_TRUE(lock.try_atomic_change_lock(&a, &a2, ctx).has_value());
  EXPECT_EQ(lock.reserved_message_count(), 4U);
  ASSERT_TRUE(lock.try_atomic_change_lock(&a2, nullptr, ctx).has_value());
  EXPECT_EQ(lock.reserved_message_count(), 1U);
}

TEST(OutboxLockTest, RefusesMessagesPastTheBlockLimit)
{
  OutboxLock lock;
  std::optional<DbConflictCode> reason;
  auto ctx = make_context(&reason);

  auto most = n_messages(kLimit - 1);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &most, ctx).has_value());

  auto two = n_messages(2);
  auto refused = lock.try_atomic_change_lock(nullptr, &two, ctx);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), HogDbCode::kConflict);
  EXPECT_EQ(reason, DbConflictCode::CapacityExceeded);
  // A refusal changes nothing.
  EXPECT_EQ(lock.reserved_message_count(), kLimit - 1);

  auto one = n_messages(1);
  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &one, ctx).has_value());
  EXPECT_EQ(lock.reserved_message_count(), kLimit);

  // Growing an existing reservation past the limit is refused too.
  auto one_more = n_messages(2);
  EXPECT_FALSE(lock.try_atomic_change_lock(&one, &one_more, ctx).has_value());
  EXPECT_EQ(lock.reserved_message_count(), kLimit);

  // Shrinking is always admitted.
  auto none = n_messages(0);
  EXPECT_TRUE(lock.try_atomic_change_lock(&most, &none, ctx).has_value());
  EXPECT_EQ(lock.reserved_message_count(), 1U);
}

TEST(OutboxLockTest, MessageSizeIsNotLimited)
{
  OutboxLock lock;
  auto ctx = make_context();

  auto big = OutboxIt({OutboxMessage(size_t{4} << 20, std::byte{0x5a})});
  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &big, ctx).has_value());
  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &big, ctx).has_value());
  EXPECT_EQ(lock.reserved_message_count(), 2U);
}

TEST(OutboxLockTest, ZeroLimitAdmitsNoMessage)
{
  OutboxLock lock;
  std::optional<DbConflictCode> reason;
  auto ctx = make_context(&reason, /*limit=*/0);

  auto one = n_messages(1);
  EXPECT_FALSE(lock.try_atomic_change_lock(nullptr, &one, ctx).has_value());
  EXPECT_EQ(reason, DbConflictCode::CapacityExceeded);
  auto none = n_messages(0);
  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &none, ctx).has_value());
}

TEST(OutboxLockTest, ShrinkNeverChecksTheLimit)
{
  OutboxLock lock;
  auto ctx = make_context();
  auto a = n_messages(3);
  auto b = n_messages(2);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &a, ctx).has_value());
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &b, ctx).has_value());

  // BlockTX::unlock carries no limit: a release still succeeds while other
  // transactions hold messages.
  auto no_limit = make_context(nullptr, /*limit=*/0);
  EXPECT_TRUE(lock.try_atomic_change_lock(&b, nullptr, no_limit).has_value());
  auto smaller = n_messages(1);
  EXPECT_TRUE(lock.try_atomic_change_lock(&a, &smaller, no_limit).has_value());
  EXPECT_EQ(lock.reserved_message_count(), 1U);
}

TEST(OutboxLockTest, TrieOrderDoesNotDependOnCommitOrder)
{
  auto ctx = make_context();
  auto make_txs = [] {
    return std::vector<OutboxIt>{
        messages({message({3}), message({1, 1})}),
        messages({message({2}), message({1})}),
        messages({message({1, 1})}),
    };
  };
  const std::vector<OutboxMessage> expected = {message({1}), message({1, 1}),
                                               message({1, 1}), message({2}),
                                               message({3})};

  for (auto const &order :
       {std::vector<size_t>{0, 1, 2}, {2, 1, 0}, {1, 2, 0}}) {
    OutboxLock lock;
    auto txs = make_txs();
    for (auto &tx : txs) {
      ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &tx, ctx).has_value());
    }
    bool first = true;
    for (size_t i : order) {
      EXPECT_EQ(lock.commit_change(first, 0, txs[i], ctx), 0);
      first = false;
    }
    EXPECT_EQ(to_vectors(lock.committed_messages_in_trie_order()), expected);
    EXPECT_EQ(lock.reserved_message_count(), expected.size());
  }
}

TEST(OutboxItemLockTest, ConcurrentAppendersCommitWithoutCost)
{
  ItemLock lock(0);
  auto ctx = make_context();

  ItemChange a(messages({message({0xa})}));
  ItemChange b(messages({message({0xb}), message({0xb, 0xb})}));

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

  auto const *outbox = lock.get_inner<PointerLock<OutboxLock>>();
  ASSERT_NE(outbox, nullptr);
  EXPECT_EQ(to_vectors(outbox->get()->committed_messages_in_trie_order()),
            (std::vector<OutboxMessage>{message({0xa}), message({0xb}),
                                        message({0xb, 0xb})}));
}

TEST(OutboxItemLockTest, AppendAfterFinalizeStillEnforcesTheLimit)
{
  ItemLock lock(0);
  std::optional<DbConflictCode> reason;
  auto ctx = make_context(&reason);

  ItemChange first(n_messages(kLimit));
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &first, ctx).has_value());
  ASSERT_TRUE(lock.commit_change(std::move(first), ctx).has_value());
  ASSERT_TRUE(lock.is_finalized());

  ItemChange second(n_messages(1));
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
      uint32_t max_outbox_block_messages = kDefaultMaxOutboundQueueBlockEntries)
  {
    return std::make_unique<PerThreadARC<BlockTX>>(
        *dao_, kCostModel, background_commit_worker_, kHeight,
        BlockExecutionMode::kBlockExecutionModeValidation,
        static_cast<uint32_t>(kMaxSavepointDepth), max_outbox_block_messages);
  }

  static constexpr int128_t kBalance = 1'000'000;

  std::filesystem::path dir_path_;
  std::unique_ptr<HogDbDAO> dao_;
  AuthChangeSubscriptionManager subscription_manager_;
  BackgroundCommitWorker background_commit_worker_ =
      BackgroundCommitWorker(subscription_manager_, nullptr);
};

TEST_F(OutboxBlockTest, BlockWritesNothingAndChargesNothing)
{
  const StorageLongHash hash_at_start = dao_->compute_full_db_hash();
  auto block = open_block();

  ASSERT_TRUE(block->try_acquire_reference());
  auto tx1 = std::make_unique<InvokeTX>(*block);
  ASSERT_TRUE(block->try_acquire_reference());
  auto tx2 = std::make_unique<InvokeTX>(*block);

  ASSERT_TRUE(tx1->request_outbox(owner(), {message({1})}).has_value());
  // A later request carries every message the transaction appends.
  ASSERT_TRUE(
      tx1->request_outbox(owner(), {message({1}), message({2})}).has_value());
  ASSERT_TRUE(tx2->request_outbox(owner(), {message({3})}).has_value());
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

TEST_F(OutboxBlockTest, BlockLimitComesFromTheBlock)
{
  auto block = open_block(/*max_outbox_block_messages=*/2);
  EXPECT_EQ(block->get().max_outbox_block_messages(), 2U);

  ASSERT_TRUE(block->try_acquire_reference());
  auto tx1 = std::make_unique<InvokeTX>(*block);
  ASSERT_TRUE(block->try_acquire_reference());
  auto tx2 = std::make_unique<InvokeTX>(*block);

  ASSERT_TRUE(
      tx1->request_outbox(owner(), {message({1}), message({2})}).has_value());
  auto refused = tx2->request_outbox(owner(), {message({3})});
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(tx2->conflict_reason_for(refused.error().code()),
            DbConflictCode::CapacityExceeded);
}

TEST_F(OutboxBlockTest, RollbackReturnsCapacity)
{
  constexpr uint32_t kBlockLimit = 4;
  auto block = open_block(kBlockLimit);

  ASSERT_TRUE(block->try_acquire_reference());
  auto tx1 = std::make_unique<InvokeTX>(*block);
  ASSERT_TRUE(block->try_acquire_reference());
  auto tx2 = std::make_unique<InvokeTX>(*block);

  std::vector<OutboxMessage> half(kBlockLimit / 2, message({1}));
  ASSERT_TRUE(tx1->request_outbox(owner(), half).has_value());

  int depth = tx1->create_savepoint();
  std::vector<OutboxMessage> all(kBlockLimit, message({1}));
  ASSERT_TRUE(tx1->request_outbox(owner(), all).has_value());

  // tx1 now holds the whole outbox.
  auto refused = tx2->request_outbox(owner(), {message({2})});
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), HogDbCode::kConflict);
  EXPECT_EQ(tx2->conflict_reason_for(HogDbCode::kConflict),
            DbConflictCode::CapacityExceeded);

  // Discard what tx1 did since the savepoint.
  tx1->rollback_to_savepoint(depth - 1);
  EXPECT_TRUE(tx2->request_outbox(owner(), {message({2})}).has_value());
}

TEST_F(OutboxBlockTest, OutboxChangeIsNeverExclusive)
{
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  auto block = open_block();

  ItemChange change(messages({message({4, 2})}));
  change.set_permanent_exclusive();
  X23_EXPECT_DEATH(std::ignore = block->get().lock(outbox_key(), change),
                   "CHECK");
}

} // namespace hogd
