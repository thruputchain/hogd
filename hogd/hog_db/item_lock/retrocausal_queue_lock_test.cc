// Storage-cost accounting of a retrocausal queue lock, driven through ItemLock
// the way BlockTX drives it.
//
// The invariant under test: over the commits one block makes to one item,
// the storage costs returned by ItemLock::commit_change sum to
//
//     price of the item the block leaves behind
//   - price of the item the block found (the snapshot)
//
// InvokeTX::commit refunds the item owner the difference between each
// transaction's reservation and what its commit returned, so any other sum
// creates or destroys native tokens. The sum must also not depend on which
// transaction commits first: validators replay a block's transactions in an
// order of their own, and one that books a different total computes a
// different balance, and so a different state hash, from the same block.
//
// The snapshot price enters that sum exactly once, on the commit that
// finalizes the lock, whatever that commit's delta holds. A retrocausal queue
// delta can leave the queue's contents untouched (an observation of an entry
// another transaction inserts, or a delta with nothing in it), and such a
// delta can be the first to commit. Issue #4977 is that case over a key that
// held a bytestring at block start.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <format>
#include <initializer_list>
#include <limits>
#include <map>
#include <numeric>
#include <ostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "retrocausal_queue.hh"
#include "types.hh"
#include "x23/x23.h"

namespace hogd {

namespace {

// Prices under this model, written out so that every expectation below is a
// literal that can be checked by hand:
//
//   bytestring of 3 bytes     12000 + 3 * 10 = 12030
//   nnint128                  12000
//   queue of n > 0 entries    12000 + 8 * n    (12008, 12016, 12024)
//   empty queue               0
constexpr StorageCostModel kCostModel = StorageCostModel(12000, 10, 8, 7, 1234);

constexpr BlockHeight kHeight = 2;

// Stands in for an amount when a lock refuses a change; no expectation in this
// file equals it.
constexpr int64_t kRefused = std::numeric_limits<int64_t>::min();

// gtest cannot print __int128, so amounts are compared as int64_t to keep
// failure output readable. Every amount in this file fits.
int64_t
narrow(int128_t amount)
{
  CHECK(amount >= std::numeric_limits<int64_t>::min() &&
        amount <= std::numeric_limits<int64_t>::max());
  return static_cast<int64_t>(amount);
}

RetrocausalQueueDelta
delta_with_inserts(std::initializer_list<uint8_t> tags)
{
  RetrocausalQueueDelta delta;
  for (uint8_t tag : tags) {
    delta.insert.added_entries.push_back(QueueEntry{tag});
  }
  return delta;
}

// A transaction that appends one single-byte entry per tag.
ItemChange
insert(std::initializer_list<uint8_t> tags)
{
  return ItemChange(RetrocausalQueueIt(delta_with_inserts(tags)));
}

// A transaction that only read entries other transactions of the block
// insert. A validator submits this shape for a transaction that read
// concurrent entries of a queue and did not end up modifying the key: what it
// wrote there was discarded with a failed child frame, or with its whole body
// when it reverted, faulted or ran out of gas
// (InvocationFrame::try_acquire_frame_locks,
// SystemCallHandler::commit_body_discarded). A proposer submits no
// observations at all (ProposalModeData::observations_to_validate), so it
// never commits this shape.
ItemChange
observe(std::initializer_list<uint8_t> tags)
{
  RetrocausalQueueDelta delta;
  for (uint8_t tag : tags) {
    delta.observed_concurrent_entries.push_back(QueueEntry{tag});
  }
  return ItemChange(RetrocausalQueueIt(std::move(delta)));
}

// A transaction that consumes entries other transactions of the block insert.
// [stored_blocks_drained] is how many stored blocks it consumed in full before
// that: none over a key that holds no queue, and every stored block otherwise,
// since a consumer reaches the current block's entries only once the stored
// ones are gone.
ItemChange
consume(uint64_t stored_blocks_drained, std::initializer_list<uint8_t> tags)
{
  RetrocausalQueueDelta delta;
  delta.consume.emplace();
  delta.consume->past_block_consume.max_fully_consumed_block_number =
      stored_blocks_drained;
  for (uint8_t tag : tags) {
    delta.consume->current_block_consumed.push_back(QueueEntry{tag});
  }
  return ItemChange(RetrocausalQueueIt(std::move(delta)));
}

// A queue delta that inserts, consumes and observes nothing.
ItemChange
empty_delta()
{
  return ItemChange(RetrocausalQueueIt(RetrocausalQueueDelta{}));
}

// Whether every transaction reserves before any commits, or each reserves
// only once its predecessor has committed. The second reaches the lock
// through ItemLock's finalized fast path.
enum class Admission { kUpFront, kJustInTime };

struct Booked {
  // What each transaction reserved and what its commit then returned, in
  // commit order.
  std::vector<int64_t> reserved;
  std::vector<int64_t> charged;

  bool operator==(const Booked &) const = default;
};

// Lets gtest print a Booked where an expectation on one fails.
std::ostream &
operator<<(std::ostream &os, const Booked &booked)
{
  return os << "reserved " << testing::PrintToString(booked.reserved)
            << ", charged " << testing::PrintToString(booked.charged);
}

} // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage)
class RetrocausalQueueLockTest : public testing::Test {
protected:
  void SetUp() override
  {
    auto dir = Directory::open_temporary();
    ASSERT_TRUE(dir.has_value());
    auto db = Database::open(dir->get_path(),
                             Database::estimate_heap_size(10_MiB), 0);
    ASSERT_TRUE(db.has_value());
    dao_ = HogDbDAO(RAMDB(std::move(*db)));
  }

  void seed_bytestring(size_t length)
  {
    std::vector<std::byte> value(length, std::byte{0x42});
    ASSERT_TRUE(dao_.write_bytes(key_, value).has_value());
  }

  void seed_nnint(int128_t value)
  {
    ASSERT_TRUE(dao_.write_nnint128(key_, value).has_value());
  }

  // A queue whose entries all sit in stored block 1, none consumed.
  void seed_queue(std::initializer_list<uint8_t> tags)
  {
    RetrocausalQueueBlock block{};
    block.block_number = 1;
    for (uint8_t tag : tags) {
      block.entries.push_back(QueueEntry{tag});
    }
    RetrocausalQueueMetadata metadata{};
    metadata.max_live_block_num = 1;
    metadata.live_entries = tags.size();
    ASSERT_TRUE(
        dao_.write_retrocausal_queue_metadata(key_, metadata).has_value());
    ASSERT_TRUE(dao_.write_retrocausal_queue_block(key_, block).has_value());
  }

  // What BlockTX hands a new ItemLock for key_: the price charged for the
  // item at block start, and its type.
  std::pair<int128_t, ItemLockCacheData> snapshot()
  {
    auto charged =
        dao_.get_charged_storage_cost_and_cache_data(key_, &kCostModel);
    if (!charged.has_value()) {
      EXPECT_EQ(charged.error(), HogDbError{HogDbCode::kNotFound});
      return {0, ItemLockCacheData::from_none()};
    }
    return *charged;
  }

  int64_t snapshot_price() { return narrow(snapshot().first); }

  LockContext context() { return {&dao_, kHeight, key_, &kCostModel}; }

  int64_t reserve(ItemLock &lock, const ItemChange &change)
  {
    auto reserved = lock.try_atomic_change_lock(nullptr, &change, context());
    if (!reserved.has_value()) {
      ADD_FAILURE() << "lock refused the change: "
                    << std::format("{}", reserved.error());
      return kRefused;
    }
    return narrow(*reserved);
  }

  int64_t commit(ItemLock &lock, const ItemChange &change)
  {
    auto charged = lock.commit_change(change, context());
    if (!charged.has_value()) {
      ADD_FAILURE() << "commit failed: " << std::format("{}", charged.error());
      return kRefused;
    }
    return narrow(*charged);
  }

  // Runs the changes, one transaction each, against a fresh lock on key_ and
  // commits them in the order given.
  Booked book(const std::vector<ItemChange> &in_commit_order,
              Admission admission)
  {
    ItemLock lock(snapshot());
    Booked booked;
    if (admission == Admission::kUpFront) {
      for (auto const &change : in_commit_order) {
        booked.reserved.push_back(reserve(lock, change));
      }
    }
    for (auto const &change : in_commit_order) {
      if (admission == Admission::kJustInTime) {
        booked.reserved.push_back(reserve(lock, change));
      }
      booked.charged.push_back(commit(lock, change));
    }
    return booked;
  }

  // Expects the same bookkeeping whether the transactions reserved up front
  // or one at a time.
  void expect_booked(const std::vector<ItemChange> &in_commit_order,
                     const Booked &expected)
  {
    EXPECT_EQ(book(in_commit_order, Admission::kUpFront), expected)
        << "every transaction reserved before the first commit";
    EXPECT_EQ(book(in_commit_order, Admission::kJustInTime), expected)
        << "each transaction reserved after its predecessor committed";
  }

  // Commits the given transactions in every order and expects the block's
  // total charge for key_ to be [expected_total] each time, and no commit to
  // return more than its transaction reserved (InvokeTX::commit CHECKs that).
  void expect_total_in_every_commit_order(const std::vector<ItemChange> &txs,
                                          int64_t expected_total)
  {
    std::vector<size_t> order(txs.size());
    std::ranges::iota(order, size_t{0});

    size_t runs = 0;
    size_t wrong_runs = 0;
    // Each wrong total with the first commit order that produced it.
    std::map<int64_t, std::string> wrong_totals;
    std::vector<std::string> over_reservation;
    do {
      std::vector<ItemChange> in_commit_order;
      std::string label = "commit order";
      for (size_t tx : order) {
        in_commit_order.push_back(txs[tx]);
        label += std::format(" {}", tx);
      }
      for (auto admission : {Admission::kUpFront, Admission::kJustInTime}) {
        Booked booked = book(in_commit_order, admission);
        ++runs;
        for (size_t i = 0; i < booked.charged.size(); ++i) {
          if (booked.charged[i] > booked.reserved[i]) {
            over_reservation.push_back(
                std::format("{}, position {}: charged {} of {} reserved", label,
                            i, booked.charged[i], booked.reserved[i]));
          }
        }
        int64_t total = std::accumulate(booked.charged.begin(),
                                        booked.charged.end(), int64_t{0});
        if (total != expected_total) {
          ++wrong_runs;
          wrong_totals.try_emplace(total, label);
        }
      }
    } while (std::ranges::next_permutation(order).found);

    EXPECT_EQ(runs, size_t{48});
    EXPECT_TRUE(wrong_totals.empty())
        << wrong_runs << " of " << runs << " runs did not charge "
        << expected_total << " in total. Totals seen instead, each with the "
        << "first order that produced it: "
        << testing::PrintToString(wrong_totals);
    EXPECT_TRUE(over_reservation.empty())
        << testing::PrintToString(over_reservation);
  }

  // Four transactions whose commits may arrive in any order: 0 only observes
  // entry a1, 1 consumes entry b2 (after draining [stored_blocks] stored
  // blocks), 2 inserts a1 and 3 inserts b2.
  static std::vector<ItemChange>
  observer_consumer_and_two_inserters(uint64_t stored_blocks)
  {
    return {observe({0xa1}), consume(stored_blocks, {0xb2}), insert({0xa1}),
            insert({0xb2})};
  }

  HogDbDAO dao_;
  ItemKey key_ = make_item_key(make_address(0x4977), 1);
};

// Issue #4977. The observer commits first and finalizes the lock: the
// bytestring (12030) is gone and the queue that replaces it is still empty
// (0). The insert then grows the empty queue to one entry (12008). Booking the
// snapshot price against the insert as well refunds the bytestring twice.
TEST_F(RetrocausalQueueLockTest, ObservationCommittedBeforeInsertOverBytestring)
{
  seed_bytestring(3);
  ASSERT_EQ(snapshot_price(), 12030);

  expect_booked({observe({0xa1}), insert({0xa1})},
                {.reserved = {0, 12008}, .charged = {-12030, 12008}});
}

// The same two transactions in the other order: the insert finalizes the lock
// and books the whole type change, 12008 - 12030.
TEST_F(RetrocausalQueueLockTest, InsertCommittedBeforeObservationOverBytestring)
{
  seed_bytestring(3);
  ASSERT_EQ(snapshot_price(), 12030);

  expect_booked({insert({0xa1}), observe({0xa1})},
                {.reserved = {12008, 0}, .charged = {-22, 0}});
}

// Each further observer changes nothing and must cost nothing. Refunding the
// snapshot on every one of them pays out 12030 per transaction.
TEST_F(RetrocausalQueueLockTest, OnlyTheFirstOfSeveralObservationsIsRefunded)
{
  seed_bytestring(3);
  ASSERT_EQ(snapshot_price(), 12030);

  expect_booked({observe({0xa1}), observe({0xa1}), observe({0xa1}),
                 insert({0xa1})},
                {.reserved = {0, 0, 0, 12008},
                 .charged = {-12030, 0, 0, 12008}});
}

// A delta with nothing in it leaves the same lock state behind as an
// observation does.
TEST_F(RetrocausalQueueLockTest, EmptyDeltaCommittedBeforeInsertOverBytestring)
{
  seed_bytestring(3);
  ASSERT_EQ(snapshot_price(), 12030);

  expect_booked({empty_delta(), insert({0xa1})},
                {.reserved = {0, 12008}, .charged = {-12030, 12008}});
}

// With no insert in the block at all: the first empty delta replaces the
// bytestring with an empty queue and is refunded its price; the rest find an
// empty queue and leave an empty queue.
TEST_F(RetrocausalQueueLockTest, OnlyTheFirstOfSeveralEmptyDeltasIsRefunded)
{
  seed_bytestring(3);
  ASSERT_EQ(snapshot_price(), 12030);

  expect_booked({empty_delta(), empty_delta(), empty_delta()},
                {.reserved = {0, 0, 0}, .charged = {-12030, 0, 0}});
}

// A consumer that commits before the transaction whose entry it consumes: the
// consumer finalizes the lock over a queue that is, for pricing, empty, and
// the insert then only fills the hole the consumer left.
TEST_F(RetrocausalQueueLockTest, ConsumeCommittedBeforeInsertOverBytestring)
{
  seed_bytestring(3);
  ASSERT_EQ(snapshot_price(), 12030);

  expect_booked({consume(0, {0xa1}), insert({0xa1})},
                {.reserved = {0, 12008}, .charged = {-12030, 0}});
}

// The one delta without contents that the executor sends on its own: a
// transaction that inserts an entry and consumes it again submits a consume
// that consumed nothing and no insert, because
// RetrocausalQueueItem::get_delta leaves self-consumed entries out. The lock
// keeps that consume, so the insert that follows is priced from the empty
// queue.
TEST_F(RetrocausalQueueLockTest,
       SelfConsumedInsertCommittedBeforeInsertOverBytestring)
{
  seed_bytestring(3);
  ASSERT_EQ(snapshot_price(), 12030);

  expect_booked({consume(0, {}), insert({0xa1})},
                {.reserved = {0, 12008}, .charged = {-12030, 12008}});
}

// The same as the first test over the other non-queue type a contract data
// key can hold: the observer is refunded the nnint (12000) and the insert
// pays for a one-entry queue (12008).
TEST_F(RetrocausalQueueLockTest, ObservationCommittedBeforeInsertOverNNInt)
{
  seed_nnint(7);
  ASSERT_EQ(snapshot_price(), 12000);

  expect_booked({observe({0xa1}), insert({0xa1})},
                {.reserved = {0, 12008}, .charged = {-12000, 12008}});
}

// Over a key that already holds a queue the observer finds two entries
// (12016) and leaves two entries, and the insert pays for the third
// (12024 - 12016).
TEST_F(RetrocausalQueueLockTest, ObservationCommittedBeforeInsertOverQueue)
{
  seed_queue({0x01, 0x02});
  ASSERT_EQ(snapshot_price(), 12016);

  expect_booked({observe({0xa1}), insert({0xa1})},
                {.reserved = {0, 12008}, .charged = {0, 8}});
}

TEST_F(RetrocausalQueueLockTest, ObservationCommittedBeforeInsertOverAbsentKey)
{
  ASSERT_EQ(snapshot_price(), 0);

  expect_booked({observe({0xa1}), insert({0xa1})},
                {.reserved = {0, 12008}, .charged = {0, 12008}});
}

// The next four tests commit the same four transactions in all 24 orders.
// Over a bytestring (12030), an nnint (12000) or an absent key they leave a
// one-entry queue (12008): two inserted, one consumed.
TEST_F(RetrocausalQueueLockTest, TotalChargeIgnoresCommitOrderOverBytestring)
{
  seed_bytestring(3);
  ASSERT_EQ(snapshot_price(), 12030);

  expect_total_in_every_commit_order(observer_consumer_and_two_inserters(0),
                                     -22);
}

TEST_F(RetrocausalQueueLockTest, TotalChargeIgnoresCommitOrderOverNNInt)
{
  seed_nnint(7);
  ASSERT_EQ(snapshot_price(), 12000);

  expect_total_in_every_commit_order(observer_consumer_and_two_inserters(0), 8);
}

TEST_F(RetrocausalQueueLockTest, TotalChargeIgnoresCommitOrderOverAbsentKey)
{
  ASSERT_EQ(snapshot_price(), 0);

  expect_total_in_every_commit_order(observer_consumer_and_two_inserters(0),
                                     12008);
}

// Over a two-entry queue (12016) the consumer drains the stored block first,
// so the block again leaves one entry (12008).
TEST_F(RetrocausalQueueLockTest, TotalChargeIgnoresCommitOrderOverQueue)
{
  seed_queue({0x01, 0x02});
  ASSERT_EQ(snapshot_price(), 12016);

  expect_total_in_every_commit_order(observer_consumer_and_two_inserters(1),
                                     -8);
}

// The lock can also be finalized by an exclusive commit: a transaction that
// deleted the bytestring and then turned the key into a queue holds the item
// exclusively until it commits. If the queue it leaves is empty, a later
// insert meets the same lock state as after an observation.
TEST_F(RetrocausalQueueLockTest, ExclusiveEmptyQueueCommittedBeforeInsert)
{
  seed_bytestring(3);
  ASSERT_EQ(snapshot_price(), 12030);
  ItemLock lock(snapshot());

  ItemChange deletion{Deletion{}};
  ASSERT_EQ(reserve(lock, deletion), 0);

  ItemChange emptied = empty_delta();
  ASSERT_TRUE(emptied.narrow(deletion).has_value());
  ASSERT_TRUE(emptied.is_exclusive());
  auto upgraded = lock.try_atomic_change_lock(&deletion, &emptied, context());
  ASSERT_TRUE(upgraded.has_value());
  EXPECT_EQ(narrow(*upgraded), 0);
  EXPECT_EQ(commit(lock, emptied), -12030);

  ItemChange inserted = insert({0xa1});
  EXPECT_EQ(reserve(lock, inserted), 12008);
  EXPECT_EQ(commit(lock, inserted), 12008);
}

// ItemLock::commit_change promises to return no more than
// try_atomic_change_lock reserved for the change, and InvokeTX::commit CHECKs
// that it did.
//
// A change that became exclusive by narrowing (here: an insert by a
// transaction that deleted the bytestring at the key in an earlier push)
// commits in two steps. Under the ItemLock's mutex it swaps the exclusive lock
// for a queue lock, admits itself and publishes kFinalized. Then, outside that
// mutex, it runs the queue lock's commit. From the moment kFinalized is
// published, other transactions can take the queue lock and commit, and the
// queue lock books the snapshot price against whichever commit reaches it
// first.
//
// The exclusive transaction reserved on the understanding that it is that
// first commit: the queue's price net of the bytestring it replaces,
// max(12008 - 12400, 0) = 0. If another transaction's commit gets in between
// the two steps, that one is booked the type change (12008 - 12400 = -392)
// and the exclusive one is charged for an entry added to a queue that already
// exists: 8, against a reservation of 0.
//
// Only a thread held up between the two steps opens that window, so the test
// can only try: it runs the two commits on two threads, over and over, until
// the second overtakes the first or it runs out of attempts or of time. A run
// that finds nothing proves nothing.
TEST_F(RetrocausalQueueLockTest, SharedCommitRacingAnExclusiveCommit)
{
  if (std::thread::hardware_concurrency() < 2) {
    GTEST_SKIP() << "needs two threads that run at the same time";
  }
  seed_bytestring(40);
  ASSERT_EQ(snapshot_price(), 12400);
  const auto block_start = snapshot();
  const ItemChange shared = insert({0xb2});

  // The other transaction: waits for each lock to be finalized, then takes it
  // and commits at once.
  std::atomic<ItemLock *> target{nullptr};
  std::atomic<bool> waiting{false};
  std::atomic<bool> stop{false};
  std::atomic<int64_t> shared_charged{0};
  std::thread other([&] {
    for (;;) {
      ItemLock *lock = nullptr;
      while ((lock = target.load(std::memory_order_acquire)) == nullptr) {
        if (stop.load(std::memory_order_acquire)) {
          return;
        }
      }
      waiting.store(true, std::memory_order_release);
      while (!lock->is_finalized()) {
      }
      auto reserved = lock->try_atomic_change_lock(nullptr, &shared, context());
      CHECK(reserved.has_value());
      auto charged = lock->commit_change(shared, context());
      CHECK(charged.has_value());
      shared_charged.store(narrow(*charged), std::memory_order_relaxed);
      waiting.store(false, std::memory_order_release);
      target.store(nullptr, std::memory_order_release);
    }
  });

  // Each attempt hands over between two spinning threads, which is slow on a
  // machine with every core busy, so the attempts are also bounded in time.
  const size_t attempts = 200'000;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  std::string overcharged;
  for (size_t i = 0; i < attempts && overcharged.empty() &&
                     std::chrono::steady_clock::now() < deadline;
       ++i) {
    ItemLock lock(block_start);
    ItemChange deletion{Deletion{}};
    CHECK(
        lock.try_atomic_change_lock(nullptr, &deletion, context()).has_value());
    ItemChange inserted = insert({0xa1});
    CHECK(inserted.narrow(deletion).has_value());
    CHECK(inserted.is_exclusive());
    auto reserved =
        lock.try_atomic_change_lock(&deletion, &inserted, context());
    CHECK(reserved.has_value());

    target.store(&lock, std::memory_order_release);
    while (!waiting.load(std::memory_order_acquire)) {
    }
    auto charged = lock.commit_change(inserted, context());
    CHECK(charged.has_value());
    while (target.load(std::memory_order_acquire) != nullptr) {
    }

    // Whoever commits first, the block pays for a queue of two entries in
    // place of the bytestring.
    CHECK_EQ(narrow(*charged) + shared_charged.load(), 12016 - 12400);
    if (*charged > *reserved) {
      overcharged = std::format(
          "attempt {}: the exclusive transaction reserved {} and its commit "
          "returned {}; the other transaction's commit returned {}",
          i, narrow(*reserved), narrow(*charged), shared_charged.load());
    }
  }
  stop.store(true, std::memory_order_release);
  other.join();

  EXPECT_TRUE(overcharged.empty()) << overcharged;
}

} // namespace hogd
