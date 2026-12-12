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
#include "hogd/hog_db/item_lock/pointer_lock.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "outbound_queue.hh"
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

enum class Mode : uint8_t { kProposing, kValidating };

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
make_context(Mode mode,
             std::optional<DbConflictCode> *conflict_reason = nullptr,
             NetworkConfigParams const &params = limit_params())
{
  LockContext ctx(nullptr, kHeight, outbox_key(), &kCostModel);
  ctx.conflict_reason = conflict_reason;
  ctx.params = &params;
  ctx.mode = mode == Mode::kProposing
                 ? BlockExecutionMode::kBlockExecutionModeProposal
                 : BlockExecutionMode::kBlockExecutionModeValidation;
  return ctx;
}

// The message id whose bytes are all [tag].
OutboundMessageId
id(uint8_t tag)
{
  OutboundMessageId out;
  out.fill(tag);
  return out;
}

std::vector<OutboundMessageId>
ids(std::initializer_list<uint8_t> tags)
{
  std::vector<OutboundMessageId> out;
  for (uint8_t tag : tags) {
    out.push_back(id(tag));
  }
  return out;
}

// A transaction inserting the ids tagged [tags].
OutboxIt
inserts(std::initializer_list<uint8_t> tags)
{
  return OutboxIt(ids(tags));
}

std::vector<OutboundMessageId>
n_ids(size_t n)
{
  return std::vector<OutboundMessageId>(n, id(0x01));
}

// A transaction inserting [n] messages, all with the same id.
OutboxIt
n_inserts(size_t n)
{
  return OutboxIt(n_ids(n));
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
  auto narrowed = OutboxIt::narrow(inserts({1}));
  ASSERT_TRUE(narrowed.has_value());
  EXPECT_TRUE(*narrowed);

  ItemChange earlier_change(inserts({1}));
  ItemChange later_change(inserts({1, 2, 2}));
  ASSERT_TRUE(later_change.narrow(earlier_change).has_value());
  EXPECT_FALSE(later_change.is_exclusive());
  EXPECT_TRUE(later_change.is_outbox());
}

TEST(OutboxLockTest, HoldsAndReleasesWithoutStorageCost)
{
  OutboxLock lock;
  auto ctx = make_context(Mode::kProposing);

  auto a = inserts({1, 2});
  auto b = inserts({4});

  auto r = lock.try_atomic_change_lock(nullptr, &a, ctx);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, 0);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &b, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), 3U);

  // Grow a, then release it.
  auto a2 = inserts({1, 2, 7});
  ASSERT_TRUE(lock.try_atomic_change_lock(&a, &a2, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), 4U);
  ASSERT_TRUE(lock.try_atomic_change_lock(&a2, nullptr, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), 1U);
}

TEST(OutboxLockTest, ProposerIsRefusedPastTheBlockLimit)
{
  OutboxLock lock;
  std::optional<DbConflictCode> reason;
  auto ctx = make_context(Mode::kProposing, &reason);

  auto most = n_inserts(kLimit - 1);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &most, ctx).has_value());

  auto two = n_inserts(2);
  auto refused = lock.try_atomic_change_lock(nullptr, &two, ctx);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), HogDbCode::kConflict);
  EXPECT_EQ(reason, DbConflictCode::CapacityExceeded);
  // A refusal changes nothing.
  EXPECT_EQ(lock.held_message_count(), kLimit - 1);

  auto one = n_inserts(1);
  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &one, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), kLimit);

  // Growing a held change past the limit is refused too.
  auto one_more = n_inserts(2);
  EXPECT_FALSE(lock.try_atomic_change_lock(&one, &one_more, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), kLimit);

  // Shrinking is always admitted.
  auto none = n_inserts(0);
  EXPECT_TRUE(lock.try_atomic_change_lock(&most, &none, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), 1U);
}

TEST(OutboxLockTest, ValidatorRefusesNothingAtLock)
{
  OutboxLock lock;
  auto ctx = make_context(Mode::kValidating);

  auto over = n_inserts(kLimit + 1);
  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &over, ctx).has_value());
  auto more = n_inserts(3);
  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &more, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), kLimit + 4);
}

TEST(OutboxLockTest, ZeroLimitAdmitsNoMessageWhenProposing)
{
  OutboxLock lock;
  std::optional<DbConflictCode> reason;
  auto ctx = make_context(Mode::kProposing, &reason, zero_limit_params());

  auto one = n_inserts(1);
  EXPECT_FALSE(lock.try_atomic_change_lock(nullptr, &one, ctx).has_value());
  EXPECT_EQ(reason, DbConflictCode::CapacityExceeded);
  auto none = n_inserts(0);
  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &none, ctx).has_value());
}

TEST(OutboxLockTest, ShrinkNeverChecksTheLimit)
{
  OutboxLock lock;
  auto ctx = make_context(Mode::kProposing);
  auto a = n_inserts(3);
  auto b = n_inserts(2);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &a, ctx).has_value());
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &b, ctx).has_value());

  // A shrink passes even where the limit is below what the outbox holds.
  auto no_limit = make_context(Mode::kProposing, nullptr, zero_limit_params());
  EXPECT_TRUE(lock.try_atomic_change_lock(&b, nullptr, no_limit).has_value());
  auto smaller = n_inserts(1);
  EXPECT_TRUE(lock.try_atomic_change_lock(&a, &smaller, no_limit).has_value());
  EXPECT_EQ(lock.held_message_count(), 1U);
}

TEST(OutboxLockTest, CommittedIdsSortWhateverTheCommitOrder)
{
  auto ctx = make_context(Mode::kProposing);
  auto make_txs = [] {
    return std::vector<OutboxIt>{
        inserts({3, 1}),
        inserts({2}),
        inserts({9, 3, 1, 1}),
    };
  };

  // Sorted by id whatever order the transactions commit in, and each insert
  // of a repeated id is its own message.
  const auto expected = ids({1, 1, 1, 2, 3, 3, 9});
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
    EXPECT_EQ(lock.sorted_committed_message_ids(), expected);
    EXPECT_EQ(lock.committed_message_count(), expected.size());
  }
}

TEST(OutboxItemLockTest, ConcurrentInsertersCommitWithoutCost)
{
  ItemLock lock(0);
  auto ctx = make_context(Mode::kProposing);

  ItemChange a(inserts({0xa}));
  ItemChange b(inserts({0xb, 0xb}));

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
  EXPECT_EQ(outbox->get()->committed_message_count(), 3U);
}

TEST(OutboxItemLockTest, ProposerLimitHoldsAfterFinalize)
{
  ItemLock lock(0);
  std::optional<DbConflictCode> reason;
  auto ctx = make_context(Mode::kProposing, &reason);

  ItemChange first(n_inserts(kLimit));
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &first, ctx).has_value());
  ASSERT_TRUE(lock.commit_change(std::move(first), ctx).has_value());
  ASSERT_TRUE(lock.is_finalized());

  ItemChange second(n_inserts(1));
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

  ASSERT_TRUE(tx1->request_outbox(owner(), ids({1})).has_value());
  // A later request carries every id the transaction inserts.
  ASSERT_TRUE(tx1->request_outbox(owner(), ids({1, 2})).has_value());
  ASSERT_TRUE(tx2->request_outbox(owner(), ids({3})).has_value());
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

  ASSERT_TRUE(tx1->request_outbox(owner(), ids({1, 2})).has_value());
  auto refused = tx2->request_outbox(owner(), ids({3}));
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(tx2->conflict_reason_for(refused.error().code()),
            DbConflictCode::CapacityExceeded);
}

TEST_F(OutboxBlockTest, ValidatorRejectsBlockOverTheLimitAtClose)
{
  const StorageLongHash hash_at_start = dao_->compute_full_db_hash();
  auto block = open_block(kValidation, /*max_outbox_block_messages=*/2);
  auto tx1 = open_tx(*block);
  auto tx2 = open_tx(*block);

  // Neither lock is refused: a validator does not reserve.
  ASSERT_TRUE(tx1->request_outbox(owner(), ids({1, 2})).has_value());
  ASSERT_TRUE(tx2->request_outbox(owner(), ids({3})).has_value());
  ASSERT_TRUE(tx1->sync_balance_locks().has_value());
  ASSERT_TRUE(tx2->sync_balance_locks().has_value());
  ASSERT_TRUE(tx1->commit().has_value());
  ASSERT_TRUE(tx2->commit().has_value());

  auto closed = block->get().close(hash_at_start);
  ASSERT_FALSE(closed.has_value());
  EXPECT_EQ(closed.error().code(), HogDbCode::kInvalidExecutorBehavior);
}

TEST_F(OutboxBlockTest, ValidatorAcceptsBlockAtTheLimit)
{
  const StorageLongHash hash_at_start = dao_->compute_full_db_hash();
  auto block = open_block(kValidation, /*max_outbox_block_messages=*/3);
  auto tx1 = open_tx(*block);
  auto tx2 = open_tx(*block);

  ASSERT_TRUE(tx1->request_outbox(owner(), ids({1, 2})).has_value());
  ASSERT_TRUE(tx2->request_outbox(owner(), ids({3})).has_value());
  ASSERT_TRUE(tx1->sync_balance_locks().has_value());
  ASSERT_TRUE(tx2->sync_balance_locks().has_value());
  ASSERT_TRUE(tx2->commit().has_value());
  ASSERT_TRUE(tx1->commit().has_value());

  EXPECT_TRUE(block->get().close(hash_at_start).has_value());
}

TEST_F(OutboxBlockTest, RepeatedIdsAreSeparateMessages)
{
  const StorageLongHash hash_at_start = dao_->compute_full_db_hash();
  auto block = open_block(kValidation, /*max_outbox_block_messages=*/3);
  auto tx1 = open_tx(*block);
  auto tx2 = open_tx(*block);

  ASSERT_TRUE(tx1->request_outbox(owner(), ids({1, 1})).has_value());
  ASSERT_TRUE(tx2->request_outbox(owner(), ids({1})).has_value());
  ASSERT_TRUE(tx1->sync_balance_locks().has_value());
  ASSERT_TRUE(tx2->sync_balance_locks().has_value());
  ASSERT_TRUE(tx1->commit().has_value());
  ASSERT_TRUE(tx2->commit().has_value());

  EXPECT_TRUE(block->get().close(hash_at_start).has_value());
}

TEST_F(OutboxBlockTest, RepeatedIdsCountTowardTheLimit)
{
  const StorageLongHash hash_at_start = dao_->compute_full_db_hash();
  auto block = open_block(kValidation, /*max_outbox_block_messages=*/2);
  auto tx1 = open_tx(*block);
  auto tx2 = open_tx(*block);

  ASSERT_TRUE(tx1->request_outbox(owner(), ids({1, 1})).has_value());
  ASSERT_TRUE(tx2->request_outbox(owner(), ids({1})).has_value());
  ASSERT_TRUE(tx1->sync_balance_locks().has_value());
  ASSERT_TRUE(tx2->sync_balance_locks().has_value());
  ASSERT_TRUE(tx1->commit().has_value());
  ASSERT_TRUE(tx2->commit().has_value());

  auto closed = block->get().close(hash_at_start);
  ASSERT_FALSE(closed.has_value());
  EXPECT_EQ(closed.error().code(), HogDbCode::kInvalidExecutorBehavior);
}

TEST_F(OutboxBlockTest, RollbackReturnsCapacity)
{
  constexpr uint32_t kBlockLimit = 4;
  auto block = open_block(kProposal, kBlockLimit);
  auto tx1 = open_tx(*block);
  auto tx2 = open_tx(*block);

  ASSERT_TRUE(tx1->request_outbox(owner(), n_ids(kBlockLimit / 2)).has_value());

  int depth = tx1->create_savepoint();
  ASSERT_TRUE(tx1->request_outbox(owner(), n_ids(kBlockLimit)).has_value());

  // tx1 now holds the whole outbox.
  auto refused = tx2->request_outbox(owner(), ids({2}));
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), HogDbCode::kConflict);
  EXPECT_EQ(tx2->conflict_reason_for(HogDbCode::kConflict),
            DbConflictCode::CapacityExceeded);

  // Discard what tx1 did since the savepoint.
  tx1->rollback_to_savepoint(depth - 1);
  EXPECT_TRUE(tx2->request_outbox(owner(), ids({2})).has_value());
}

TEST(OutboxItTest, OutboxChangeIsNeverExclusive)
{
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  X23_EXPECT_DEATH(
      {
        ItemChange change(inserts({4, 2}));
        change.set_permanent_exclusive();
      },
      "CHECK");
  // Narrowing against another change type would make it exclusive.
  X23_EXPECT_DEATH(
      {
        ItemChange change(inserts({4, 2}));
        std::ignore = change.narrow(ItemChange(Deletion{}));
      },
      "CHECK");
}

} // namespace hogd
