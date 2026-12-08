#include "hogd/hog_db/item_lock/outbox_lock.h"

#include <gtest/gtest.h>

#include <algorithm>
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
#include "hog_exec_constants.hh"
#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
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
#include "transaction.hh"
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

LockContext
make_context(Mode mode,
             std::optional<DbConflictCode> *conflict_reason = nullptr,
             uint32_t limit = kLimit)
{
  LockContext ctx(nullptr, kHeight, outbox_key(), &kCostModel);
  ctx.conflict_reason = conflict_reason;
  ctx.max_outbox_block_messages = limit;
  ctx.reserve_outbox_messages = mode == Mode::kProposing;
  return ctx;
}

TransactionHash
tx_hash(uint8_t tag)
{
  return sha256(OutboundMessagePayload{tag});
}

// A transaction tagged [tx] inserting [payloads].
OutboxIt
inserts(uint8_t tx, std::initializer_list<OutboundMessagePayload> payloads)
{
  return {tx_hash(tx), std::vector<OutboundMessagePayload>(payloads)};
}

// A transaction tagged [tx] inserting [n] one-byte messages.
OutboxIt
n_inserts(uint8_t tx, size_t n)
{
  return {tx_hash(tx),
          std::vector<OutboundMessagePayload>(n, OutboundMessagePayload{0x01})};
}

std::vector<OutboundMessagePayload>
n_payloads(size_t n)
{
  return std::vector<OutboundMessagePayload>(n, OutboundMessagePayload{0x01});
}

// (tx tag, nonce, payload) of each message, as committed_messages_in_trie_order
// gives them, with the tx hash mapped back to its tag.
struct Seen {
  TransactionHash tx_hash;
  uint32_t nonce;
  OutboundMessagePayload payload;
  bool operator==(Seen const &) const = default;
};

std::vector<Seen>
seen(OutboxLock const &lock)
{
  std::vector<Seen> out;
  for (auto const *m : lock.committed_messages_in_trie_order()) {
    EXPECT_EQ(m->sender, owner().get_raw());
    out.push_back({m->tx_hash, m->nonce, m->payload});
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

TEST(OutboxItTest, NarrowCommutesWithinOneTransaction)
{
  auto earlier = inserts(1, {{1}});
  auto later = inserts(1, {{1}, {2, 3}});
  auto narrowed = later.narrow(earlier);
  ASSERT_TRUE(narrowed.has_value());
  EXPECT_TRUE(*narrowed);

  ItemChange earlier_change(inserts(1, {{1}}));
  ItemChange later_change(inserts(1, {{1}, {2, 3}}));
  ASSERT_TRUE(later_change.narrow(earlier_change).has_value());
  EXPECT_FALSE(later_change.is_exclusive());
  EXPECT_TRUE(later_change.is_outbox());

  // Both changes must come from the same transaction.
  auto other_tx = inserts(2, {{1}});
  auto refused = other_tx.narrow(earlier);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), HogDbCode::kInvalidExecutorBehavior);
}

TEST(OutboxLockTest, HoldsAndReleasesWithoutStorageCost)
{
  OutboxLock lock;
  auto ctx = make_context(Mode::kProposing);

  auto a = inserts(1, {{1, 2}, {3}});
  auto b = inserts(2, {{4, 5, 6}});

  auto r = lock.try_atomic_change_lock(nullptr, &a, ctx);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, 0);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &b, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), 3U);

  // Grow a, then release it.
  auto a2 = inserts(1, {{1, 2}, {3}, {7}});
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

  auto most = n_inserts(1, kLimit - 1);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &most, ctx).has_value());

  auto two = n_inserts(2, 2);
  auto refused = lock.try_atomic_change_lock(nullptr, &two, ctx);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), HogDbCode::kConflict);
  EXPECT_EQ(reason, DbConflictCode::CapacityExceeded);
  // A refusal changes nothing.
  EXPECT_EQ(lock.held_message_count(), kLimit - 1);

  auto one = n_inserts(3, 1);
  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &one, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), kLimit);

  // Growing a held change past the limit is refused too.
  auto one_more = n_inserts(3, 2);
  EXPECT_FALSE(lock.try_atomic_change_lock(&one, &one_more, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), kLimit);

  // Shrinking is always admitted.
  auto none = n_inserts(1, 0);
  EXPECT_TRUE(lock.try_atomic_change_lock(&most, &none, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), 1U);
}

TEST(OutboxLockTest, ValidatorRefusesNothingAtLock)
{
  OutboxLock lock;
  auto ctx = make_context(Mode::kValidating);

  auto over = n_inserts(1, kLimit + 1);
  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &over, ctx).has_value());
  auto more = n_inserts(2, 3);
  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &more, ctx).has_value());
  EXPECT_EQ(lock.held_message_count(), kLimit + 4);
}

TEST(OutboxLockTest, ZeroLimitAdmitsNoMessageWhenProposing)
{
  OutboxLock lock;
  std::optional<DbConflictCode> reason;
  auto ctx = make_context(Mode::kProposing, &reason, /*limit=*/0);

  auto one = n_inserts(1, 1);
  EXPECT_FALSE(lock.try_atomic_change_lock(nullptr, &one, ctx).has_value());
  EXPECT_EQ(reason, DbConflictCode::CapacityExceeded);
  auto none = n_inserts(1, 0);
  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &none, ctx).has_value());
}

TEST(OutboxLockTest, ShrinkNeverChecksTheLimit)
{
  OutboxLock lock;
  auto ctx = make_context(Mode::kProposing);
  auto a = n_inserts(1, 3);
  auto b = n_inserts(2, 2);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &a, ctx).has_value());
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &b, ctx).has_value());

  // BlockTX::unlock carries no limit: a release still succeeds while other
  // transactions hold messages.
  auto no_limit = make_context(Mode::kProposing, nullptr, /*limit=*/0);
  EXPECT_TRUE(lock.try_atomic_change_lock(&b, nullptr, no_limit).has_value());
  auto smaller = n_inserts(1, 1);
  EXPECT_TRUE(lock.try_atomic_change_lock(&a, &smaller, no_limit).has_value());
  EXPECT_EQ(lock.held_message_count(), 1U);
}

TEST(OutboxLockTest, CommittedMessagesAreNumberedInTrieOrder)
{
  auto ctx = make_context(Mode::kProposing);
  auto make_txs = [] {
    return std::vector<OutboxIt>{
        inserts(1, {{3}, {1, 1}}),
        inserts(2, {{2}}),
        inserts(3, {{9}, {8}, {7}}),
    };
  };

  std::vector<Seen> expected;
  for (auto &tx : make_txs()) {
    uint32_t nonce = 0;
    for (auto const &payload : tx.payloads()) {
      expected.push_back({tx.tx_hash(), nonce++, payload});
    }
  }
  std::ranges::sort(expected, [](Seen const &a, Seen const &b) {
    return std::tie(a.tx_hash, a.nonce) < std::tie(b.tx_hash, b.nonce);
  });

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
    EXPECT_EQ(seen(lock), expected);
    EXPECT_EQ(lock.committed_message_count(), 6U);
  }
}

TEST(OutboxItemLockTest, ConcurrentInsertersCommitWithoutCost)
{
  ItemLock lock(0);
  auto ctx = make_context(Mode::kProposing);

  ItemChange a(inserts(1, {{0xa}}));
  ItemChange b(inserts(2, {{0xb}, {0xb, 0xb}}));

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

  ItemChange first(n_inserts(1, kLimit));
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &first, ctx).has_value());
  ASSERT_TRUE(lock.commit_change(std::move(first), ctx).has_value());
  ASSERT_TRUE(lock.is_finalized());

  ItemChange second(n_inserts(2, 1));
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
    return std::make_unique<PerThreadARC<BlockTX>>(
        *dao_, kCostModel, background_commit_worker_, kHeight, mode,
        static_cast<uint32_t>(kMaxSavepointDepth), max_outbox_block_messages);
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

  ASSERT_TRUE(tx1->request_outbox(owner(), tx_hash(1), {{1}}).has_value());
  // A later request carries every payload the transaction inserts.
  ASSERT_TRUE(tx1->request_outbox(owner(), tx_hash(1), {{1}, {2}}).has_value());
  ASSERT_TRUE(tx2->request_outbox(owner(), tx_hash(2), {{3}}).has_value());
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

  ASSERT_TRUE(tx1->request_outbox(owner(), tx_hash(1), {{1}, {2}}).has_value());
  auto refused = tx2->request_outbox(owner(), tx_hash(2), {{3}});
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
  ASSERT_TRUE(tx1->request_outbox(owner(), tx_hash(1), {{1}, {2}}).has_value());
  ASSERT_TRUE(tx2->request_outbox(owner(), tx_hash(2), {{3}}).has_value());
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

  ASSERT_TRUE(tx1->request_outbox(owner(), tx_hash(1), {{1}, {2}}).has_value());
  ASSERT_TRUE(tx2->request_outbox(owner(), tx_hash(2), {{3}}).has_value());
  ASSERT_TRUE(tx1->sync_balance_locks().has_value());
  ASSERT_TRUE(tx2->sync_balance_locks().has_value());
  ASSERT_TRUE(tx2->commit().has_value());
  ASSERT_TRUE(tx1->commit().has_value());

  EXPECT_TRUE(block->get().close(hash_at_start).has_value());
}

TEST_F(OutboxBlockTest, SameTransactionTwiceIsInvalidAtClose)
{
  const StorageLongHash hash_at_start = dao_->compute_full_db_hash();
  auto block = open_block(kValidation);
  auto tx1 = open_tx(*block);
  auto tx2 = open_tx(*block);

  ASSERT_TRUE(tx1->request_outbox(owner(), tx_hash(1), {{1}}).has_value());
  ASSERT_TRUE(tx2->request_outbox(owner(), tx_hash(1), {{2}}).has_value());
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

  ASSERT_TRUE(
      tx1->request_outbox(owner(), tx_hash(1), n_payloads(kBlockLimit / 2))
          .has_value());

  int depth = tx1->create_savepoint();
  ASSERT_TRUE(tx1->request_outbox(owner(), tx_hash(1), n_payloads(kBlockLimit))
                  .has_value());

  // tx1 now holds the whole outbox.
  auto refused = tx2->request_outbox(owner(), tx_hash(2), {{2}});
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), HogDbCode::kConflict);
  EXPECT_EQ(tx2->conflict_reason_for(HogDbCode::kConflict),
            DbConflictCode::CapacityExceeded);

  // Discard what tx1 did since the savepoint.
  tx1->rollback_to_savepoint(depth - 1);
  EXPECT_TRUE(tx2->request_outbox(owner(), tx_hash(2), {{2}}).has_value());
}

TEST_F(OutboxBlockTest, PayloadsAreBoundedByTheProtocolMax)
{
  auto block = open_block(kProposal);
  auto tx = open_tx(*block);

  OutboundMessagePayload longest;
  longest.resize(kMaxOutboundMessageLen);
  EXPECT_TRUE(tx->request_outbox(owner(), tx_hash(1), {longest}).has_value());

  // The payload type itself refuses anything longer.
  OutboundMessagePayload too_long;
  EXPECT_ANY_THROW(too_long.resize(kMaxOutboundMessageLen + 1));
}

TEST_F(OutboxBlockTest, OutboxChangeIsNeverExclusive)
{
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  auto block = open_block(kProposal);

  ItemChange change(inserts(1, {{4, 2}}));
  change.set_permanent_exclusive();
  X23_EXPECT_DEATH(std::ignore = block->get().lock(outbox_key(), change),
                   "CHECK");
}

} // namespace hogd
