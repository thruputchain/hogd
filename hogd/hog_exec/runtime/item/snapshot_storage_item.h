#pragma once

#include <cassert>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "address_auth.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h" // IWYU pragma: keep
#include "hogd/container/merkle/allocator.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/item/item_view_type.h"
#include "retrocausal_queue.hh"
#include "rpc_types.hh"
#include "storage_item.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/corosync.h"
#include "x23/vec.h"

namespace hogd {

class DatabaseProxy;

// Where SnapshotStorageItems keep their bytestrings' bytes.
using ItemArena = BumpAllocator<std::byte, 64 * 1024>;

// The entries other transactions have put on one key's retrocausal queue in
// the block being executed, loaded lazily and shared by the block's
// transactions.
//
// Kept apart from SnapshotStorageItem because it does not depend on what the
// snapshot holds under the key: the key might be empty there, or have been
// deleted and then created as a queue this block.  A transaction that replaced
// the key reads these without fetching the key's committed value.
class ConcurrentQueueEntries {
public:
  ConcurrentQueueEntries(AddressAndKey addrkey, BlockID block_id,
                         DatabaseProxy &db_proxy);

  // Delete copy and move
  ConcurrentQueueEntries(const ConcurrentQueueEntries &) = delete;
  ConcurrentQueueEntries &operator=(const ConcurrentQueueEntries &) = delete;
  ConcurrentQueueEntries(ConcurrentQueueEntries &&) = delete;
  ConcurrentQueueEntries &operator=(ConcurrentQueueEntries &&) = delete;

  auto const &addrkey() const { return addrkey_; }

  // The entry at [index], read from hog_db unless already loaded this block.
  // Entries must be requested in order.
  [[nodiscard]] x23::Async<
      SystemStatus<Nondeterministic<std::optional<QueueEntry>>>>
  get_concurrent_rcq_entry(uint32_t index) const;

  // We must have already loaded up to count retrocausally consumed entries from
  // the db.
  x23::Vec<QueueEntry> get_retrocausally_consumed_entries(uint32_t count) const
  {
    const std::scoped_lock lock(mtx_);
    CHECK_LE(count, entries_.size());
    return {entries_.begin(), entries_.begin() + count};
  }

private:
  const AddressAndKey addrkey_;
  const BlockID block_id_;
  DatabaseProxy &db_proxy_;

  // Never held across the database read, so a plain mutex does.
  mutable std::mutex mtx_;
  mutable std::vector<QueueEntry> entries_;
};

// SnapshotStorageItem wraps a view of a database StorageItem,
// as it exists in the block's snapshot state,
// and provides lazy access to a RetrocausalQueue's past blocks.
class SnapshotStorageItem {
public:
  // Delete copy and move
  SnapshotStorageItem(const SnapshotStorageItem &) = delete;
  SnapshotStorageItem &operator=(const SnapshotStorageItem &) = delete;
  SnapshotStorageItem(SnapshotStorageItem &&) = delete;
  SnapshotStorageItem &operator=(SnapshotStorageItem &&) = delete;

  // A coroutine: lazily loads from hog_db under rcq_mtx_, which is a CoroLock,
  // so acquiring it suspends the caller instead of parking the thread.
  [[nodiscard]] x23::Async<SystemStatus<const RetrocausalQueueBlock *>>
  get_next_rcq_block(uint64_t search_start_block) const;

  RetrocausalQueueMetadata const &retrocausal_queue_metadata() const
  {
    CHECK(type() == ItemViewType::kRetrocausalQueue);
    return std::get<RetrocausalQueueEntry>(entry_).metadata();
  }

  std::optional<ItemViewType> type() const
  {
    return std::visit(
        [](auto &&arg) -> std::optional<ItemViewType> {
          if constexpr (requires(decltype(arg) item) { item.kItemType; }) {
            return arg.kItemType;
          }
          else {
            return std::nullopt;
          }
        },
        entry_);
  }

  std::span<const uint8_t> bytestring() const
  {
    assert(type() == ItemViewType::kBytestring);
    return std::get<BytestringEntry>(entry_).bytes_;
  }

  int128_t nnint() const
  {
    assert(type() == ItemViewType::kNNInt);
    return std::get<NNIntEntry>(entry_).base_value_;
  }

  int128_t native_token_balance() const
  {
    assert(type() == ItemViewType::kNativeTokenBalance);
    return std::get<NativeTokenBalanceEntry>(entry_).base_value_;
  }

  const AddressAuthData &auth_data() const
  {
    assert(type() == ItemViewType::kAddressAuthData);
    return std::get<AddressAuthDataEntry>(entry_).address_auth_data_;
  }

private:
  struct BytestringEntry {
    // In the arena make_variant() was given.
    std::span<const uint8_t> bytes_;
    constexpr static ItemViewType kItemType = ItemViewType::kBytestring;
  };

  struct NNIntEntry {
    const int128_t base_value_;
    constexpr static ItemViewType kItemType = ItemViewType::kNNInt;
  };

  // StorageSnapshotCache caches negative lookups as a DeletedEntry,
  // instead of a nullptr.
  struct DeletedEntry {};

  struct NativeTokenBalanceEntry {
    const int128_t base_value_;
    constexpr static ItemViewType kItemType = ItemViewType::kNativeTokenBalance;
  };

  struct AddressAuthDataEntry {
    AddressAuthData address_auth_data_;
    constexpr static ItemViewType kItemType = ItemViewType::kAddressAuthData;
  };

  class RetrocausalQueueEntry {
  public:
    RetrocausalQueueEntry(RetrocausalQueueMetadata metadata)
      : metadata_(std::move(metadata))
    {}
    RetrocausalQueueEntry() = default;

    // Non-copyable (owns unique_ptr blocks), but movable: make_variant builds
    // the entry and moves it into the (immovable) SnapshotStorageItem's entry_
    // during construction, before it is cached or accessed under rcq_mtx_.
    RetrocausalQueueEntry(RetrocausalQueueEntry const &) = delete;
    RetrocausalQueueEntry &operator=(RetrocausalQueueEntry const &) = delete;
    RetrocausalQueueEntry(RetrocausalQueueEntry &&) noexcept = default;
    RetrocausalQueueEntry &
    operator=(RetrocausalQueueEntry &&) noexcept = default;

    constexpr static ItemViewType kItemType = ItemViewType::kRetrocausalQueue;

    RetrocausalQueueMetadata const &metadata() const { return metadata_; }

    // only returns from past blocks.  The caller must hold rcq_mtx_ for the
    // whole call: this suspends on the database read with the lock held, which
    // a CoroLock (unlike a std::mutex) supports.
    [[nodiscard]] x23::Async<SystemStatus<const RetrocausalQueueBlock *>>
    get_next_block(DatabaseProxy &db_proxy, BlockID block_id,
                   AddressAndKey const &addrkey,
                   uint64_t search_start_index) const;

  private:
    // INVARIANT: These should only be modified while holding the rcq_mtx_ lock.
    // These are only lazily loaded from the db; as such, concurrent loads might
    // be interleaved in arbitrary ways, but will still return the same results.
    mutable std::map<uint64_t, std::unique_ptr<RetrocausalQueueBlock>> blocks_;
    // no need to repeatedly query for blocks above this number.
    mutable std::optional<uint64_t> block_number_upper_bound_ = std::nullopt;
    RetrocausalQueueMetadata metadata_;
  };

  struct ReplayCacheEntry {
    constexpr static ItemViewType kItemType = ItemViewType::kReplayCache;
  };

  using variant_type =
      std::variant<BytestringEntry, NNIntEntry, RetrocausalQueueEntry,
                   DeletedEntry, NativeTokenBalanceEntry, ReplayCacheEntry,
                   AddressAuthDataEntry>;

public:
  // Map what the database returned for a key to its entry variant: the wire
  // StorageItem, or nullopt when the snapshot holds nothing under the key.
  // Returns Unrecoverable for an unsupported/unexpected (key_type, item_type)
  // combination. Single source of truth for the mapping; the cache calls it
  // and surfaces the status before constructing the (immovable) item. A
  // bytestring's bytes are copied into [arena], which must outlive the item.
  static SystemStatus<variant_type>
  make_variant(std::optional<WireStorageItem> item, StorageKey const &db_key,
               ItemArena &arena);

  // Construct from an already-mapped entry (see make_variant).
  SnapshotStorageItem(variant_type entry, AddressAndKey addrkey,
                      BlockID block_id, DatabaseProxy &db_proxy);

private:
  static SystemStatus<variant_type>
  make_contract_key_variant(WireStorageItem item, ItemArena &arena);

  const AddressAndKey addrkey_;
  variant_type entry_;

  const BlockID block_id_;
  DatabaseProxy &db_proxy_;

  // Protects the RetrocausalQueueEntry contents.
  //
  // A CoroLock rather than a std::mutex because it is held across the
  // DatabaseProxy read in get_next_block, which suspends.  A std::mutex cannot
  // survive that on either count: the coroutine may resume on a different
  // thread than the one that locked it (unlocking a std::mutex from another
  // thread is UB), and because this item is shared between the concurrent
  // transactions of a block, a second transaction resuming on this thread would
  // block the whole worker waiting for a lock whose holder is parked on an RPC.
  // Acquiring a CoroLock suspends the waiter instead, so neither happens.
  //
  // Its holder releases it with `co_await g.reset_and_return(...)` and
  // never by letting ~CoroGuard run.  The destructor path calls CoroLock's
  // unlock(), which resumes the next waiter as a plain nested call on the
  // current stack; under contention that builds an unbounded
  // unlock->resume->unlock chain and overruns the thread stack.
  // reset_and_return hands the next waiter back from await_suspend instead, so
  // the resume is a symmetric transfer that reuses this frame rather than
  // stacking on it (cf. EventRPCContext::get_context_slow).
  mutable x23::CoroLock rcq_mtx_;
};

} // namespace hogd
