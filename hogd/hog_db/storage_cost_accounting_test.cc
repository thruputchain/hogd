// Storage-cost accounting of whole blocks, driven through InvokeTX and BlockTX
// the way the RPC layer drives them.
//
// Every transaction reaches the database as two steps: its requests, which
// take its locks and reserve its storage cost, and its commit. The nodes that
// execute one block do not take those steps in one order: a validator
// replaying a proposal can commit a transaction before another transaction
// that the proposer committed ahead of it. Whatever the order, the block has
// to leave every node with the same state, and it must neither create nor
// destroy native tokens: what the block adds to the price locked in an owner's
// stored items comes out of that owner's balance, and what it removes goes
// back in. BlockTX treats a proposer's block and a validator's alike, so the
// blocks here are opened the way a validator opens them.
//
// Each test below describes one block: the item its owner holds at block
// start and the transactions that touch that item. The block is replayed on a
// fresh database once per interleaving of the transactions' lock and commit
// steps, and every replay must
//
//   - leave the owner with the balance and the locked storage price that the
//     test derives by hand,
//   - produce the same state hash as every other replay, and
//   - satisfy the DAO's own native-token conservation invariant (which only
//     observes anything in debug builds).
//
// Issue #4977 broke all three for a retrocausal queue that replaces a
// bytestring or an nnint128 within the block: each commit of a queue delta
// that neither inserts nor consumes refunded the replaced item's price again.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <format>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "contract.hh"
#include "hog_exec_constants.hh"
#include "hogd/base/cleanup.h"
#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/db_shard_routing/shard_routing.h"
#include "hogd/hog_db/auth_change_subscription_manager.h"
#include "hogd/hog_db/background_commit_worker.h"
#include "hogd/hog_db/block_tx.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/invoke_tx.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "retrocausal_queue.hh"
#include "rpc_types.hh"
#include "storage_item.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/vec.h"
#include "x23/x23.h"

namespace hogd {

namespace {

// Prices under this model, written out so that every expectation below is a
// literal that can be checked by hand:
//
//   bytestring of n bytes        12000 + 10 * n   (1: 12010, 3: 12030,
//                                                  40: 12400)
//   nnint128                     12000
//   queue of n > 0 entries       12000 + 8 * n    (12008, 12016, 12024)
//   empty queue                  0
//   replay cache of n nonces     12000 + 7 * n    (12007, 12014)
//   deployment of n code bytes   12000 + n        (15: 12015)
constexpr StorageCostModel kCostModel = StorageCostModel(12000, 10, 8, 7, 1234);

// The model of the HogDbTest fixture, under which issue #4977 reports its
// balances: as above, except that queue entries are free.
constexpr StorageCostModel kIssueCostModel =
    StorageCostModel(12000, 10, 0, 7, 0);

constexpr BlockHeight kHeight = 2;
constexpr int64_t kBalanceAtStart = 10'000'000;
constexpr StorageDeltaFlagSet kNoFlags =
    std::to_underlying(StorageDeltaFlags::None);

// Every item in this file belongs to one address, so that its balance is the
// only one a block can move.
Address
owner()
{
  return make_address(0x4977);
}

// The contract data key the blocks in this file contend for.
ItemKey
item_key()
{
  return make_item_key(owner(), 1);
}

// gtest cannot print __int128, so amounts are compared as int64_t to keep
// failure output readable. Every amount in this file fits.
int64_t
narrow(int128_t amount)
{
  CHECK(amount >= std::numeric_limits<int64_t>::min() &&
        amount <= std::numeric_limits<int64_t>::max());
  return static_cast<int64_t>(amount);
}

// Writes the item the owner holds at block start.
using Seed = std::function<HogDbStatus<void>(HogDbDAO &)>;

Seed
absent_key()
{
  return [](HogDbDAO & /*dao*/) -> HogDbStatus<void> { return {}; };
}

Seed
bytestring(size_t length)
{
  return [length](HogDbDAO &dao) {
    std::vector<std::byte> value(length, std::byte{0x42});
    return dao.write_bytes(item_key(), value);
  };
}

Seed
nnint(int128_t value)
{
  return
      [value](HogDbDAO &dao) { return dao.write_nnint128(item_key(), value); };
}

// A queue whose entries all sit in stored block 1, none consumed.
Seed
queue(std::initializer_list<uint8_t> tags)
{
  return
      [tags = std::vector<uint8_t>(tags)](HogDbDAO &dao) -> HogDbStatus<void> {
        RetrocausalQueueBlock block{};
        block.block_number = 1;
        for (uint8_t tag : tags) {
          block.entries.push_back(QueueEntry{tag});
        }
        RetrocausalQueueMetadata metadata{};
        metadata.max_live_block_num = 1;
        metadata.live_entries = tags.size();
        if (auto r = dao.write_retrocausal_queue_metadata(item_key(), metadata);
            !r) {
          return r;
        }
        return dao.write_retrocausal_queue_block(item_key(), block);
      };
}

// A replay cache whose only nonces expired at height 1: the first block above
// that height to add a nonce also drops them.
Seed
replay_cache_expired_at_height_1(std::initializer_list<uint64_t> nonces)
{
  return [nonces = std::vector<uint64_t>(nonces)](
             HogDbDAO &dao) -> HogDbStatus<void> {
    ReplayCacheData data{};
    for (uint64_t nonce : nonces) {
      data.nonces.push_back(nonce);
    }
    ReplayCacheMetadata metadata{};
    metadata.size = static_cast<int64_t>(nonces.size());
    metadata.heights.push_back(ReplayCacheHeightCount{
        .height = 1, .nonce_count = static_cast<uint32_t>(nonces.size())});
    if (auto r = dao.write_address_replay_cache_meta(owner(), metadata); !r) {
      return r;
    }
    return dao.write_address_replay_cache_data(owner(), 1, data);
  };
}

// The requests one transaction makes before it commits.
using Requests = std::function<HogDbStatus<void>(InvokeTX &)>;

Requests
queue_delta(RetrocausalQueueDelta delta)
{
  return [delta = std::move(delta)](InvokeTX &tx) {
    return tx.request_retrocausal_queue(item_key(),
                                        RetrocausalQueueDelta(delta), kNoFlags);
  };
}

// Appends one single-byte entry per tag.
Requests
insert(std::initializer_list<uint8_t> tags)
{
  RetrocausalQueueDelta delta;
  for (uint8_t tag : tags) {
    delta.insert.added_entries.push_back(QueueEntry{tag});
  }
  return queue_delta(std::move(delta));
}

// Only reads entries that other transactions of the block insert. A validator
// submits this shape for a transaction that read concurrent entries of a queue
// and did not end up modifying the key: what it wrote there was discarded
// with a failed child frame, or with its whole body when it reverted, faulted
// or ran out of gas (InvocationFrame::try_acquire_frame_locks,
// SystemCallHandler::commit_body_discarded). A proposer submits no
// observations at all (ProposalModeData::observations_to_validate), so it
// never commits this shape.
Requests
observe(std::initializer_list<uint8_t> tags)
{
  RetrocausalQueueDelta delta;
  for (uint8_t tag : tags) {
    delta.observed_concurrent_entries.push_back(QueueEntry{tag});
  }
  return queue_delta(std::move(delta));
}

// Consumes entries that other transactions of the block insert, after
// consuming [stored_blocks_drained] stored blocks in full: none over a key
// that holds no queue, and every stored block otherwise, since a consumer
// reaches the current block's entries only once the stored ones are gone.
Requests
consume(uint64_t stored_blocks_drained, std::initializer_list<uint8_t> tags)
{
  RetrocausalQueueDelta delta;
  delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
  delta.consume.delta()->past_block_consume.max_fully_consumed_block_number =
      stored_blocks_drained;
  for (uint8_t tag : tags) {
    delta.consume.delta()->current_block_consumed.push_back(QueueEntry{tag});
  }
  return queue_delta(std::move(delta));
}

// A queue delta that inserts, consumes and observes nothing.
Requests
empty_queue_delta()
{
  return queue_delta(RetrocausalQueueDelta{});
}

// The requests of [first] followed by those of [second], as one transaction.
Requests
then(Requests first, Requests second)
{
  return [first = std::move(first), second = std::move(second)](InvokeTX &tx) {
    if (auto r = first(tx); !r) {
      return r;
    }
    return second(tx);
  };
}

Requests
write_bytes(size_t length)
{
  return [length](InvokeTX &tx) {
    std::vector<std::byte> value(length, std::byte{0x17});
    return tx.request_bytes(item_key(), value, kNoFlags);
  };
}

Requests
add_to_nnint(int128_t delta)
{
  return [delta](InvokeTX &tx) {
    return tx.request_nnint128(item_key(), delta, kNoFlags);
  };
}

Requests
erase()
{
  return [](InvokeTX &tx) { return tx.request_deletion(item_key(), kNoFlags); };
}

Requests
consume_uniquifier(uint64_t nonce)
{
  return [nonce](InvokeTX &tx) {
    return tx.request_consume_uniquifier(owner(),
                                         Uniquifier(kHeight + 3, nonce),
                                         kNoFlags);
  };
}

Requests
deploy_15_byte_contract()
{
  return [](InvokeTX &tx) {
    return tx.request_deploy_contract(
        owner(),
        DeployedContractHash{.hash = sha256(std::as_bytes(std::span("deploy"))),
                             .contract_size = 15,
                             .contract_type = ContractType::kRv32},
        kNoFlags);
  };
}

struct Block {
  Seed at_start;
  std::vector<Requests> txs;
  StorageCostModel cost_model = kCostModel;
};

// One entry per step: a transaction takes its locks where its index first
// appears and commits where it appears again.
using Schedule = std::vector<size_t>;

// Every interleaving of the lock and commit steps of [tx_count] transactions.
// The first is "lock 0, commit 0, lock 1, commit 1, ...".
std::vector<Schedule>
every_schedule(size_t tx_count)
{
  Schedule steps;
  for (size_t tx = 0; tx < tx_count; ++tx) {
    steps.push_back(tx);
    steps.push_back(tx);
  }
  std::vector<Schedule> schedules;
  do {
    schedules.push_back(steps);
  } while (std::ranges::next_permutation(steps).found);
  return schedules;
}

std::string
describe(const Schedule &schedule)
{
  std::vector<bool> locked(schedule.size(), false);
  std::string description;
  for (size_t tx : schedule) {
    description += std::format("{}{} {}", description.empty() ? "" : ", ",
                               locked[tx] ? "commit" : "lock", tx);
    locked[tx] = true;
  }
  return description;
}

struct End {
  int64_t owner_balance;
  // The price locked in everything the owner has in storage.
  int64_t owner_storage;

  bool operator==(const End &) const = default;
};

std::string
describe(const End &end)
{
  return std::format("balance {}, storage {}", end.owner_balance,
                     end.owner_storage);
}

struct Replayed {
  End end{};
  // A digest of the state hash, short enough to print.
  std::string state_hash;
  bool hash_matches_full_rehash = false;
  bool conservation_invariant_held = false;
};

// The price charged for everything the owner can have in storage in this
// file: the contract data item, a replay cache and a deployment.
HogDbStatus<int128_t>
owner_storage(HogDbDAO &dao, const StorageCostModel &cost_model)
{
  int128_t total = 0;
  for (auto const &key : {item_key(), make_replay_cache_item_key(owner()),
                          make_address_metadata_item_key(owner())}) {
    auto charged =
        dao.get_charged_storage_cost_and_cache_data(key, &cost_model);
    if (charged.has_value()) {
      total += charged->first;
    }
    else if (charged.error() != HogDbError{HogDbCode::kNotFound}) {
      return charged.error();
    }
  }
  return total;
}

} // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage)
class StorageCostAccountingTest : public testing::Test {
protected:
  // Replays [block] on a fresh database, taking its transactions' steps in the
  // order [schedule] gives.
  void replay(const Block &block, const Schedule &schedule, Replayed *replayed,
              int64_t *storage_at_start)
  {
    auto dir = Directory::open_temporary();
    ASSERT_TRUE(dir.has_value());
    // Declared before the database, so that it runs once the database has
    // closed its files.
    Defer remove_dir([path = dir->get_path()] {
      std::error_code ignored;
      std::filesystem::remove_all(path, ignored);
    });
    auto db = Database::open(dir->get_path(),
                             Database::estimate_heap_size(10_MiB), 0);
    ASSERT_TRUE(db.has_value());
    HogDbDAO dao(RAMDB(std::move(*db)));

    ASSERT_TRUE(
        dao.write_address_balance(owner(), kBalanceAtStart).has_value());
    {
      auto seeded = block.at_start(dao);
      ASSERT_TRUE(seeded.has_value()) << std::format("{}", seeded.error());
    }
    {
      auto priced = owner_storage(dao, block.cost_model);
      ASSERT_TRUE(priced.has_value()) << std::format("{}", priced.error());
      *storage_at_start = narrow(*priced);
    }
    const StorageLongHash hash_at_start = dao.compute_full_db_hash();

    // Enabled only now: the writes above would otherwise count as tokens
    // created from nothing.
    dao.enable_debug_invariants(block.cost_model, kSingleShardIdentity);

    PerThreadARC<BlockTX> block_tx(
        dao, block.cost_model, background_commit_worker_, kHeight,
        BlockExecutionMode::kBlockExecutionModeValidation,
        NetworkConfigParams{});
    std::vector<std::unique_ptr<InvokeTX>> txs(block.txs.size());
    for (size_t tx : schedule) {
      if (txs[tx] == nullptr) {
        ASSERT_TRUE(block_tx.try_acquire_reference());
        txs[tx] = std::make_unique<InvokeTX>(block_tx);
        auto requested = block.txs[tx](*txs[tx]);
        ASSERT_TRUE(requested.has_value())
            << "requests of transaction " << tx << ": "
            << std::format("{}", requested.error());
        auto synced = txs[tx]->sync_balance_locks();
        ASSERT_TRUE(synced.has_value())
            << "balance locks of transaction " << tx << ": "
            << std::format("{}", synced.error());
      }
      else {
        auto committed = txs[tx]->commit();
        ASSERT_TRUE(committed.has_value())
            << "commit of transaction " << tx << ": "
            << std::format("{}", committed.error());
      }
    }

    auto closed = block_tx.get().close(hash_at_start);
    ASSERT_TRUE(closed.has_value()) << std::format("{}", closed.error());
    {
      auto committed = block_tx.get().commit();
      ASSERT_TRUE(committed.has_value())
          << std::format("{}", committed.error());
    }
    replayed->conservation_invariant_held = dao.check_invariants();
    replayed->hash_matches_full_rehash =
        (*closed == dao.compute_full_db_hash());
    const SHA256Hash digest = sha256(std::as_bytes(std::span(*closed)));
    replayed->state_hash =
        encode_hex(std::as_bytes(std::span(digest))).substr(0, 16);

    auto balance = dao.read_address_balance(owner());
    ASSERT_TRUE(balance.has_value()) << std::format("{}", balance.error());
    auto priced = owner_storage(dao, block.cost_model);
    ASSERT_TRUE(priced.has_value()) << std::format("{}", priced.error());
    replayed->end = End{.owner_balance = narrow(*balance),
                        .owner_storage = narrow(*priced)};
  }

  // Replays [block] once per schedule and expects each replay to end with
  // [expected], all replays to agree on the state hash, and none to break the
  // DAO's conservation invariant.
  void expect_schedules_end_with(const Block &block,
                                 const std::vector<Schedule> &schedules,
                                 const End &expected)
  {
    // Each end other than the expected one, as (balance, storage), with how
    // many schedules produced it and the first of them.
    std::map<std::pair<int64_t, int64_t>, std::pair<size_t, std::string>>
        wrong_ends;
    size_t wrong_end_count = 0;
    // Each state hash, with the first schedule that produced it.
    std::map<std::string, std::string> state_hashes;
    std::vector<std::string> broke_invariant;
    std::vector<std::string> hash_differs_from_rehash;

    for (auto const &schedule : schedules) {
      const std::string label = describe(schedule);
      SCOPED_TRACE(label);
      Replayed replayed;
      int64_t storage_at_start = 0;
      replay(block, schedule, &replayed, &storage_at_start);
      if (HasFatalFailure()) {
        return;
      }
      // A slip in a test's arithmetic must not pass for a finding, nor hide
      // one: the expected end has to hold exactly the tokens the owner
      // started with.
      ASSERT_EQ(expected.owner_balance + expected.owner_storage,
                kBalanceAtStart + storage_at_start)
          << "the expected end does not conserve the owner's tokens; the "
             "expectation of this test is wrong";

      if (replayed.end != expected) {
        ++wrong_end_count;
        auto seen = wrong_ends
                        .try_emplace({replayed.end.owner_balance,
                                      replayed.end.owner_storage},
                                     0, label)
                        .first;
        ++seen->second.first;
      }
      state_hashes.try_emplace(replayed.state_hash, label);
      if (!replayed.conservation_invariant_held) {
        broke_invariant.push_back(label);
      }
      if (!replayed.hash_matches_full_rehash) {
        hash_differs_from_rehash.push_back(label);
      }
    }

    if (!wrong_ends.empty()) {
      std::string seen;
      for (auto const &[end, count_and_first] : wrong_ends) {
        seen += std::format("\n  {} in {} schedule(s), first in: {}",
                            describe(End{.owner_balance = end.first,
                                         .owner_storage = end.second}),
                            count_and_first.first, count_and_first.second);
      }
      ADD_FAILURE() << wrong_end_count << " of " << schedules.size()
                    << " schedules did not leave the owner with "
                    << describe(expected) << ". They left:" << seen;
    }
    if (state_hashes.size() > 1) {
      std::string seen;
      for (auto const &[state_hash, first] : state_hashes) {
        seen += std::format("\n  {}..., first in: {}", state_hash, first);
      }
      ADD_FAILURE() << "nodes that take the steps of this block in different "
                       "orders compute different state hashes:"
                    << seen;
    }
    if (!broke_invariant.empty()) {
      ADD_FAILURE() << broke_invariant.size() << " of " << schedules.size()
                    << " schedules broke the DAO's native-token conservation "
                       "invariant, first: "
                    << broke_invariant.front();
    }
    if (!hash_differs_from_rehash.empty()) {
      ADD_FAILURE() << "the hash BlockTX::close returned is not the hash of "
                       "the state the block left, first in: "
                    << hash_differs_from_rehash.front();
    }
  }

  // The same over every interleaving of the lock and commit steps of the
  // block's transactions: 6 for two transactions, 90 for three.
  void expect_every_schedule_ends_with(const Block &block, const End &expected)
  {
    const std::vector<Schedule> schedules = every_schedule(block.txs.size());
    ASSERT_EQ(schedules.size(), block.txs.size() == 2 ? size_t{6} : size_t{90});
    expect_schedules_end_with(block, schedules, expected);
  }

private:
  AuthChangeSubscriptionManager subscription_manager_;
  BackgroundCommitWorker background_commit_worker_ =
      BackgroundCommitWorker(subscription_manager_, nullptr);
};

//
// A retrocausal queue that replaces another item.
//

// Issue #4977. The 3-byte bytestring (12030) ends the block as a one-entry
// queue (12008), so the owner is 22 better off, whichever transaction commits
// first. The observer leaves the queue's contents alone; when it commits
// first it is refunded the bytestring, and refunding the bytestring to the
// inserter as well leaves the owner 12052 better off.
TEST_F(StorageCostAccountingTest, ObserverAndInserterOverBytestring)
{
  expect_every_schedule_ends_with({.at_start = bytestring(3),
                                   .txs = {observe({0xa1}), insert({0xa1})}},
                                  {.owner_balance = 10'000'022,
                                   .owner_storage = 12008});
}

// The same block as the issue reports it: a 1-byte bytestring (12010) under
// the cost model of the HogDbTest fixture, where a one-entry queue costs
// 12000. Every node must end at the 10,000,010 the issue gives for the
// inserter committing first, none at the 10,012,020 it gives for the observer
// committing first.
TEST_F(StorageCostAccountingTest, ObserverAndInserterWithTheNumbersOfIssue4977)
{
  expect_every_schedule_ends_with({.at_start = bytestring(1),
                                   .txs = {observe({0xa1}), insert({0xa1})},
                                   .cost_model = kIssueCostModel},
                                  {.owner_balance = 10'000'010,
                                   .owner_storage = 12000});
}

// Everything a validator submits for the two transactions when the body of
// the observer was discarded: each consumes its replay nonce, the observer
// adds its observation and the inserter its insert. The owner also pays for a
// replay cache of two nonces (12014), so it ends 22 - 12014 from where it
// started.
TEST_F(StorageCostAccountingTest, DiscardedObserverAndInserterOverBytestring)
{
  expect_every_schedule_ends_with(
      {.at_start = bytestring(3),
       .txs = {then(observe({0xa1}), consume_uniquifier(1)),
               then(insert({0xa1}), consume_uniquifier(2))}},
      {.owner_balance = 9'988'008, .owner_storage = 24'022});
}

// Every further observer leaves the queue as it found it and must cost
// nothing: with two of them, refunding each commit that neither inserts nor
// consumes pays the bytestring out up to three times.
TEST_F(StorageCostAccountingTest, TwoObserversAndInserterOverBytestring)
{
  expect_every_schedule_ends_with(
      {.at_start = bytestring(3),
       .txs = {observe({0xa1}), observe({0xa1}), insert({0xa1})}},
      {.owner_balance = 10'000'022, .owner_storage = 12008});
}

// An observer next to a consumer and the transaction that inserts for both:
// two entries inserted, one consumed, so again a one-entry queue (12008)
// replaces the bytestring (12030).
TEST_F(StorageCostAccountingTest, ObserverConsumerAndInserterOverBytestring)
{
  expect_every_schedule_ends_with(
      {.at_start = bytestring(3),
       .txs = {observe({0xa1}), consume(0, {0xb2}), insert({0xa1, 0xb2})}},
      {.owner_balance = 10'000'022, .owner_storage = 12008});
}

// The other type a contract data key can hold: an nnint128 (12000) becomes a
// one-entry queue (12008), which costs the owner 8.
TEST_F(StorageCostAccountingTest, ObserverAndInserterOverNNInt)
{
  expect_every_schedule_ends_with({.at_start = nnint(7),
                                   .txs = {observe({0xa1}), insert({0xa1})}},
                                  {.owner_balance = 9'999'992,
                                   .owner_storage = 12008});
}

// A delta with nothing in it leaves the same lock state behind as an
// observation does.
TEST_F(StorageCostAccountingTest, EmptyDeltaAndInserterOverBytestring)
{
  expect_every_schedule_ends_with(
      {.at_start = bytestring(3), .txs = {empty_queue_delta(), insert({0xa1})}},
      {.owner_balance = 10'000'022, .owner_storage = 12008});
}

// Two empty deltas and no insert: the bytestring (12030) is replaced by an
// empty queue, which is no item at all, and the owner gets its price back
// once. Here every schedule goes wrong in the same way, so the nodes agree on
// a state in which the owner was paid twice.
TEST_F(StorageCostAccountingTest, TwoEmptyDeltasOverBytestring)
{
  expect_every_schedule_ends_with(
      {.at_start = bytestring(3),
       .txs = {empty_queue_delta(), empty_queue_delta()}},
      {.owner_balance = 10'012'030, .owner_storage = 0});
}

// A transaction that deletes the bytestring and then leaves an empty queue at
// its key. Its second request changes the type its first one left, so it
// holds the item exclusively and has committed before any other transaction
// can take the lock: this block has one schedule. The insert that follows
// meets the lock in the state an observation leaves it in.
TEST_F(StorageCostAccountingTest, ExclusiveEmptyQueueThenInserterOverBytestring)
{
  expect_schedules_end_with(
      {.at_start = bytestring(3),
       .txs = {then(erase(), empty_queue_delta()), insert({0xa1})}},
      {Schedule{0, 0, 1, 1}},
      {.owner_balance = 10'000'022, .owner_storage = 12008});
}

// The blocks above with one condition of the defect removed each.
//
// The first committer changes the queue's contents: a consumer that commits
// before the transaction whose entry it consumes. The queue ends empty, so the
// owner gets the bytestring (12030) back.
TEST_F(StorageCostAccountingTest, ConsumerAndInserterOverBytestring)
{
  expect_every_schedule_ends_with({.at_start = bytestring(3),
                                   .txs = {consume(0, {0xa1}), insert({0xa1})}},
                                  {.owner_balance = 10'012'030,
                                   .owner_storage = 0});
}

// The first committer carries a consume, though one that consumed nothing.
// The executor submits that, and no insert, for a transaction that inserted
// an entry and consumed it again: the only delta without contents it sends on
// its own. The queue ends with the other transaction's entry (12008).
TEST_F(StorageCostAccountingTest,
       SelfConsumingInserterAndInserterOverBytestring)
{
  expect_every_schedule_ends_with({.at_start = bytestring(3),
                                   .txs = {consume(0, {}), insert({0xa1})}},
                                  {.owner_balance = 10'000'022,
                                   .owner_storage = 12008});
}

// The same transaction with the block to itself: the bytestring (12030) is
// replaced by an empty queue and the owner gets its price back once. Two such
// transactions cannot share a block, since a queue admits one consumer.
TEST_F(StorageCostAccountingTest, SelfConsumingInserterAloneOverBytestring)
{
  expect_schedules_end_with({.at_start = bytestring(3),
                             .txs = {consume(0, {})}},
                            {Schedule{0, 0}},
                            {.owner_balance = 10'012'030, .owner_storage = 0});
}

// The key already holds a queue: two entries (12016) become three (12024).
TEST_F(StorageCostAccountingTest, ObserverAndInserterOverQueue)
{
  expect_every_schedule_ends_with({.at_start = queue({0x01, 0x02}),
                                   .txs = {observe({0xa1}), insert({0xa1})}},
                                  {.owner_balance = 9'999'992,
                                   .owner_storage = 12024});
}

// The key holds nothing: the owner pays for a one-entry queue (12008).
TEST_F(StorageCostAccountingTest, ObserverAndInserterOverAbsentKey)
{
  expect_every_schedule_ends_with({.at_start = absent_key(),
                                   .txs = {observe({0xa1}), insert({0xa1})}},
                                  {.owner_balance = 9'987'992,
                                   .owner_storage = 12008});
}

// A consumer that drains a stored two-entry queue (12016) while two other
// transactions insert one entry each: two entries again, nothing to pay. When
// the consumer commits first the queue is empty until the inserts land.
TEST_F(StorageCostAccountingTest, ConsumerAndTwoInsertersOverQueue)
{
  expect_every_schedule_ends_with(
      {.at_start = queue({0x01, 0x02}),
       .txs = {consume(1, {}), insert({0xa1}), insert({0xb2})}},
      {.owner_balance = 10'000'000, .owner_storage = 12016});
}

//
// The other item types that several transactions of one block can commit to.
// Each settles the price of the item it replaces on its first commit and on
// no later one.
//

TEST_F(StorageCostAccountingTest, TwoBytestringWritersOverAbsentKey)
{
  expect_every_schedule_ends_with({.at_start = absent_key(),
                                   .txs = {write_bytes(3), write_bytes(3)}},
                                  {.owner_balance = 9'987'970,
                                   .owner_storage = 12030});
}

// A two-entry queue (12016) becomes a 3-byte bytestring (12030).
TEST_F(StorageCostAccountingTest, TwoBytestringWritersOverQueue)
{
  expect_every_schedule_ends_with({.at_start = queue({0x01, 0x02}),
                                   .txs = {write_bytes(3), write_bytes(3)}},
                                  {.owner_balance = 9'999'986,
                                   .owner_storage = 12030});
}

// A 40-byte bytestring (12400) shrinks to one byte (12010). As in issue
// #4977 the item gets cheaper and no writer reserves anything, so each
// commit that settled the old price again would pay out another 390.
TEST_F(StorageCostAccountingTest, ThreeBytestringWritersOverLongerBytestring)
{
  expect_every_schedule_ends_with(
      {.at_start = bytestring(40),
       .txs = {write_bytes(1), write_bytes(1), write_bytes(1)}},
      {.owner_balance = 10'000'390, .owner_storage = 12010});
}

TEST_F(StorageCostAccountingTest, TwoNNIntAddersOverAbsentKey)
{
  expect_every_schedule_ends_with({.at_start = absent_key(),
                                   .txs = {add_to_nnint(5), add_to_nnint(6)}},
                                  {.owner_balance = 9'988'000,
                                   .owner_storage = 12000});
}

// A 3-byte bytestring (12030) becomes an nnint128 (12000).
TEST_F(StorageCostAccountingTest, TwoNNIntAddersOverBytestring)
{
  expect_every_schedule_ends_with({.at_start = bytestring(3),
                                   .txs = {add_to_nnint(5), add_to_nnint(6)}},
                                  {.owner_balance = 10'000'030,
                                   .owner_storage = 12000});
}

// A two-entry queue (12016) becomes an nnint128 (12000).
TEST_F(StorageCostAccountingTest, TwoNNIntAddersOverQueue)
{
  expect_every_schedule_ends_with({.at_start = queue({0x01, 0x02}),
                                   .txs = {add_to_nnint(5), add_to_nnint(6)}},
                                  {.owner_balance = 10'000'016,
                                   .owner_storage = 12000});
}

TEST_F(StorageCostAccountingTest, TwoDeletionsOverBytestring)
{
  expect_every_schedule_ends_with({.at_start = bytestring(3),
                                   .txs = {erase(), erase()}},
                                  {.owner_balance = 10'012'030,
                                   .owner_storage = 0});
}

TEST_F(StorageCostAccountingTest, TwoDeletionsOverNNInt)
{
  expect_every_schedule_ends_with({.at_start = nnint(7),
                                   .txs = {erase(), erase()}},
                                  {.owner_balance = 10'012'000,
                                   .owner_storage = 0});
}

TEST_F(StorageCostAccountingTest, TwoDeletionsOverQueue)
{
  expect_every_schedule_ends_with({.at_start = queue({0x01, 0x02}),
                                   .txs = {erase(), erase()}},
                                  {.owner_balance = 10'012'016,
                                   .owner_storage = 0});
}

// The owner pays for a replay cache of two nonces (12014).
TEST_F(StorageCostAccountingTest, TwoUniquifiersOverAbsentReplayCache)
{
  expect_every_schedule_ends_with(
      {.at_start = absent_key(),
       .txs = {consume_uniquifier(1), consume_uniquifier(2)}},
      {.owner_balance = 9'987'986, .owner_storage = 12014});
}

// A replay cache of two expired nonces (12014): the block drops them and adds
// two, so the price stays where it was. The first commit takes the cache from
// two nonces to one and is refunded 7; the second pays 7 for the second nonce.
TEST_F(StorageCostAccountingTest, TwoUniquifiersOverExpiredReplayCache)
{
  expect_every_schedule_ends_with(
      {.at_start = replay_cache_expired_at_height_1({100, 200}),
       .txs = {consume_uniquifier(1), consume_uniquifier(2)}},
      {.owner_balance = 10'000'000, .owner_storage = 12014});
}

// Two transactions that deploy the same 15-byte contract to the owner's
// address (12015).
TEST_F(StorageCostAccountingTest, TwoIdenticalDeployments)
{
  expect_every_schedule_ends_with(
      {.at_start = absent_key(),
       .txs = {deploy_15_byte_contract(), deploy_15_byte_contract()}},
      {.owner_balance = 9'987'985, .owner_storage = 12015});
}

} // namespace hogd
