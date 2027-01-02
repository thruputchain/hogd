// Blocks executed the way an honest proposer executes them and then replayed
// the way validators replay them.
//
// A proposer runs each transaction as a series of subtransaction pushes: one
// per contract frame that finishes, each carrying the cumulative deltas of the
// keys that frame touched, and a last one for the root frame that carries
// every delta of the transaction again and its replay nonce. A push that
// conflicts is rolled back, frames that fail pop the pushes of their children,
// and a transaction ends by committing, by committing with its body discarded,
// or by aborting. The steps of different transactions interleave.
//
// A validator runs each transaction the proposer committed as one push of its
// final deltas, with the queue entries the proposer's execution observed
// attached, followed by its commit. It takes the lock and commit steps of
// different transactions in whatever order its threads reach them.
//
// hogdb therefore sees the same transaction in two shapes, and it keeps state
// per push: a later push of a key is narrowed against the earlier one
// (ItemChange::narrow), which can make its lock exclusive and so changes what
// it reserves and whom it admits. Everything below checks that the two shapes
// still agree, where "agree" means that
//
//   - nothing an honest executor sends is refused as executor misbehaviour or
//     trips a CHECK;
//   - the proposer's block and each validator's replay satisfy the DAO's
//     native-token conservation invariant, and return from BlockTX::close the
//     hash that a full rehash gives;
//   - every address ends the block holding exactly what it started with plus
//     what the committed transactions transferred to it, counting its balance
//     and the price locked in everything it stores;
//   - every validator accepts every transaction the proposer committed, in
//     whatever order it takes their steps; and
//   - every validator reaches the proposer's state hash. The proposer's run
//     contains rolled-back pushes, popped frames and aborted transactions and
//     the validators' replays contain none, so this also requires that those
//     leave nothing behind.
//
// BlockReplayTest scripts single blocks by hand. RandomBlockReplayTest
// generates them: each of its cases runs a few blocks in sequence on the same
// databases, so that later blocks start from whatever the earlier ones left
// (partly consumed queues, replay caches with several heights, auth rows, and
// items whose type a later block replaces).
//
// The deltas in this file are the ones hog_exec sends as of this writing; the
// comments name the executor code each one mirrors.
// propose_validate_agreement_test.cc in hog_exec/runtime runs the scripted
// cases through the real executor.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <compare> // IWYU pragma: keep
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "address_auth.hh"
#include "auth_claim.hh"
#include "contract.hh"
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
#include "hogd/hog_db/ramdb_test_support.h"
#include "hogd/hog_db/rust_ramdb.h"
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

// Distinct per-item, per-byte, per-entry and per-nonce prices, so that an
// error in any count reaches a balance.
constexpr StorageCostModel kCostModel = StorageCostModel(12000, 10, 8, 7, 1234);
constexpr BlockHeight kFirstHeight = 2;
constexpr int64_t kBalanceAtStart = 10'000'000;

// Transactions mostly work on the first kBusyAddresses addresses.
constexpr size_t kAddresses = 3;
constexpr size_t kBusyAddresses = 2;
constexpr size_t kDataKeys = 2;

Address
address(size_t index)
{
  return make_address(0x497700 + index);
}

ItemKey
data_key(size_t address_index, size_t key_index)
{
  return make_item_key(address(address_index), key_index + 1);
}

int64_t
narrow(int128_t amount)
{
  CHECK(amount >= std::numeric_limits<int64_t>::min() &&
        amount <= std::numeric_limits<int64_t>::max());
  return static_cast<int64_t>(amount);
}

// The same sequence on every standard library, which the distributions of
// <random> do not promise.
class Rng {
public:
  explicit Rng(uint64_t seed) : engine_(seed) {}

  size_t below(size_t bound) { return static_cast<size_t>(engine_() % bound); }
  bool chance(size_t percent) { return below(100) < percent; }

  template<typename T> T pick(std::initializer_list<T> options)
  {
    return *(options.begin() + below(options.size()));
  }

  template<typename T> void shuffle(std::vector<T> &values)
  {
    for (size_t i = values.size(); i > 1; --i) {
      std::swap(values[i - 1], values[below(i)]);
    }
  }

private:
  std::mt19937_64 engine_;
};

std::string
describe(const QueueEntry &entry)
{
  return encode_hex(
      std::as_bytes(std::span<const uint8_t>(entry.data(), entry.size())));
}

std::string
describe(std::span<const QueueEntry> entries)
{
  std::string out = "[";
  for (auto const &entry : entries) {
    out += (out.size() > 1 ? " " : "") + describe(entry);
  }
  return out + "]";
}

//
// What a transaction sends: one delta per key per push.
//

struct KeyDelta {
  enum class Kind : uint8_t {
    kBytes,
    kNNIntAdd,
    kNNIntSetAdd,
    kDelete,
    kQueue,
    kBalance,
    kAuth,
    kDeployment,
    kUniquifier,
  };

  Kind kind{};
  size_t address = 0;
  size_t key = 0;
  bool exclusive = false;
  // kBytes; kDeployment uses length and fill as code size and code tag.
  size_t length = 0;
  uint8_t fill = 0;
  // kNNIntAdd, kNNIntSetAdd, kBalance.
  int64_t base = 0;
  int64_t amount = 0;
  RetrocausalQueueDelta queue;
  // kAuth: the key registered in each changed slot, or nothing to clear it.
  std::map<uint32_t, std::optional<uint8_t>> signers;
  std::optional<uint32_t> weight;
  // kUniquifier.
  uint64_t expiry = 0;
  uint64_t nonce = 0;
};

std::string
describe(const KeyDelta &delta)
{
  const std::string where = std::format("{}.{}", delta.address, delta.key) +
                            (delta.exclusive ? " exclusive" : "");
  switch (delta.kind) {
  case KeyDelta::Kind::kBytes:
    return std::format("data {} = bytes({}, {:#x})", where, delta.length,
                       delta.fill);
  case KeyDelta::Kind::kNNIntAdd:
    return std::format("data {} nnint += {}", where, delta.amount);
  case KeyDelta::Kind::kNNIntSetAdd:
    return std::format("data {} nnint = {} + {}", where, delta.base,
                       delta.amount);
  case KeyDelta::Kind::kDelete:
    return std::format("data {} delete", where);
  case KeyDelta::Kind::kQueue:
  {
    std::string out = std::format("data {} queue", where);
    switch (delta.queue.consume.status()) {
    case RetrocausalQueueConsume::kRcqNoConsume:
      break;
    case RetrocausalQueueConsume::kRcqConsume:
    {
      auto const &consume = *delta.queue.consume.delta();
      out += std::format(
          " consume(past {}+{}, current {})",
          consume.past_block_consume.max_fully_consumed_block_number,
          consume.past_block_consume.partial_consumed_number,
          describe(consume.current_block_consumed));
      break;
    }
    case RetrocausalQueueConsume::kRcqReplace:
      out += " replace";
      break;
    case RetrocausalQueueConsume::kRcqReplaceConsume:
      out +=
          std::format(" replace consume(current {})",
                      describe(delta.queue.consume.current_block_consumed()));
      break;
    }
    if (!delta.queue.insert.added_entries.empty()) {
      out += " insert" + describe(delta.queue.insert.added_entries);
    }
    if (!delta.queue.observed_concurrent_entries.empty()) {
      out += " observe" + describe(delta.queue.observed_concurrent_entries);
    }
    return out;
  }
  case KeyDelta::Kind::kBalance:
    return std::format("balance {} += {}", delta.address, delta.amount);
  case KeyDelta::Kind::kAuth:
  {
    std::string out = std::format("auth {}", delta.address);
    for (auto const &[slot, fill] : delta.signers) {
      out += fill ? std::format(" slot{}={:#x}", slot, *fill)
                  : std::format(" slot{}=clear", slot);
    }
    if (delta.weight) {
      out += std::format(" weight={}", *delta.weight);
    }
    return out;
  }
  case KeyDelta::Kind::kDeployment:
    return std::format("deploy {} code({}, {:#x})", delta.address, delta.length,
                       delta.fill);
  case KeyDelta::Kind::kUniquifier:
    return std::format("nonce {} {}.{}", delta.address, delta.expiry,
                       delta.nonce);
  }
  return "?";
}

// Makes the request the RPC layer makes for [delta]
// (HogDbExecutorRpc::request_one).
HogDbStatus<void>
request(InvokeTX &tx, const KeyDelta &delta)
{
  const StorageDeltaFlagSet flags =
      std::to_underlying(delta.exclusive ? StorageDeltaFlags::ExclusiveLock
                                         : StorageDeltaFlags::None);
  switch (delta.kind) {
  case KeyDelta::Kind::kBytes:
  {
    std::vector<std::byte> value(delta.length, std::byte{delta.fill});
    return tx.request_bytes(data_key(delta.address, delta.key), value, flags);
  }
  case KeyDelta::Kind::kNNIntAdd:
    return tx.request_nnint128(data_key(delta.address, delta.key),
                               int128_t{delta.amount}, flags);
  case KeyDelta::Kind::kNNIntSetAdd:
    return tx.request_nnint128(data_key(delta.address, delta.key),
                               int128_t{delta.base}, int128_t{delta.amount},
                               flags);
  case KeyDelta::Kind::kDelete:
    return tx.request_deletion(data_key(delta.address, delta.key), flags);
  case KeyDelta::Kind::kQueue:
    return tx.request_retrocausal_queue(data_key(delta.address, delta.key),
                                        RetrocausalQueueDelta(delta.queue),
                                        flags);
  case KeyDelta::Kind::kBalance:
    return tx.request_nnint128(make_address_balance_item_key(
                                   address(delta.address)),
                               int128_t{delta.amount}, flags);
  case KeyDelta::Kind::kAuth:
  {
    AuthDataChangeArgs args{};
    for (auto const &[slot, fill] : delta.signers) {
      AuthDataChangeSigner signer{.public_key_id = slot, .public_key = nullptr};
      if (fill) {
        PublicKey key;
        key.ed25519().fill(*fill);
        signer.public_key = x23::Ptr<PublicKeyConfig>(
            new PublicKeyConfig{.key = key, .max_weight = 100});
      }
      args.auth_data_change_signers.push_back(std::move(signer));
    }
    if (delta.weight) {
      args.new_required_weight = Weight{*delta.weight};
    }
    return tx.request_auth_data(address(delta.address), args, flags);
  }
  case KeyDelta::Kind::kDeployment:
  {
    const std::array<uint8_t, 2> code_id{delta.fill,
                                         static_cast<uint8_t>(delta.length)};
    return tx.request_deploy_contract(
        address(delta.address),
        DeployedContractHash{.hash = sha256(std::as_bytes(std::span(code_id))),
                             .contract_size =
                                 static_cast<uint32_t>(delta.length),
                             .contract_type = ContractType::kRv32},
        flags);
  }
  case KeyDelta::Kind::kUniquifier:
    return tx.request_consume_uniquifier(address(delta.address),
                                         Uniquifier(delta.expiry, delta.nonce),
                                         flags);
  }
  return HogDbError(HogDbCode::kInternal);
}

//
// A model of what hog_exec keeps for each key a transaction touches, enough to
// produce the deltas an honest executor sends and no others.
//

// What a queue key holds at block start.
struct QueueBase {
  bool is_queue = false;
  RetrocausalQueueMetadata meta{};
  // Its live blocks, by block number.
  std::map<uint64_t, std::vector<QueueEntry>> blocks;
};

QueueBase
load_queue_base(HogDbDAO &dao, const ItemKey &key)
{
  QueueBase base;
  auto meta = dao.read_retrocausal_queue_metadata(key);
  if (!meta.has_value()) {
    CHECK(meta.error() == HogDbError{HogDbCode::kNotFound} ||
          meta.error() == HogDbError{HogDbCode::kTypeMismatch});
    return base;
  }
  base.is_queue = true;
  base.meta = *meta;
  for (uint64_t number =
           meta->consume_state.max_fully_consumed_block_number + 1;
       number <= meta->max_live_block_num; ++number) {
    auto block = dao.read_retrocausal_queue_block(key, number);
    CHECK(block.has_value());
    base.blocks.emplace(number, std::vector<QueueEntry>(block->entries.begin(),
                                                        block->entries.end()));
  }
  return base;
}

// RetrocausalQueueItem.
struct QueueView {
  // A queue for a key the transaction deleted or overwrote: it has no stored
  // blocks of its own, and HogDb places the consume of the committed queue.
  bool replace = false;
  bool consumes = false;
  uint64_t fully_consumed_block = 0;
  uint64_t partially_consumed = 0;
  // Entries of other transactions of this block, in the order consumed.
  std::vector<QueueEntry> concurrent_consumed;
  std::vector<QueueEntry> inserted;
  size_t self_consumed = 0;
};

// Reads the concurrent entry at an index of a queue, if another transaction
// has committed one there.
using ConcurrentRead = std::function<std::optional<QueueEntry>(size_t)>;

void
start_consuming(QueueView &queue, const QueueBase &base)
{
  if (queue.consumes) {
    return;
  }
  queue.consumes = true;
  if (!queue.replace && base.is_queue) {
    queue.fully_consumed_block =
        base.meta.consume_state.max_fully_consumed_block_number;
    queue.partially_consumed = base.meta.consume_state.partial_consumed_number;
  }
}

// RetrocausalQueueItem::get_next_item: entries of stored blocks first (none
// for a replacement), then the transaction's own inserts, then those of other
// transactions. Returns whether there was an entry; consumes it if [advance].
bool
read_next(QueueView &queue, const QueueBase &base, bool advance,
          const ConcurrentRead &concurrent)
{
  uint64_t block_number = 1;
  uint64_t offset = 0;
  if (queue.consumes) {
    block_number = queue.fully_consumed_block + 1;
    offset = queue.partially_consumed;
  }
  else if (base.is_queue) {
    block_number = base.meta.consume_state.max_fully_consumed_block_number + 1;
    offset = base.meta.consume_state.partial_consumed_number;
  }
  if (!queue.replace && base.is_queue) {
    auto block = base.blocks.lower_bound(block_number);
    if (block != base.blocks.end()) {
      CHECK_LT(offset, block->second.size());
      if (advance) {
        start_consuming(queue, base);
        ++queue.partially_consumed;
        if (queue.partially_consumed == block->second.size()) {
          queue.fully_consumed_block = block->first;
          queue.partially_consumed = 0;
        }
      }
      return true;
    }
  }
  if (queue.self_consumed < queue.inserted.size()) {
    if (advance) {
      ++queue.self_consumed;
      start_consuming(queue, base);
    }
    return true;
  }
  auto entry = concurrent(queue.concurrent_consumed.size());
  if (entry.has_value()) {
    if (advance) {
      start_consuming(queue, base);
      queue.concurrent_consumed.push_back(*entry);
    }
    return true;
  }
  return false;
}

// RetrocausalQueueItem::get_delta. [observations] are the concurrent entries
// the transaction read and did not consume, which only a validator sends.
RetrocausalQueueDelta
queue_delta(const QueueView &queue, std::span<const QueueEntry> observations)
{
  RetrocausalQueueDelta delta;
  if (queue.replace) {
    if (queue.consumes) {
      auto &current =
          delta.consume.status(RetrocausalQueueConsume::kRcqReplaceConsume)
              .current_block_consumed();
      for (auto const &entry : queue.concurrent_consumed) {
        current.push_back(entry);
      }
    }
    else {
      delta.consume.status(RetrocausalQueueConsume::kRcqReplace);
    }
  }
  else if (queue.consumes) {
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    delta.consume.delta()->past_block_consume.max_fully_consumed_block_number =
        queue.fully_consumed_block;
    delta.consume.delta()->past_block_consume.partial_consumed_number =
        queue.partially_consumed;
    for (auto const &entry : queue.concurrent_consumed) {
      delta.consume.delta()->current_block_consumed.push_back(entry);
    }
  }
  for (size_t i = queue.self_consumed; i < queue.inserted.size(); ++i) {
    delta.insert.added_entries.push_back(queue.inserted[i]);
  }
  for (auto const &entry : observations) {
    delta.observed_concurrent_entries.push_back(entry);
  }
  return delta;
}

// ItemView for a contract data key.
struct DataView {
  enum class Type : uint8_t { kUntouched, kBytes, kNNInt, kDeleted, kQueue };

  Type type = Type::kUntouched;
  // The ExclusiveLock storage flag.
  bool exclusive = false;
  size_t length = 0;
  uint8_t fill = 0;
  // An nnint relative to the snapshot's value when it has no base.
  std::optional<int64_t> base;
  int64_t add = 0;
  QueueView queue;
  // The concurrent entries consumed before the key stopped being a queue
  // (ItemView::retrocausally_consumed_count_).
  std::vector<QueueEntry> consumed_before_replacement;
};

void
leave_queue(DataView &view)
{
  if (view.type == DataView::Type::kQueue) {
    view.consumed_before_replacement = view.queue.concurrent_consumed;
    view.queue = QueueView{};
  }
}

// RetrocausalQueueItem::make_replacement_item: the queue a key the transaction
// deleted or wrote another type to starts as. It keeps the concurrent entries
// consumed before the key was replaced, and consumes from then on.
QueueView
replacement_queue(const DataView &view)
{
  QueueView queue;
  queue.replace = true;
  queue.concurrent_consumed = view.consumed_before_replacement;
  queue.consumes = !queue.concurrent_consumed.empty();
  return queue;
}

// retrocausal_queue_item_from_view: a key the transaction has not touched
// continues the snapshot's queue; one it deleted or wrote another type to
// starts a replacement queue.
QueueView &
as_queue(DataView &view)
{
  if (view.type == DataView::Type::kQueue) {
    return view.queue;
  }
  view.queue = view.type == DataView::Type::kUntouched
                   ? QueueView{}
                   : replacement_queue(view);
  view.type = DataView::Type::kQueue;
  return view.queue;
}

struct AuthView {
  std::map<uint32_t, std::optional<uint8_t>> signers;
  std::optional<uint32_t> weight;
  bool touched = false;
};

// Everything one transaction has changed, as of one of its frames.
struct View {
  std::array<std::array<DataView, kDataKeys>, kAddresses> data;
  // The cumulative amount the transaction moved into each balance.
  std::array<std::optional<int64_t>, kAddresses> transfer;
  std::array<AuthView, kAddresses> auth;
  // Code size and tag.
  std::array<std::optional<std::pair<size_t, uint8_t>>, kAddresses> deployment;
};

struct Slot {
  enum class Kind : uint8_t { kData, kBalance, kAuth, kDeployment };

  Kind kind{};
  size_t address = 0;
  size_t key = 0;

  auto operator<=>(const Slot &) const = default;
};

// The delta [view] yields for [slot], if any. [uncovered] are the concurrent
// queue entries the transaction observed at a data key beyond those its view
// consumed; a proposer passes none.
std::optional<KeyDelta>
delta_for(const View &view, const Slot &slot,
          std::span<const QueueEntry> uncovered)
{
  KeyDelta delta;
  delta.address = slot.address;
  delta.key = slot.key;
  switch (slot.kind) {
  case Slot::Kind::kData:
  {
    auto const &data = view.data[slot.address][slot.key];
    delta.exclusive = data.exclusive;
    switch (data.type) {
    case DataView::Type::kUntouched:
      if (uncovered.empty()) {
        return std::nullopt;
      }
      delta.exclusive = false;
      delta.kind = KeyDelta::Kind::kQueue;
      delta.queue = queue_delta(QueueView{}, uncovered);
      return delta;
    case DataView::Type::kBytes:
      delta.kind = KeyDelta::Kind::kBytes;
      delta.length = data.length;
      delta.fill = data.fill;
      return delta;
    case DataView::Type::kNNInt:
      delta.kind =
          data.base ? KeyDelta::Kind::kNNIntSetAdd : KeyDelta::Kind::kNNIntAdd;
      delta.base = data.base.value_or(0);
      delta.amount = data.add;
      return delta;
    case DataView::Type::kDeleted:
      delta.kind = KeyDelta::Kind::kDelete;
      return delta;
    case DataView::Type::kQueue:
      delta.kind = KeyDelta::Kind::kQueue;
      delta.queue = queue_delta(data.queue, uncovered);
      return delta;
    }
    return std::nullopt;
  }
  case Slot::Kind::kBalance:
  {
    auto const &moved = view.transfer[slot.address];
    if (!moved.has_value()) {
      return std::nullopt;
    }
    delta.kind = KeyDelta::Kind::kBalance;
    delta.amount = *moved;
    return delta;
  }
  case Slot::Kind::kAuth:
    if (!view.auth[slot.address].touched) {
      return std::nullopt;
    }
    delta.kind = KeyDelta::Kind::kAuth;
    delta.signers = view.auth[slot.address].signers;
    delta.weight = view.auth[slot.address].weight;
    return delta;
  case Slot::Kind::kDeployment:
  {
    auto const &deployed = view.deployment[slot.address];
    if (!deployed.has_value()) {
      return std::nullopt;
    }
    delta.kind = KeyDelta::Kind::kDeployment;
    delta.length = deployed->first;
    delta.fill = deployed->second;
    return delta;
  }
  }
  return std::nullopt;
}

std::vector<Slot>
all_slots()
{
  std::vector<Slot> slots;
  for (size_t a = 0; a < kAddresses; ++a) {
    for (size_t k = 0; k < kDataKeys; ++k) {
      slots.push_back(Slot{.kind = Slot::Kind::kData, .address = a, .key = k});
    }
    slots.push_back(Slot{.kind = Slot::Kind::kBalance, .address = a});
    slots.push_back(Slot{.kind = Slot::Kind::kAuth, .address = a});
    slots.push_back(Slot{.kind = Slot::Kind::kDeployment, .address = a});
  }
  return slots;
}

//
// Databases and blocks.
//

// An item a chain holds before its first block.
struct StoredItem {
  enum class Type : uint8_t { kNone, kBytes, kNNInt };

  Type type = Type::kNone;
  size_t length = 0;
  int64_t value = 0;
};

// What a chain holds before its first block.
struct Genesis {
  // No amount: the address has no balance row. By default the busy addresses
  // can pay for anything and the last one has no row.
  std::array<std::optional<int64_t>, kAddresses> balance{kBalanceAtStart,
                                                         kBalanceAtStart,
                                                         std::nullopt};
  std::array<std::array<StoredItem, kDataKeys>, kAddresses> items{};
};

std::string
describe(const Genesis &genesis)
{
  std::string out = "at start:";
  for (size_t a = 0; a < kAddresses; ++a) {
    auto const &balance = genesis.balance[a];
    out += balance.has_value()
               ? std::format(" address {} holds {}", a, *balance)
               : std::format(" address {} has no balance row", a);
    for (size_t k = 0; k < kDataKeys; ++k) {
      auto const &item = genesis.items[a][k];
      if (item.type == StoredItem::Type::kBytes) {
        out += std::format(", data {}.{} = bytes({})", a, k, item.length);
      }
      else if (item.type == StoredItem::Type::kNNInt) {
        out += std::format(", data {}.{} = nnint {}", a, k, item.value);
      }
    }
    out += ";";
  }
  return out;
}

// A fresh database.
class Chain {
public:
  Chain(const Genesis &genesis, RamdbBackend backend)
  {
    auto dir = Directory::open_temporary();
    CHECK(dir.has_value());
    path_ = dir->get_path();
    dao_ = std::make_unique<HogDbDAO>(
        TestRamdb::open(path_, Database::estimate_heap_size(10_MiB), backend));
    for (size_t a = 0; a < kAddresses; ++a) {
      auto const &balance = genesis.balance[a];
      if (balance.has_value()) {
        CHECK(dao_->write_address_balance(address(a), *balance).has_value());
      }
      for (size_t k = 0; k < kDataKeys; ++k) {
        auto const &item = genesis.items[a][k];
        if (item.type == StoredItem::Type::kBytes) {
          // Only an address with a balance row can have paid for an item.
          CHECK(balance.has_value());
          const std::vector<std::byte> value(item.length, std::byte{0x42});
          CHECK(dao_->write_bytes(data_key(a, k), value).has_value());
        }
        else if (item.type == StoredItem::Type::kNNInt) {
          CHECK(balance.has_value());
          CHECK(dao_->write_nnint128(data_key(a, k), int128_t{item.value})
                    .has_value());
        }
      }
    }
    tip_ = dao_->compute_full_db_hash();
  }

  Chain(const Chain &) = delete;
  Chain &operator=(const Chain &) = delete;

  ~Chain()
  {
    // The database has to close its files first.
    dao_.reset();
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }

  HogDbDAO &dao() { return *dao_; }
  const StorageLongHash &tip() const { return tip_; }
  void set_tip(const StorageLongHash &tip) { tip_ = tip; }

  // What an address holds: its balance, and the price locked in its balance
  // row and in everything stored under it.
  int64_t wealth(size_t address_index)
  {
    const Address addr = address(address_index);
    int128_t total = 0;
    auto balance = dao_->read_address_balance(addr);
    if (balance.has_value()) {
      total += *balance + kCostModel.get_balance_cost();
    }
    else {
      CHECK(balance.error() == HogDbError{HogDbCode::kNotFound});
    }
    std::vector<ItemKey> keys{make_replay_cache_item_key(addr),
                              make_address_auth_data_item_key(addr),
                              make_address_metadata_item_key(addr)};
    for (size_t k = 0; k < kDataKeys; ++k) {
      keys.push_back(data_key(address_index, k));
    }
    for (auto const &key : keys) {
      auto charged =
          dao_->get_charged_storage_cost_and_cache_data(key, &kCostModel);
      if (charged.has_value()) {
        total += charged->first;
      }
      else {
        CHECK(charged.error() == HogDbError{HogDbCode::kNotFound});
      }
    }
    return narrow(total);
  }

private:
  std::string path_;
  std::unique_ptr<HogDbDAO> dao_;
  StorageLongHash tip_{};
};

std::string
digest(const StorageLongHash &hash)
{
  const SHA256Hash short_hash = sha256(std::as_bytes(std::span(hash)));
  return encode_hex(std::as_bytes(std::span(short_hash))).substr(0, 16);
}

// One block open on one chain.
class OpenBlock {
public:
  OpenBlock(Chain &chain, BackgroundCommitWorker &worker, BlockHeight height,
            BlockExecutionMode mode)
    : chain_(chain), block_tx_(chain.dao(), kCostModel, worker, height, mode,
                               NetworkConfigParams{})
  {
    for (size_t a = 0; a < kAddresses; ++a) {
      wealth_at_start_[a] = chain_.wealth(a);
    }
    chain_.dao().enable_debug_invariants(kCostModel, kSingleShardIdentity);
  }

  BlockTX &get() { return block_tx_.get(); }

  std::unique_ptr<InvokeTX> begin_transaction()
  {
    CHECK(block_tx_.try_acquire_reference());
    return std::make_unique<InvokeTX>(block_tx_);
  }

  // Closes the block: BlockTX::close, which stages what the block's locks
  // hold and returns the hash of the state that leaves.
  HogDbStatus<StorageLongHash> close()
  {
    return block_tx_.get().close(chain_.tip());
  }

  // Commits the block that [closed] came from. [transferred] is what the
  // committed transactions moved into each balance. Returns what went wrong.
  std::vector<std::string>
  commit(const StorageLongHash &closed,
         const std::array<int64_t, kAddresses> &transferred)
  {
    std::vector<std::string> problems;
    if (auto committed = block_tx_.get().commit(); !committed.has_value()) {
      problems.push_back(
          std::format("block commit failed: {}", committed.error()));
      chain_.dao().clear_invariants();
      return problems;
    }
    if (!chain_.dao().check_invariants()) {
      problems.emplace_back("the DAO's conservation invariant does not hold");
    }
    if (closed != chain_.dao().compute_full_db_hash()) {
      problems.emplace_back(
          "BlockTX::close did not return the hash of the state the block left");
    }
    for (size_t a = 0; a < kAddresses; ++a) {
      const int64_t expected = wealth_at_start_[a] + transferred[a];
      const int64_t actual = chain_.wealth(a);
      if (actual != expected) {
        problems.push_back(std::format(
            "address {} ends the block holding {}, but started with {} and "
            "was transferred {}: {} appeared from nowhere",
            a, actual, wealth_at_start_[a], transferred[a], actual - expected));
      }
    }
    chain_.set_tip(closed);
    return problems;
  }

  // Closes and commits the block. Returns what went wrong.
  std::vector<std::string>
  finish(const std::array<int64_t, kAddresses> &transferred)
  {
    auto closed = close();
    if (!closed.has_value()) {
      chain_.dao().clear_invariants();
      return {std::format("close failed: {}", closed.error())};
    }
    return commit(*closed, transferred);
  }

private:
  Chain &chain_;
  PerThreadARC<BlockTX> block_tx_;
  std::array<int64_t, kAddresses> wealth_at_start_{};
};

// How a push ended.
enum class Pushed : uint8_t {
  kAccepted,
  // A conflict with another transaction, or with the state; the push was
  // rolled back.
  kConflict,
  // Any other failure, which an honest executor must never see.
  kRefused,
};

// HogDbExecutorRpc::try_push_new_subtransaction. [evaluate_all] is the debug
// proposer's behaviour of evaluating every delta of a conflicting batch before
// rolling it back.
Pushed
push(InvokeTX &tx, const std::vector<KeyDelta> &batch, bool evaluate_all,
     std::string *why)
{
  const int depth = tx.create_savepoint();
  bool conflicted = false;
  for (auto const &delta : batch) {
    auto requested = request(tx, delta);
    if (requested.has_value()) {
      continue;
    }
    *why = std::format("{}: {}", describe(delta), requested.error());
    const HogDbCode code = requested.error().code();
    if (code != HogDbCode::kConflict && code != HogDbCode::kOverflow) {
      tx.rollback_to_savepoint(depth - 1);
      return Pushed::kRefused;
    }
    conflicted = true;
    if (!evaluate_all) {
      tx.rollback_to_savepoint(depth - 1);
      return Pushed::kConflict;
    }
  }
  ContractAddress conflicting{};
  std::vector<InvokeTX::BalanceConflict> conflicts;
  auto synced = tx.sync_balance_locks(evaluate_all ? nullptr : &conflicting,
                                      evaluate_all ? &conflicts : nullptr);
  if (!synced.has_value()) {
    const HogDbCode code = synced.error().code();
    if (!conflicted) {
      *why = std::format("balance locks: {}", synced.error());
    }
    tx.rollback_to_savepoint(depth - 1);
    return code == HogDbCode::kConflict || code == HogDbCode::kOverflow
               ? Pushed::kConflict
               : Pushed::kRefused;
  }
  if (conflicted) {
    tx.rollback_to_savepoint(depth - 1);
    return Pushed::kConflict;
  }
  tx.assert_is_valid();
  return Pushed::kAccepted;
}

//
// The proposer.
//

// A transaction the proposer committed, as a validator replays it.
struct CommittedTx {
  size_t id = 0;
  std::vector<KeyDelta> batch;
  std::array<int64_t, kAddresses> transferred{};
};

struct ProposedBlock {
  // In the order the proposer committed them.
  std::vector<CommittedTx> committed;
  StorageLongHash hash{};
  size_t transactions = 0;
  size_t pushes = 0;
  size_t conflicts = 0;
  // Those of the conflicts that were a balance too small.
  size_t unaffordable = 0;
};

struct Shape {
  size_t blocks = 3;
  size_t max_transactions = 5;
  // The most frames a transaction pushes before its root frame.
  size_t max_child_frames = 3;
  // Whether addresses start out unable to pay for much, with items they
  // already hold.
  bool poor_owners = false;
};

// The state a case starts from.
Genesis
random_genesis(Rng &rng, const Shape &shape)
{
  Genesis genesis;
  if (!shape.poor_owners) {
    return genesis;
  }
  // Balances below the price of one item, of one item, and of two.
  for (size_t a = 1; a < kAddresses; ++a) {
    if (a == kAddresses - 1 && rng.chance(50)) {
      continue;
    }
    genesis.balance[a] =
        rng.pick<int64_t>({0, 300, 5000, 12'100, 13'000, 25'000, 40'000});
    for (size_t k = 0; k < kDataKeys; ++k) {
      const size_t roll = rng.below(100);
      if (roll < 40) {
        genesis.items[a][k] = StoredItem{.type = StoredItem::Type::kBytes,
                                         .length = rng.pick<size_t>({3, 40})};
      }
      else if (roll < 60) {
        genesis.items[a][k] = StoredItem{.type = StoredItem::Type::kNNInt,
                                         .value = rng.pick<int64_t>({0, 7})};
      }
    }
  }
  return genesis;
}

// A nonce that some transaction of the case used, for the transactions that
// replay one.
struct UsedNonce {
  size_t address;
  uint64_t expiry;
  uint64_t nonce;
};

struct Proposing {
  enum class State : uint8_t { kRunning, kRootPushed, kCommitted, kAborted };

  size_t id = 0;
  std::unique_ptr<InvokeTX> tx;
  // views[d] is the transaction's view after the d pushes that hold.
  std::vector<View> views{View{}};
  // The concurrent entries the transaction read from each queue, by index.
  std::map<std::pair<size_t, size_t>, std::vector<QueueEntry>> observed;
  UsedNonce nonce{};
  size_t child_frames_left = 0;
  State state = State::kRunning;
};

class Proposer {
public:
  Proposer(Chain &chain, BackgroundCommitWorker &worker, BlockHeight height,
           Rng &rng, const Shape &shape, std::vector<UsedNonce> &used_nonces,
           uint64_t &next_nonce, std::vector<std::string> &log)
    : chain_(chain), height_(height), rng_(rng), shape_(shape),
      used_nonces_(used_nonces), next_nonce_(next_nonce), log_(log),
      block_(chain, worker, height,
             BlockExecutionMode::kBlockExecutionModeProposal)
  {}

  // Runs one block. Returns what went wrong.
  std::vector<std::string> run(ProposedBlock *proposed)
  {
    const size_t count = 2 + rng_.below(shape_.max_transactions - 1);
    proposed->transactions = count;
    std::vector<Proposing> txs(count);
    for (size_t i = 0; i < count; ++i) {
      txs[i].id = i;
      txs[i].tx = block_.begin_transaction();
      txs[i].child_frames_left = rng_.below(shape_.max_child_frames + 1);
      txs[i].nonce = pick_nonce();
    }

    for (;;) {
      std::vector<size_t> live;
      for (size_t i = 0; i < count; ++i) {
        if (txs[i].state == Proposing::State::kRunning ||
            txs[i].state == Proposing::State::kRootPushed) {
          live.push_back(i);
        }
      }
      if (live.empty()) {
        break;
      }
      step(txs[live[rng_.below(live.size())]], proposed);
      if (!problems_.empty()) {
        return problems_;
      }
    }
    // Every InvokeTX is finished before the block closes.
    txs.clear();

    std::array<int64_t, kAddresses> transferred{};
    for (auto const &tx : proposed->committed) {
      for (size_t a = 0; a < kAddresses; ++a) {
        transferred[a] += tx.transferred[a];
      }
    }
    auto problems = block_.finish(transferred);
    proposed->hash = chain_.tip();
    log_.push_back(std::format("  proposer: {} committed, state {}",
                               proposed->committed.size(),
                               digest(proposed->hash)));
    return problems;
  }

private:
  UsedNonce pick_nonce()
  {
    if (!used_nonces_.empty() && rng_.chance(10)) {
      return used_nonces_[rng_.below(used_nonces_.size())];
    }
    UsedNonce nonce{.address = rng_.below(kAddresses) < 2
                                   ? rng_.below(2)
                                   : rng_.below(kAddresses),
                    .expiry = height_ + rng_.below(3),
                    .nonce = next_nonce_++};
    // Mostly an address that can pay for the nonce, or little would commit.
    if (shape_.poor_owners && rng_.chance(70)) {
      nonce.address = 0;
    }
    used_nonces_.push_back(nonce);
    return nonce;
  }

  const QueueBase &queue_base(size_t a, size_t k)
  {
    auto it = queue_bases_.find({a, k});
    if (it == queue_bases_.end()) {
      it = queue_bases_
               .emplace(std::pair{a, k},
                        load_queue_base(chain_.dao(), data_key(a, k)))
               .first;
    }
    return it->second;
  }

  // Reads through BlockTX the way get_next_concurrent_entry_proposing does,
  // recording what it saw.
  ConcurrentRead concurrent_reader(Proposing &tx, size_t a, size_t k)
  {
    return [this, &tx, a, k](size_t index) -> std::optional<QueueEntry> {
      auto read =
          block_.get().get_concurrent_rcq_entry(data_key(a, k),
                                                static_cast<uint32_t>(index));
      CHECK(read.has_value());
      if (!read->has_value()) {
        return std::nullopt;
      }
      QueueEntry entry((*read)->begin(), (*read)->end());
      auto &seen = tx.observed[{a, k}];
      if (index < seen.size()) {
        CHECK(seen[index] == entry);
      }
      else {
        CHECK_EQ(index, seen.size());
        seen.push_back(entry);
      }
      return entry;
    };
  }

  size_t pick_address()
  {
    // Mostly the busy addresses.
    return rng_.chance(85) ? rng_.below(kBusyAddresses)
                           : rng_.below(kAddresses);
  }

  QueueEntry fresh_entry(const Proposing &tx)
  {
    if (rng_.chance(30)) {
      // From a small alphabet, so that different transactions insert equal
      // entries.
      return QueueEntry{rng_.pick<uint8_t>({0xe1, 0xe2})};
    }
    return QueueEntry{static_cast<uint8_t>(0x10 + tx.id),
                      static_cast<uint8_t>(entry_sequence_++)};
  }

  // One thing a contract does, applied to [view]. Records the slots whose
  // delta it changed.
  void operate(Proposing &tx, View &view, std::set<Slot> &touched)
  {
    const size_t roll = rng_.below(100);
    if (roll < 80) {
      const size_t a = pick_address();
      const size_t k = rng_.below(kDataKeys);
      DataView &data = view.data[a][k];
      const Slot slot{.kind = Slot::Kind::kData, .address = a, .key = k};
      if (roll < 20) {
        leave_queue(data);
        data.type = DataView::Type::kBytes;
        data.length = rng_.pick<size_t>({1, 3, 3, 40});
        data.fill = rng_.pick<uint8_t>({0x17, 0x17, 0x42});
        touched.insert(slot);
      }
      else if (roll < 33) {
        const auto amount = rng_.pick<int64_t>({1, 5, 100, -1, -3});
        if (data.type == DataView::Type::kNNInt) {
          // NNIntItem::validate.
          if (data.base && amount < 0 && *data.base + data.add + amount < 0) {
            return;
          }
          data.add += amount;
        }
        else if (data.type == DataView::Type::kUntouched) {
          data.type = DataView::Type::kNNInt;
          data.base.reset();
          data.add = amount;
        }
        else {
          if (amount < 0) {
            return;
          }
          leave_queue(data);
          data.type = DataView::Type::kNNInt;
          data.base = 0;
          data.add = amount;
        }
        touched.insert(slot);
      }
      else if (roll < 38) {
        leave_queue(data);
        data.type = DataView::Type::kNNInt;
        data.base = rng_.pick<int64_t>({0, 7});
        data.add = 0;
        touched.insert(slot);
      }
      else if (roll < 47) {
        leave_queue(data);
        data.type = DataView::Type::kDeleted;
        touched.insert(slot);
      }
      else if (roll < 63) {
        QueueView &queue = as_queue(data);
        const size_t inserts = 1 + rng_.below(2);
        for (size_t i = 0; i < inserts; ++i) {
          queue.inserted.push_back(fresh_entry(tx));
        }
        touched.insert(slot);
      }
      else if (roll < 74) {
        // A consume that finds nothing, and a peek, leave the view alone; a
        // deleted key reads through a replacement queue, and a key of another
        // type refuses.
        if (data.type != DataView::Type::kUntouched &&
            data.type != DataView::Type::kQueue &&
            data.type != DataView::Type::kDeleted) {
          return;
        }
        const bool advance = rng_.chance(80);
        const size_t reads = 1 + rng_.below(3);
        for (size_t i = 0; i < reads; ++i) {
          QueueView probe;
          if (data.type == DataView::Type::kQueue) {
            probe = data.queue;
          }
          else if (data.type == DataView::Type::kDeleted) {
            probe = replacement_queue(data);
          }
          if (!read_next(probe, queue_base(a, k), advance,
                         concurrent_reader(tx, a, k))) {
            break;
          }
          if (advance) {
            data.type = DataView::Type::kQueue;
            data.queue = std::move(probe);
            touched.insert(slot);
          }
        }
      }
      else {
        // set_storage_flags / clear_storage_flags.
        data.exclusive = !data.exclusive;
        if (data.type != DataView::Type::kUntouched) {
          touched.insert(slot);
        }
      }
      return;
    }
    if (roll < 90) {
      const size_t from = pick_address();
      const size_t to = rng_.below(kAddresses);
      if (from == to) {
        return;
      }
      const auto amount = rng_.pick<int64_t>({1, 700, 2000, 30'000});
      view.transfer[from] = view.transfer[from].value_or(0) - amount;
      view.transfer[to] = view.transfer[to].value_or(0) + amount;
      touched.insert(Slot{.kind = Slot::Kind::kBalance, .address = from});
      touched.insert(Slot{.kind = Slot::Kind::kBalance, .address = to});
      return;
    }
    if (roll < 95) {
      const size_t a = pick_address();
      AuthView &auth = view.auth[a];
      const size_t what = rng_.below(100);
      if (what < 70) {
        auth.signers[static_cast<uint32_t>(rng_.below(3))] =
            rng_.pick<uint8_t>({0x11, 0x12, 0x13});
      }
      else if (what < 85) {
        auth.signers[static_cast<uint32_t>(rng_.below(3))] = std::nullopt;
      }
      else {
        auth.weight = static_cast<uint32_t>(rng_.below(2));
      }
      auth.touched = true;
      touched.insert(Slot{.kind = Slot::Kind::kAuth, .address = a});
      return;
    }
    const size_t a = pick_address();
    if (view.deployment[a]) {
      return;
    }
    // Like the executor, which refuses with ContractAlreadyDeployed, deploy
    // only where the parent state holds no deployment.
    auto parent = chain_.dao().read_address_metadata(address(a));
    if (parent) {
      return;
    }
    CHECK(parent.error() == HogDbCode::kNotFound);
    view.deployment[a] =
        std::pair{rng_.pick<size_t>({15, 15, 30}), rng_.pick<uint8_t>({1, 2})};
    touched.insert(Slot{.kind = Slot::Kind::kDeployment, .address = a});
  }

  std::vector<KeyDelta> batch_for(const View &view, const std::set<Slot> &slots)
  {
    std::vector<KeyDelta> batch;
    for (auto const &slot : slots) {
      if (auto delta = delta_for(view, slot, {})) {
        batch.push_back(std::move(*delta));
      }
    }
    rng_.shuffle(batch);
    return batch;
  }

  Pushed push_logged(Proposing &tx, const std::vector<KeyDelta> &batch,
                     std::string_view what, ProposedBlock *proposed)
  {
    std::string why;
    const Pushed result = push(*tx.tx, batch, rng_.chance(50), &why);
    ++proposed->pushes;
    std::string line = std::format("  tx {} {}:", tx.id, what);
    for (auto const &delta : batch) {
      line += " {" + describe(delta) + "}";
    }
    switch (result) {
    case Pushed::kAccepted:
      line += " -> accepted";
      break;
    case Pushed::kConflict:
      ++proposed->conflicts;
      if (why.starts_with("balance")) {
        ++proposed->unaffordable;
      }
      line += " -> conflict (" + why + ")";
      break;
    case Pushed::kRefused:
      line += " -> REFUSED (" + why + ")";
      problems_.push_back(std::format(
          "the proposer's push for transaction {} was refused with an error "
          "an honest executor must never get: {}",
          tx.id, why));
      break;
    }
    log_.push_back(std::move(line));
    return result;
  }

  // The batch a validator pushes for a transaction that ends with [view]:
  // every delta of the view, the entries the transaction observed and did not
  // consume, and its nonce.
  CommittedTx as_validated(const Proposing &tx, const View &view)
  {
    CommittedTx committed;
    committed.id = tx.id;
    for (auto const &slot : all_slots()) {
      std::span<const QueueEntry> uncovered;
      if (slot.kind == Slot::Kind::kData) {
        auto const &data = view.data[slot.address][slot.key];
        if (auto seen = tx.observed.find({slot.address, slot.key});
            seen != tx.observed.end() && !seen->second.empty()) {
          const size_t consumed = data.type == DataView::Type::kQueue
                                      ? data.queue.concurrent_consumed.size()
                                      : 0;
          CHECK_LE(consumed, seen->second.size());
          uncovered = std::span(seen->second).subspan(consumed);
          // InvocationFrame::try_acquire_frame_locks fails the transaction in
          // this case, so a proposer must not have been able to commit it:
          // observing a concurrent entry means the key's lock is a finalized
          // queue, which refuses every other type.
          if (data.type != DataView::Type::kUntouched &&
              data.type != DataView::Type::kQueue) {
            problems_.push_back(std::format(
                "the proposer committed transaction {} with a non-queue delta "
                "on data {}.{}, where it had observed concurrent queue entries",
                tx.id, slot.address, slot.key));
          }
        }
      }
      if (auto delta = delta_for(view, slot, uncovered)) {
        committed.batch.push_back(std::move(*delta));
      }
    }
    committed.batch.push_back(KeyDelta{.kind = KeyDelta::Kind::kUniquifier,
                                       .address = tx.nonce.address,
                                       .expiry = tx.nonce.expiry,
                                       .nonce = tx.nonce.nonce});
    for (size_t a = 0; a < kAddresses; ++a) {
      committed.transferred[a] = view.transfer[a].value_or(0);
    }
    return committed;
  }

  void step(Proposing &tx, ProposedBlock *proposed)
  {
    if (tx.state == Proposing::State::kRootPushed) {
      auto committed = tx.tx->commit();
      if (!committed.has_value()) {
        problems_.push_back(std::format("commit of transaction {} failed: {}",
                                        tx.id, committed.error()));
        return;
      }
      log_.push_back(std::format("  tx {} commits", tx.id));
      proposed->committed.push_back(as_validated(tx, tx.views.back()));
      tx.state = Proposing::State::kCommitted;
      return;
    }

    const size_t roll = rng_.below(100);
    const size_t depth = tx.views.size() - 1;
    if (tx.child_frames_left > 0 && roll < 60) {
      // A child frame finishes and pushes what it changed.
      --tx.child_frames_left;
      View view = tx.views.back();
      std::set<Slot> touched;
      const size_t operations = 1 + rng_.below(3);
      for (size_t i = 0; i < operations; ++i) {
        operate(tx, view, touched);
      }
      const std::vector<KeyDelta> batch = batch_for(view, touched);
      if (push_logged(tx, batch, "frame", proposed) == Pushed::kAccepted) {
        tx.views.push_back(std::move(view));
      }
      return;
    }
    if (depth > 0 && roll < 70) {
      // A frame fails after children of it pushed.
      const size_t popped = 1 + rng_.below(depth);
      tx.tx->rollback_to_savepoint(static_cast<int>(depth - popped));
      tx.views.resize(tx.views.size() - popped);
      log_.push_back(std::format("  tx {} pops {}", tx.id, popped));
      return;
    }

    const size_t ending = rng_.below(100);
    if (ending < 12) {
      tx.tx->abort();
      tx.state = Proposing::State::kAborted;
      log_.push_back(std::format("  tx {} aborts", tx.id));
      return;
    }
    const KeyDelta nonce{.kind = KeyDelta::Kind::kUniquifier,
                         .address = tx.nonce.address,
                         .expiry = tx.nonce.expiry,
                         .nonce = tx.nonce.nonce};
    if (ending < 24) {
      // The root frame reverts: the body is discarded and only the nonce is
      // committed (SystemCallHandler::commit_body_discarded).
      tx.tx->rollback_to_savepoint(0);
      tx.views.resize(1);
      if (push_logged(tx, {nonce}, "discards its body and pushes", proposed) ==
          Pushed::kAccepted) {
        tx.state = Proposing::State::kRootPushed;
      }
      else {
        tx.tx->abort();
        tx.state = Proposing::State::kAborted;
      }
      return;
    }
    // The root frame finishes: it pushes every delta of the transaction again,
    // with whatever it changed itself, and the nonce.
    View view = tx.views.back();
    std::set<Slot> touched;
    const size_t operations = rng_.below(3) + (depth == 0 ? 1 : 0);
    for (size_t i = 0; i < operations; ++i) {
      operate(tx, view, touched);
    }
    for (auto const &slot : all_slots()) {
      touched.insert(slot);
    }
    std::vector<KeyDelta> batch = batch_for(view, touched);
    batch.push_back(nonce);
    if (push_logged(tx, batch, "root", proposed) == Pushed::kAccepted) {
      tx.views.push_back(std::move(view));
      tx.state = Proposing::State::kRootPushed;
    }
    else {
      tx.tx->abort();
      tx.state = Proposing::State::kAborted;
    }
  }

  Chain &chain_;
  BlockHeight height_;
  Rng &rng_;
  const Shape &shape_;
  std::vector<UsedNonce> &used_nonces_;
  uint64_t &next_nonce_;
  std::vector<std::string> &log_;
  OpenBlock block_;
  std::map<std::pair<size_t, size_t>, QueueBase> queue_bases_;
  size_t entry_sequence_ = 0;
  std::vector<std::string> problems_;
};

//
// A validator.
//

// Replays [proposed] on [chain], taking the lock and commit steps of its
// transactions in a random order. Returns what went wrong.
std::vector<std::string>
validate(Chain &chain, BackgroundCommitWorker &worker, BlockHeight height,
         const ProposedBlock &proposed, Rng &rng, std::vector<std::string> &log)
{
  OpenBlock block(chain, worker, height,
                  BlockExecutionMode::kBlockExecutionModeValidation);

  std::vector<size_t> steps;
  for (size_t i = 0; i < proposed.committed.size(); ++i) {
    steps.push_back(i);
    steps.push_back(i);
  }
  rng.shuffle(steps);

  std::string order;
  std::vector<std::unique_ptr<InvokeTX>> txs(proposed.committed.size());
  std::array<int64_t, kAddresses> transferred{};
  for (size_t i : steps) {
    auto const &committed = proposed.committed[i];
    if (txs[i] == nullptr) {
      order += std::format(" lock{}", committed.id);
      txs[i] = block.begin_transaction();
      std::vector<KeyDelta> batch = committed.batch;
      rng.shuffle(batch);
      for (auto &delta : batch) {
        if (delta.kind != KeyDelta::Kind::kQueue) {
          continue;
        }
        auto &consume = delta.queue.consume;
        decltype(&consume.current_block_consumed()) current = nullptr;
        if (consume.status() == RetrocausalQueueConsume::kRcqConsume) {
          current = &consume.delta()->current_block_consumed;
        }
        else if (consume.status() ==
                 RetrocausalQueueConsume::kRcqReplaceConsume) {
          current = &consume.current_block_consumed();
        }
        if (current != nullptr) {
          std::vector<QueueEntry> consumed(current->begin(), current->end());
          rng.shuffle(consumed);
          *current = {consumed.begin(), consumed.end()};
        }
      }
      std::string why;
      if (push(*txs[i], batch, false, &why) != Pushed::kAccepted) {
        log.push_back("  validator:" + order);
        return {std::format(
            "a validator could not take the locks of transaction {}, which "
            "the proposer committed: {}",
            committed.id, why)};
      }
    }
    else {
      order += std::format(" commit{}", committed.id);
      if (auto r = txs[i]->commit(); !r.has_value()) {
        log.push_back("  validator:" + order);
        return {std::format("a validator could not commit transaction {}: {}",
                            committed.id, r.error())};
      }
      for (size_t a = 0; a < kAddresses; ++a) {
        transferred[a] += committed.transferred[a];
      }
    }
  }
  txs.clear();

  auto problems = block.finish(transferred);
  log.push_back(
      std::format("  validator:{}, state {}", order, digest(chain.tip())));
  if (problems.empty() && chain.tip() != proposed.hash) {
    problems.emplace_back(
        "a validator reached a different state than the proposer");
  }
  return problems;
}

//
// Deltas for the scripted blocks.
//

KeyDelta
bytes_at(size_t address_index, size_t key_index, size_t length)
{
  return KeyDelta{.kind = KeyDelta::Kind::kBytes,
                  .address = address_index,
                  .key = key_index,
                  .length = length,
                  .fill = 0x17};
}

KeyDelta
deletion_at(size_t address_index, size_t key_index)
{
  return KeyDelta{.kind = KeyDelta::Kind::kDelete,
                  .address = address_index,
                  .key = key_index};
}

// A queue delta that appends one single-byte entry per tag.
KeyDelta
insert_at(size_t address_index, size_t key_index,
          std::initializer_list<uint8_t> tags)
{
  KeyDelta delta{.kind = KeyDelta::Kind::kQueue,
                 .address = address_index,
                 .key = key_index};
  for (uint8_t tag : tags) {
    delta.queue.insert.added_entries.push_back(QueueEntry{tag});
  }
  return delta;
}

// A replay nonce charged to address 0, which can always pay for it.
KeyDelta
nonce_at(uint64_t nonce)
{
  return KeyDelta{.kind = KeyDelta::Kind::kUniquifier,
                  .address = 0,
                  .expiry = kFirstHeight + 1,
                  .nonce = nonce};
}

// The entry at the head of the current block's part of a queue, if hogdb
// serves one: what a transaction that peeks at the queue is handed
// (RetrocausalQueueItem::get_next_item, for a queue with nothing stored).
std::optional<QueueEntry>
concurrent_head(OpenBlock &block, size_t address_index, size_t key_index)
{
  auto read =
      block.get().get_concurrent_rcq_entry(data_key(address_index, key_index),
                                           0);
  CHECK(read.has_value());
  if (!read->has_value()) {
    return std::nullopt;
  }
  return QueueEntry((*read)->begin(), (*read)->end());
}

// Address 1 holds [balance] and, at its first key, a 40-byte bytestring for
// which it paid 12400.
Genesis
bytestring_whose_owner_holds(int64_t balance)
{
  Genesis genesis;
  genesis.balance[1] = balance;
  genesis.items[1][0] =
      StoredItem{.type = StoredItem::Type::kBytes, .length = 40};
  return genesis;
}

struct Totals {
  size_t blocks = 0;
  size_t transactions = 0;
  size_t committed = 0;
  size_t pushes = 0;
  size_t conflicts = 0;
  size_t unaffordable = 0;
};

class ReplayTest : public testing::Test {
protected:
  AuthChangeSubscriptionManager subscription_manager_;
  BackgroundCommitWorker background_commit_worker_ =
      BackgroundCommitWorker(subscription_manager_, nullptr);
};

} // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage)
class BlockReplayTest : public ReplayTest,
                        public testing::WithParamInterface<RamdbBackend> {
protected:
  static constexpr BlockExecutionMode kProposal =
      BlockExecutionMode::kBlockExecutionModeProposal;
  static constexpr BlockExecutionMode kValidation =
      BlockExecutionMode::kBlockExecutionModeValidation;

  OpenBlock open(Chain &chain, BlockExecutionMode mode)
  {
    return OpenBlock(chain, background_commit_worker_, kFirstHeight, mode);
  }

  // Pushes [batch] as one subtransaction. why_ says why hogdb did not accept
  // it, if it did not.
  Pushed try_push(InvokeTX &tx, const std::vector<KeyDelta> &batch)
  {
    why_.clear();
    return push(tx, batch, false, &why_);
  }

  // Runs a transaction that pushes [batch] once and commits. It has to be
  // accepted.
  void commit_one(OpenBlock &block, const std::vector<KeyDelta> &batch)
  {
    auto tx = block.begin_transaction();
    ASSERT_EQ(try_push(*tx, batch), Pushed::kAccepted) << why_;
    ASSERT_TRUE(tx->commit().has_value());
  }

  static void expect_sound(const std::vector<std::string> &problems)
  {
    EXPECT_TRUE(problems.empty()) << testing::PrintToString(problems);
  }

  // Replays [batches] on a fresh chain the way a validator does: one
  // transaction each, in order, pushed whole and then committed. Every push
  // has to be accepted, and the block has to end in the state [proposed].
  void expect_replayable(const Genesis &genesis,
                         const std::vector<std::vector<KeyDelta>> &batches,
                         const StorageLongHash &proposed)
  {
    for (auto backend : TestRamdb::kBackends) {
      SCOPED_TRACE(
          std::format("validator {}", RustRamdb::backend_name(backend)));
      Chain chain(genesis, backend);
      OpenBlock block = open(chain, kValidation);
      for (size_t i = 0; i < batches.size(); ++i) {
        auto tx = block.begin_transaction();
        ASSERT_EQ(try_push(*tx, batches[i]), Pushed::kAccepted)
            << "a validator cannot take the locks of transaction " << i
            << ", which the proposer committed: " << why_;
        ASSERT_TRUE(tx->commit().has_value());
      }
      expect_sound(block.finish({}));
      EXPECT_EQ(chain.tip(), proposed)
          << "the validator reached a different state than the proposer";
    }
  }

  // Runs one transaction that a proposer executes as two pushes: [child], for
  // a frame that finished, and then [root], for the root frame, which carries
  // the transaction's final deltas. A validator executes the same transaction
  // as [root] alone.
  //
  // Whatever the proposer decides, a validator has to be able to follow:
  //   - a push refused for anything but a conflict fails the test, because
  //     these are the pushes of an honest executor;
  //   - if the root push conflicts, the proposer leaves the transaction out
  //     of its block, and there is nothing to replay;
  //   - otherwise a validator has to accept [root] and reach the proposer's
  //     state.
  //
  // Sets committed_ to whether the proposer committed the transaction.
  void run_two_pushes(const Genesis &genesis,
                      const std::vector<KeyDelta> &child,
                      std::vector<KeyDelta> root)
  {
    committed_ = false;
    root.push_back(nonce_at(1));

    Chain chain(genesis, GetParam());
    OpenBlock block = open(chain, kProposal);
    {
      auto tx = block.begin_transaction();
      ASSERT_EQ(try_push(*tx, child), Pushed::kAccepted) << why_;
      const Pushed pushed = try_push(*tx, root);
      ASSERT_NE(pushed, Pushed::kRefused)
          << "the proposer's root push was refused with an error an honest "
             "executor must never get: "
          << why_;
      if (pushed == Pushed::kAccepted) {
        ASSERT_TRUE(tx->commit().has_value());
        committed_ = true;
      }
      else {
        tx->abort();
      }
    }
    expect_sound(block.finish({}));
    if (committed_) {
      expect_replayable(genesis, {root}, chain.tip());
    }
  }

  // One transaction inserts an entry into a queue and commits. A second then
  // reads the head of that queue without consuming it, changes nothing, and
  // commits its nonce. A proposer sends hogdb nothing about the read
  // (ProposalModeData::observations_to_validate is empty). A validator lists
  // the entry the proposer's execution was handed in an observation-only
  // queue delta (InvocationFrame::try_acquire_frame_locks), which takes the
  // queue's lock.
  void run_insert_then_peek(bool exclusive)
  {
    const Genesis genesis;
    KeyDelta insert = insert_at(1, 0, {0xd4});
    insert.exclusive = exclusive;

    Chain chain(genesis, GetParam());
    OpenBlock block = open(chain, kProposal);
    commit_one(block, {insert, nonce_at(1)});
    const std::optional<QueueEntry> seen = concurrent_head(block, 1, 0);
    commit_one(block, {nonce_at(2)});
    if (HasFatalFailure()) {
      return;
    }
    expect_sound(block.finish({}));

    std::vector<KeyDelta> reader;
    if (seen.has_value()) {
      KeyDelta observation{.kind = KeyDelta::Kind::kQueue,
                           .address = 1,
                           .key = 0};
      observation.queue.observed_concurrent_entries.push_back(*seen);
      reader.push_back(std::move(observation));
    }
    reader.push_back(nonce_at(2));
    expect_replayable(genesis, {{insert, nonce_at(1)}, reader}, chain.tip());
  }

  // Whether the proposer of run_two_pushes committed its transaction.
  bool committed_ = false;
  std::string why_;
};

//
// What a queue change reserves.
//
// A transaction deletes the bytestring at a key in a frame that pushes (the
// child of a TryInvoke), and its root frame then inserts into a queue at that
// key. The key's owner holds 5000; the bytestring is priced 12400 and the
// queue that replaces it 12008, so the transaction ends up refunding its owner
// 392.
//
// In the proposer, the root push finds the transaction's own deletion at the
// key. A change of another type narrows to an exclusive one
// (ItemChange::narrow), and ExclusiveLock reserves a queue's price net of the
// item it replaces: max(12008 - 12400, 0) = 0. The proposer commits.
//
// A validator pushes the insert alone. Nothing makes it exclusive, and
// RetrocausalQueueLock reserves the queue's full price, 12008, because other
// transactions can share that lock and the refund for the replaced item may
// go to one of them. The owner cannot cover 12008, so the validator refuses a
// transaction that is in the block.
//
TEST_P(BlockReplayTest, QueueInsertAfterADeletionAnEarlierFramePushed)
{
  run_two_pushes(bytestring_whose_owner_holds(5000), {deletion_at(1, 0)},
                 {insert_at(1, 0, {0xa1})});
}

// The same after any other change of type: here the earlier frame overwrote
// the bytestring with a shorter one.
TEST_P(BlockReplayTest, QueueInsertAfterABytestringAnEarlierFramePushed)
{
  run_two_pushes(bytestring_whose_owner_holds(5000), {bytes_at(1, 0, 1)},
                 {insert_at(1, 0, {0xa1})});
}

// The same without a change of type. The earlier frame pushed the insert with
// the ExclusiveLock storage flag set, and the transaction cleared the flag
// before its root frame pushed. A change that follows an exclusive one stays
// exclusive, though not permanently so (#3006), and the validator, which sees
// only the unflagged push, takes the shared lock.
TEST_P(BlockReplayTest, QueueInsertPushedWithTheExclusiveFlagAndThenWithout)
{
  KeyDelta flagged = insert_at(1, 0, {0xa1});
  flagged.exclusive = true;
  run_two_pushes(bytestring_whose_owner_holds(5000), {flagged},
                 {insert_at(1, 0, {0xa1})});
}

// Control: an owner that can cover either reservation. Both sides commit and
// charge the same.
TEST_P(BlockReplayTest, QueueInsertAfterADeletionAnEarlierFramePushedRichOwner)
{
  run_two_pushes(bytestring_whose_owner_holds(kBalanceAtStart),
                 {deletion_at(1, 0)}, {insert_at(1, 0, {0xa1})});
  EXPECT_TRUE(committed_);
}

//
// What a later push of a queue may drop.
//
// A frame inserts an entry into a queue and consumes it again. What it pushes
// has no entry left to add and says only that the transaction consumes
// (RetrocausalQueueItem::get_delta leaves self-consumed entries out). The
// transaction then deletes the key and inserts into it again. That starts a
// fresh queue (retrocausal_queue_item_from_view), which has consumed nothing,
// so the root push carries an insert and no consume.
//
// RetrocausalQueueIt::narrow takes a later push without the consume of an
// earlier one for something no honest executor sends and fails it with
// kInvalidExecutorBehavior. That is not a conflict: the proposer's executor
// reports the transaction as unrecoverable.
//
TEST_P(BlockReplayTest, QueueRecreatedAfterAFrameConsumedItsOwnInsert)
{
  KeyDelta consumed{.kind = KeyDelta::Kind::kQueue, .address = 1, .key = 0};
  consumed.queue.consume.status(RetrocausalQueueConsume::kRcqConsume);
  run_two_pushes(Genesis{}, {consumed}, {insert_at(1, 0, {0xc3})});
  EXPECT_TRUE(committed_);
}

//
// Who may read a queue that is locked exclusively.
//
// A transaction that inserts into a queue with the ExclusiveLock storage flag
// set leaves the key in kFinalizedPermamentExclusiveLock, which refuses every
// later request for the key. ItemLock::get_concurrent_entry still serves the
// entry to other transactions of the block, which read without a lock.
//
// A proposer's transaction that reads the entry and writes nothing commits:
// it never asks for the key. A validator has to ask, to have the observation
// checked, and is refused. Had it asked first, the insert would have been
// refused instead.
//
TEST_P(BlockReplayTest, EntryInsertedUnderAnExclusiveLockPeekedAtByAnother)
{
  run_insert_then_peek(/*exclusive=*/true);
}

// Control: without the flag the observation shares the queue's lock.
TEST_P(BlockReplayTest, EntryInsertedWithoutAnExclusiveLockPeekedAtByAnother)
{
  run_insert_then_peek(/*exclusive=*/false);
}

// The same read by a transaction that consumes the entry in a TryInvoke
// child. The child's push asks for the queue and conflicts, so the child
// fails and the transaction goes on without the consume. What it read is
// recorded for the transaction, not for the frame, so the validator's push
// still lists it.
TEST_P(BlockReplayTest, EntryInsertedUnderAnExclusiveLockConsumedByAFailedFrame)
{
  const Genesis genesis;
  KeyDelta insert = insert_at(1, 0, {0xd4});
  insert.exclusive = true;

  Chain chain(genesis, GetParam());
  OpenBlock block = open(chain, kProposal);
  commit_one(block, {insert, nonce_at(1)});
  ASSERT_FALSE(HasFatalFailure());
  const std::optional<QueueEntry> seen = concurrent_head(block, 1, 0);
  {
    auto tx = block.begin_transaction();
    if (seen.has_value()) {
      KeyDelta consume{.kind = KeyDelta::Kind::kQueue, .address = 1, .key = 0};
      consume.queue.consume.status(RetrocausalQueueConsume::kRcqConsume);
      consume.queue.consume.delta()->current_block_consumed.push_back(*seen);
      ASSERT_EQ(try_push(*tx, {consume}), Pushed::kConflict) << why_;
    }
    ASSERT_EQ(try_push(*tx, {nonce_at(2)}), Pushed::kAccepted) << why_;
    ASSERT_TRUE(tx->commit().has_value());
  }
  expect_sound(block.finish({}));

  std::vector<KeyDelta> reader;
  if (seen.has_value()) {
    KeyDelta observation{.kind = KeyDelta::Kind::kQueue,
                         .address = 1,
                         .key = 0};
    observation.queue.observed_concurrent_entries.push_back(*seen);
    reader.push_back(std::move(observation));
  }
  reader.push_back(nonce_at(2));
  expect_replayable(genesis, {{insert, nonce_at(1)}, reader}, chain.tip());
}

INSTANTIATE_TEST_SUITE_P(Proposers, BlockReplayTest,
                         testing::ValuesIn(TestRamdb::kBackends),
                         TestRamdb::param_name);

// NOLINTNEXTLINE(misc-use-internal-linkage)
class RandomBlockReplayTest : public ReplayTest,
                              public testing::WithParamInterface<uint64_t> {
protected:
  // The first proposer records the state at each height. The others must
  // reach the same states from the same seed.
  bool run_case(uint64_t seed, const Shape &shape, RamdbBackend backend,
                std::vector<StorageLongHash> &hashes, Totals *totals)
  {
    Rng rng(seed);
    std::vector<std::string> log;
    const Genesis genesis = random_genesis(rng, shape);
    log.push_back(describe(genesis));
    Chain proposer_chain(genesis, backend);
    // Start with the proposer's backend so each validator gets each
    // shuffled schedule once across the runs of this seed.
    auto validators = TestRamdb::kBackends;
    std::ranges::rotate(validators, std::ranges::find(validators, backend));
    std::vector<std::unique_ptr<Chain>> validator_chains;
    validator_chains.reserve(validators.size());
    for (auto validator : validators) {
      validator_chains.push_back(std::make_unique<Chain>(genesis, validator));
    }
    std::vector<UsedNonce> used_nonces;
    uint64_t next_nonce = 1;

    auto fail = [&](const std::vector<std::string> &problems) {
      std::string report;
      for (auto const &problem : problems) {
        report += "\n  " + problem;
      }
      std::string trace;
      for (auto const &line : log) {
        trace += "\n" + line;
      }
      ADD_FAILURE() << "seed " << seed << ":" << report << "\nsteps:" << trace;
      return false;
    };

    for (size_t b = 0; b < shape.blocks; ++b) {
      const BlockHeight height = kFirstHeight + b;
      log.push_back(std::format("block at height {}", height));
      ProposedBlock proposed;
      {
        Proposer proposer(proposer_chain, background_commit_worker_, height,
                          rng, shape, used_nonces, next_nonce, log);
        if (auto problems = proposer.run(&proposed); !problems.empty()) {
          return fail(problems);
        }
      }
      if (b == hashes.size()) {
        hashes.push_back(proposed.hash);
      }
      else if (proposed.hash != hashes[b]) {
        return fail({"expected proposer state " + digest(hashes[b])});
      }
      ++totals->blocks;
      totals->transactions += proposed.transactions;
      totals->committed += proposed.committed.size();
      totals->pushes += proposed.pushes;
      totals->conflicts += proposed.conflicts;
      totals->unaffordable += proposed.unaffordable;
      for (size_t i = 0; i < validator_chains.size(); ++i) {
        SCOPED_TRACE(std::format("validator {}",
                                 RustRamdb::backend_name(validators[i])));
        if (auto problems =
                validate(*validator_chains[i], background_commit_worker_,
                         height, proposed, rng, log);
            !problems.empty()) {
          return fail(problems);
        }
      }
    }
    return true;
  }

  // Runs a batch of cases: by default kCasesPerBatch of them, with the seeds
  // GetParam() * 1'000'000 and up. HOGD_RANDOM_BLOCK_CASES sets another count
  // and HOGD_RANDOM_BLOCK_FIRST_SEED moves the first seed up by that much, to
  // search further from the command line. A failure prints its seed and
  // every step of the case; three failures end the batch.
  void run_batch(const Shape &shape)
  {
    size_t cases = kCasesPerBatch;
    uint64_t first_seed = GetParam() * 1'000'000;
    // NOLINTBEGIN(concurrency-mt-unsafe)
    if (const char *text = std::getenv("HOGD_RANDOM_BLOCK_CASES")) {
      cases = std::strtoull(text, nullptr, 10);
    }
    if (const char *text = std::getenv("HOGD_RANDOM_BLOCK_FIRST_SEED")) {
      first_seed += std::strtoull(text, nullptr, 10);
    }
    // NOLINTEND(concurrency-mt-unsafe)

    Totals totals;
    size_t failed = 0;
    for (uint64_t seed = first_seed; seed < first_seed + cases; ++seed) {
      std::vector<StorageLongHash> hashes;
      for (auto backend : TestRamdb::kBackends) {
        SCOPED_TRACE(
            std::format("proposer {}", RustRamdb::backend_name(backend)));
        if (!run_case(seed, shape, backend, hashes, &totals)) {
          ++failed;
          break;
        }
      }
      if (failed >= 3)
        break;
    }
    std::cout << std::format(
        "{} blocks, {} transactions, {} committed; {} pushes, {} conflicts, "
        "{} of them for a balance too small\n",
        totals.blocks, totals.transactions, totals.committed, totals.pushes,
        totals.conflicts, totals.unaffordable);
  }

private:
  static constexpr size_t kCasesPerBatch = 20;
};

// Each instance runs a batch of cases, so that a crash names its batch.
TEST_P(RandomBlockReplayTest, ValidatorsReachTheProposersState)
{
  run_batch(Shape{});
}

// The same with owners that cannot pay for much: what a transaction has to
// reserve then decides whether it is admitted.
TEST_P(RandomBlockReplayTest, ValidatorsReachTheProposersStateWithPoorOwners)
{
  run_batch(Shape{.poor_owners = true});
}

INSTANTIATE_TEST_SUITE_P(Batches, RandomBlockReplayTest,
                         testing::Range<uint64_t>(0, 4));

} // namespace hogd
