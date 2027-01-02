#pragma once

#include <array>
#include <cassert>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "address_auth.hh"
#include "auth_claim.hh"
#include "hogd/base/log.h"
#include "hogd/base/rc.h"
#include "hogd/base/rc_bytes.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/execution_mode.h"
#include "hogd/hog_exec/runtime/item/frame_item_key.h"
#include "hogd/hog_exec/runtime/item/item_view_type.h"
#include "retrocausal_queue.hh"
#include "storage_item.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/vec.h"
#include "x23/x23.h"

namespace hogd {

class SnapshotStorageItem;
class StorageSnapshotCache;

// Each of the item types has the following methods:
// get_delta()
//   Return the storage delta that would be produced if this item view commits
//   to the database.
// validate()
//   Validate the delta.  Called within set().  If validate() returns an error,
//   the set() call in the ItemView is a no-op.
// kItemType (static constant)
//   The type of the item view.

// Representing the internal state of a bytestring item.
class BytestringItem {
public:
  explicit BytestringItem(std::span<const uint8_t> bytes) : bytes_(bytes) {}

  std::span<const uint8_t> bytes() const { return bytes_.span(); }

  StorageDelta get_delta() const;
  [[nodiscard]] SyscallStatus<void> validate() const;

  constexpr static ItemViewType kItemType = ItemViewType::kBytestring;

private:
  // Frame copies share the bytes (#4303). Safe: they are never changed in
  // place.
  RcBytes bytes_;
};

// State of an item that is a nonnegative int
class NNIntItem {
public:
  StorageDelta get_delta() const;
  [[nodiscard]] SyscallStatus<void> validate() const;
  constexpr static ItemViewType kItemType = ItemViewType::kNNInt;

  std::optional<int128_xdr> base_value_;
  int128_xdr add_value_;
};

// State of an item that is a token balance
class NativeTokenBalanceItem : public NNIntItem {
public:
  constexpr static ItemViewType kItemType = ItemViewType::kNativeTokenBalance;
};

// Represent state of item that has been deleted.
class DeletedItem {
public:
  constexpr static StorageDelta get_delta()
  {
    return StorageDelta(StorageDeltaType::kDeltaTypeDelete);
  }

  [[nodiscard]] constexpr static SyscallStatus<void> validate() { return {}; }
};

// Represent state of an ItemView that has not been modified during
// the current transaction.
// Should never be created outside of ItemView, but might be
// read outside.
class UnmodifiedItem {
public:
  UnmodifiedItem() = default;
  explicit UnmodifiedItem(const SnapshotStorageItem &base_item)
    : base_item_(&base_item)
  {}

  UnmodifiedItem(UnmodifiedItem &&other) noexcept = default;
  UnmodifiedItem &operator=(UnmodifiedItem &&other) noexcept = default;
  UnmodifiedItem(UnmodifiedItem const &other) = default;
  UnmodifiedItem &operator=(UnmodifiedItem const &other) = default;

  static std::optional<StorageDelta>
  get_delta(std::span<QueueEntry const> observed_entries = {})
  {
    if (!observed_entries.empty()) {
      StorageDelta delta(StorageDeltaType::kDeltaTypeRetrocausalQueue);
      delta.retrocausal_queue().observed_concurrent_entries = {
          observed_entries.begin(), observed_entries.end()};
      return delta;
    }
    return std::nullopt;
  }

  // Populates base_item_ from the snapshot cache.  Answers with no coroutine
  // frame on a cache hit; only a miss allocates and suspends on the database.
  // Takes the frame key the caller already built and hashed for its frame
  // probe, so the cache probe reuses that hash rather than computing another.
  [[nodiscard]] x23::MaybeAsync<SystemStatus<void>>
  load(StorageSnapshotCache &snapshot_cache, FrameItemKey const &key) const;

private:
  // Miss path for load(): awaits the pending cache fill, then stores it.
  x23::Async<SystemStatus<void>> load_slow(
      x23::MaybeAsync<SystemStatus<const SnapshotStorageItem *>> pending) const;
  // Shared tail of both load() paths.
  [[nodiscard]] SystemStatus<void>
  store_loaded(SystemStatus<const SnapshotStorageItem *> const &r) const;

public:
  bool is_loaded() const { return base_item_ != nullptr; }

  const SnapshotStorageItem &base_item() const
  {
    CHECK_PTR(base_item_);
    return *base_item_;
  }

private:
  // Null until load() succeeds. A successful snapshot lookup is never null (a
  // negative lookup is an item with no type), so null means only "not loaded".
  mutable const SnapshotStorageItem *base_item_ = nullptr;
};

// Represent state of an item that is a retrocausal queue.
class RetrocausalQueueItem {
public:
  RetrocausalQueueItem(const SnapshotStorageItem &base_item) : base_(base_item)
  {}

  RetrocausalQueueItem(RetrocausalQueueItem &&other) noexcept = default;
  RetrocausalQueueItem &
  operator=(RetrocausalQueueItem &&other) noexcept = default;
  RetrocausalQueueItem(RetrocausalQueueItem const &other) = default;
  RetrocausalQueueItem &operator=(RetrocausalQueueItem const &other) = default;

  // A queue for a key this transaction deleted or overwrote. It starts empty
  // and sets replace on its delta, so HogDb consumes the committed queue's
  // past-block entries; that needs no snapshot here. [consumed_entries] are
  // the concurrent entries consumed before the key was replaced, which a
  // replacement must keep so they are not consumed twice. [base] need not be
  // loaded; load it before a read that next_read_needs_base_item().
  static RetrocausalQueueItem
  make_replacement_item(UnmodifiedItem base,
                        x23::Vec<QueueEntry> consumed_entries);

  // The key's committed item, which a replacement loads only when needed.
  UnmodifiedItem const &base() const { return base_; }

  // Whether the next read reaches concurrent entries without the snapshot
  // they come from. A replacement queue reads its own inserts before
  // concurrent entries, so it needs the snapshot only once those run out.
  bool next_read_needs_base_item() const
  {
    return !base_.is_loaded() &&
           get_next_self_entry(self_consumed_index_) == nullptr;
  }

  StorageDelta
  get_delta(std::span<QueueEntry const> observed_entries = {}) const;

  constexpr static ItemViewType kItemType = ItemViewType::kRetrocausalQueue;

  // Returns a pointer to the next entry to consume, or nullptr when there is
  // nothing to consume (empty read or per-tx cap reached); a ValidationFailure
  // on malformed replay data. The pointer aliases into owned storage (the
  // snapshot block, this item's self-insert delta, or the proposal/validation
  // observation buffer) and is valid until the next RCQ mutation -- callers
  // copy it into the syscall result before returning to the contract.
  [[nodiscard]] x23::Async<SystemStatus<const QueueEntry *>>
  get_next_item(ExecutionModeData &execution_mode_data, bool advance_cursor);

  // The block number the next get_next_item() searches past blocks from, or
  // nullopt when there are no past blocks to search: a replacement queue, or
  // a committed value that is not a queue. The search is a database read
  // unless the block cache already holds the answer.
  std::optional<uint64_t> past_block_lookup_index() const;

  [[nodiscard]] SyscallStatus<void> insert_entry(QueueEntry entry);

  uint32_t get_retrocausally_consumed_count() const
  {
    return locally_consumed_index_;
  }

private:
  explicit RetrocausalQueueItem(UnmodifiedItem base) : base_(std::move(base)) {}

  struct PastBlockCursor {
    uint64_t block_index;
    uint64_t partial_consume_quantity;
  };
  PastBlockCursor past_block_cursor() const;

  x23::MaybeAsync<SystemStatus<const RetrocausalQueueBlock *>>
  get_next_block(uint64_t search_start_index) const;

  [[nodiscard]] x23::MaybeAsync<SystemStatus<const QueueEntry *>>
  get_next_concurrent_entry(uint32_t index,
                            ExecutionModeData &execution_mode_data) const;

  // Proposal-mode miss path for the above: the only arm that reads the
  // database.  [proposal_data] aliases the caller's ExecutionModeData and must
  // outlive the call.
  [[nodiscard]] x23::Async<SystemStatus<const QueueEntry *>>
  get_next_concurrent_entry_proposing(uint32_t index,
                                      ProposalModeData &proposal_data) const;

  const QueueEntry *get_next_self_entry(uint32_t index) const;

  void construct_consume_delta();

  // Frame copies share the entries (#5312). Safe: an entry never changes once
  // added.
  using SharedEntries = std::vector<Rc<const QueueEntry>>;
  struct ConsumeDelta {
    RetrocausalQueuePastBlockConsumeDelta past_block_consume;
    SharedEntries current_block_consumed;
  };

  // The delta under construction. get_delta() encodes consume and replace as
  // the wire's RetrocausalQueueConsume.
  struct QueueDelta {
    x23::Ptr<ConsumeDelta> consume;
    SharedEntries added_entries;
    // Set for a key this transaction deleted or overwrote; consume then holds
    // only current-block entries.
    bool replace = false;
  };
  QueueDelta queue_delta_{};

  // Can't overflow locally_consumed_index_ in a uint16
  static_assert(std::numeric_limits<uint16_t>::max() >=
                kRetrocausalQueueBlockEntriesMaxLen);

  // count of entries consumed that were inserted by this transaction
  uint16_t self_consumed_index_ = 0;
  // count of retrocausally consumed entries from other transactions
  uint16_t locally_consumed_index_ = 0;

  // For (in future PR) tracking storage costs
  uint32_t past_block_consumed_count_ = 0;

  // Always loaded, except for a replacement whose reads have not yet needed it.
  UnmodifiedItem base_;
};

class ReplayCacheItem {
public:
  ReplayCacheItem(Uniquifier consumed_uniquifier)
    : consumed_uniquifier_(consumed_uniquifier)
  {}

  ReplayCacheItem(ReplayCacheItem &&other) noexcept = default;
  ReplayCacheItem &operator=(ReplayCacheItem &&other) noexcept = default;
  ReplayCacheItem(ReplayCacheItem const &other) = default;
  ReplayCacheItem &operator=(ReplayCacheItem const &other) = default;

  StorageDelta get_delta() const;
  [[nodiscard]] constexpr static SyscallStatus<void> validate() { return {}; }

  constexpr static ItemViewType kItemType = ItemViewType::kReplayCache;

private:
  Uniquifier consumed_uniquifier_;
};

class AddressAuthDataItem {
public:
  AddressAuthDataItem()
    : internal_auth_data_(std::make_unique<InternalAuthData>())
  {}

  AddressAuthDataItem(AddressAuthDataItem const &other)
    : internal_auth_data_(
          std::make_unique<InternalAuthData>(*other.internal_auth_data_))
  {}
  AddressAuthDataItem(AddressAuthDataItem &&other) noexcept = default;

  AddressAuthDataItem &
  operator=(AddressAuthDataItem &&other) noexcept = default;
  AddressAuthDataItem &operator=(AddressAuthDataItem const &other);

  StorageDelta get_delta() const;

  constexpr static ItemViewType kItemType = ItemViewType::kAddressAuthData;

  void change_public_key(uint32_t key_index, PublicKeyConfigOpt new_key)
  {
    assert(internal_auth_data_);
    assert(key_index < kMaxSigners);
    internal_auth_data_->pk_changes_[key_index] =
        make_rc<const PublicKeyConfigOpt>(std::move(new_key));
  }

  // The pending change to signer key_index, or nullptr if there is none.
  PublicKeyConfigOpt const *public_key_change(uint32_t key_index) const
  {
    assert(internal_auth_data_);
    assert(key_index < kMaxSigners);
    return internal_auth_data_->pk_changes_[key_index].get();
  }

  void set_required_weight(Weight w)
  {
    assert(internal_auth_data_);
    internal_auth_data_->required_weight_ = w;
  }

private:
  struct InternalAuthData {
    // Indexed by signer; null for no change. Frame copies share the keys
    // (#5111), which are never changed in place.
    std::array<Rc<const PublicKeyConfigOpt>, kMaxSigners> pk_changes_;
    std::optional<Weight> required_weight_;
  };
  std::unique_ptr<InternalAuthData> internal_auth_data_;
};

// The OutboundQueueInsert calls a contract has made in the transaction so far
// and not discarded. The delta carries this running total: each push replaces
// the previous one, and a frame that aborts takes its inserts with it.
class OutboundQueueItem {
public:
  explicit OutboundQueueItem(uint32_t inserts) : inserts_(inserts) {}

  uint32_t inserts() const { return inserts_; }

  StorageDelta get_delta() const;

  constexpr static ItemViewType kItemType = ItemViewType::kOutboundQueue;

private:
  uint32_t inserts_;
};

// Maintain the modifications of one InvocationFrame to one address.
// Provides for a transaction a locally consistent view of a storage item,
// with modifications to the item up to that point in the transaction applied to
// it.
class ItemView {
public:
  ItemView() : delta_args_(UnmodifiedItem()) {}

  ItemView(ItemView &&other) noexcept = default;
  ItemView &operator=(ItemView &&other) noexcept = default;
  ItemView(ItemView const &other) = default;
  ItemView &operator=(ItemView const &other) = default;

  // Returns a pointer to the item view if it is of the given type,
  // otherwise returns nullptr.
  //
  // Some types, like the NNInt, use a validate() method to ensure
  // that no bad data is written.  For those types, to make sure that
  // we do not forget to validate, we return a const pointer
  // and thus force the caller to go through the set() method
  // to modify the item.
  //
  // However, some data types, like the RetrocausalQueueItem, are
  // nontrivially costly to copy.  The ItemView*s that are returned from
  // InvocationFrameStack::get_item_view() are already copy-on-write (within a
  // frame), so it is safe to modify them without worrying about frame reverts.
  // It's still required to go through the set() method to change the type.
  // These types cannot have a validate() method, as that nonconst interface
  // does not allow us to statically enforce that the validate is called.
  template<typename ItemType> auto *get()
  {
    if constexpr (requires(ItemType const &item) { item.validate(); }) {
      return std::holds_alternative<ItemType>(delta_args_)
                 ? const_cast<const ItemType *>(
                       &std::get<ItemType>(delta_args_))
                 : nullptr;
    }
    else {
      return std::holds_alternative<ItemType>(delta_args_)
                 ? &std::get<ItemType>(delta_args_)
                 : nullptr;
    }
  }

  // Replaces the pending write. The view's storage flags are left as they
  // are: only set_flags() changes them.
  template<typename ItemType>
  [[nodiscard]] SyscallStatus<void> set(ItemType item)
  {
    if constexpr (requires(ItemType const &i) { i.validate(); }) {
      if (auto validate_result = item.validate(); !validate_result) {
        // Validation check asserts that the written item type is well-formed.
        return validate_result;
      }
    }

    // We no longer check the type of the input item against the current item.
    // That would require reading from the database, and we cannot do that
    // if we want to allow lazy loading of items.  Implicitly, this means
    // that we allow a write to overwrite the previous type.
    // If the caller cares about checking the type, they should do the check
    // explicitly (this already happens in several of the syscall handlers).
    //
    // We do not perform the check against types other than UnmodifiedItem,
    // as that would create a discrepancy in behavior between the case where
    // the item was written earlier in the transaction and when it was read from
    // snapshot. (following the principle of "sequential contracts should look
    // as normal as possible" when running in a try_invoke/queue loop)

    delta_args_.emplace<ItemType>(std::move(item));
    return {};
  }

  // Whether this view holds a write: a value, a deletion, or a queue change.
  // A view that has only been read (UnmodifiedItem) does not.
  bool has_pending_write() const
  {
    return !std::holds_alternative<UnmodifiedItem>(delta_args_);
  }

  // The storage flags every delta from this view carries. None until
  // set_flags() adds some.
  StorageDeltaFlagSet flags() const { return flags_; }

  // Adds flags (a bitwise OR). Flags attach to a pending write, so this fails
  // on a view that has not been written.
  [[nodiscard]] SyscallStatus<void> set_flags(StorageDeltaFlagSet flags)
  {
    if (!has_pending_write()) {
      return SyscallError{
          SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput};
    }
    flags_ |= flags; // NOLINT(bugprone-signed-bitwise)
    return {};
  }

  // Removes every flag. A view without a pending write has none to remove.
  void clear_flags() { flags_ = std::to_underlying(StorageDeltaFlags::None); }

  std::pair<std::optional<StorageDelta>, StorageDeltaFlagSet>
  get_delta(std::span<QueueEntry const> observed_entries = {}) const;

  void sync_retrocausally_consumed(RetrocausalQueueItem const &item)
  {
    retrocausally_consumed_count_ = item.get_retrocausally_consumed_count();
  }

  uint32_t get_retrocausally_consumed_count() const
  {
    return retrocausally_consumed_count_;
  }

private:
  std::variant<UnmodifiedItem, DeletedItem, BytestringItem, NNIntItem,
               NativeTokenBalanceItem, RetrocausalQueueItem, ReplayCacheItem,
               AddressAuthDataItem, OutboundQueueItem>
      delta_args_;
  StorageDeltaFlagSet flags_ = std::to_underlying(StorageDeltaFlags::None);

  // There is a niche edge case, in which a contract deletes a queue and then
  // recreates it. In this case we need to know how which entries were
  // retrocausally consumed before the queue was deleted. Otherwise we could
  // double consume an entry, i.e. before and after the queue was deleted. We
  // need the actual entries, not just the count, in order to construct the
  // final delta, but we can fetch those from the snapshot storage item.
  uint32_t retrocausally_consumed_count_ = 0;
};

} // namespace hogd
