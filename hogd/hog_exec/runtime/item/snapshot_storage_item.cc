#include "hogd/hog_exec/runtime/item/snapshot_storage_item.h"

#include <cassert>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <variant>

#include "ffi_enums.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/item/database_proxy.h"
#include "retrocausal_queue.hh"
#include "rpc_types.hh"
#include "storage_item.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/corosync.h"

namespace hogd {

// alloc_copy() takes any bytestring: one always fits in a chunk.
static_assert(kBytestringCeilingLen <= ItemArena::kPerThreadAllocLength);

SnapshotStorageItem::SnapshotStorageItem(owned_variant owned,
                                         AddressAndKey addrkey,
                                         BlockID block_id,
                                         DatabaseProxy &db_proxy,
                                         ItemArena &arena)
  : addrkey_(std::move(addrkey)), entry_(place(std::move(owned), arena)),
    block_id_(block_id), db_proxy_(db_proxy)
{
  assert(&db_proxy_);
}

SnapshotStorageItem::arena_variant
SnapshotStorageItem::place(owned_variant owned, ItemArena &arena)
{
  return std::visit(
      [&arena](auto &&entry) -> arena_variant {
        using Entry = std::decay_t<decltype(entry)>;
        if constexpr (std::is_same_v<Entry, OwnedBytestring>) {
          const std::span<const std::byte> stored =
              arena.alloc_copy(std::as_bytes(std::span(entry.bytestring_)));
          return arena_variant{std::in_place_type<BytestringEntry>,
                               std::span(reinterpret_cast<const uint8_t *>(
                                             stored.data()),
                                         stored.size())};
        }
        else {
          return arena_variant{std::in_place_type<Entry>,
                               std::forward<decltype(entry)>(entry)};
        }
      },
      std::move(owned));
}

SystemStatus<SnapshotStorageItem::owned_variant>
SnapshotStorageItem::make_contract_key_variant(WireStorageItem item)
{
  switch (item.type()) {
  case StorageItemType::kItemTypeBytestring:
    return owned_variant{std::in_place_type<OwnedBytestring>,
                         std::move(item.bytestring())};
  case StorageItemType::kItemTypeNonnegativeInt:
  {
    return owned_variant{std::in_place_type<NNIntEntry>,
                         from_xdr(item.nnint())};
  }
  case StorageItemType::kItemTypeRetrocausalQueue:
    return owned_variant{std::in_place_type<RetrocausalQueueEntry>,
                         std::move(item.metadata())};
  case StorageItemType::kItemTypeReplayCacheData:
    return owned_variant{std::in_place_type<ReplayCacheEntry>};
  default:
    error("Unrecoverable: unsupported wire item type {} for ContractData key",
          static_cast<int>(item.type()));
    return SystemError{SystemErrorCode::Unrecoverable};
  }
}

SystemStatus<SnapshotStorageItem::owned_variant>
SnapshotStorageItem::make_variant(std::optional<WireStorageItem> item,
                                  StorageKey const &db_key)
{
  // handle different key types differently.  Under each one the cache serves,
  // a key the snapshot holds nothing under still maps to an entry.
  switch (db_key.key_type()) {
  case StorageKeyType::ContractData:
    if (!item) {
      return owned_variant{std::in_place_type<DeletedEntry>};
    }
    return make_contract_key_variant(std::move(*item));
  case StorageKeyType::FreeNativeTokenBalance:
    if (!item) {
      return owned_variant{std::in_place_type<NativeTokenBalanceEntry>, 0};
    }
    switch (item->type()) {
    case StorageItemType::kItemTypeNonnegativeInt:
      return owned_variant{std::in_place_type<NativeTokenBalanceEntry>,
                           from_xdr(item->nnint())};
    default:
      error("Unrecoverable: unsupported wire item type {} for "
            "FreeNativeTokenBalance key",
            static_cast<int>(item->type()));
      return SystemError{SystemErrorCode::Unrecoverable};
    }
  case StorageKeyType::AuthData:
    if (!item) {
      return owned_variant{std::in_place_type<DeletedEntry>};
    }
    switch (item->type()) {
    case StorageItemType::kItemTypeAuthData:
      return owned_variant{std::in_place_type<AddressAuthDataEntry>,
                           std::move(item->auth_data())};
    default:
      error("Unrecoverable: unsupported wire item type {} for AuthData key",
            static_cast<int>(item->type()));
      return SystemError{SystemErrorCode::Unrecoverable};
    }
  default:
    error("Unrecoverable: unsupported storage key type {}",
          static_cast<int>(db_key.key_type()));
    return SystemError{SystemErrorCode::Unrecoverable};
  }
}

x23::Async<SystemStatus<const RetrocausalQueueBlock *>>
SnapshotStorageItem::RetrocausalQueueEntry::get_next_block(
    DatabaseProxy &db_proxy, BlockID block_id, AddressAndKey const &addrkey,
    uint64_t search_start_index) const
{
  // If we've already queried for a block below search_start_index and that
  // search failed, then there's no reason to query the database again.
  if (block_number_upper_bound_ &&
      search_start_index >= *block_number_upper_bound_) {
    co_return nullptr;
  }

  auto it = blocks_.lower_bound(search_start_index);
  if (it != blocks_.end()) {
    co_return it->second.get();
  }

  // rcq_mtx_ is held by our caller across this suspension, so no other
  // coroutine observes the half-updated blocks_/upper-bound state below.
  auto db_res =
      co_await db_proxy.get_next_retrocausal_queue_block(block_id, addrkey,
                                                         search_start_index);
  if (!db_res.has_value()) {
    co_return db_res.error();
  }
  auto block = std::move(*db_res);

  if (!block) {
    // cache that there isn't a block above search_start_index
    assert(!block_number_upper_bound_ ||
           search_start_index < *block_number_upper_bound_);
    block_number_upper_bound_ = search_start_index;
    co_return nullptr;
  }

  const uint64_t block_number = block->block_number;
  auto ptr = std::make_unique<RetrocausalQueueBlock>(std::move(*block));
  auto const *out = ptr.get();
  blocks_[block_number] = std::move(ptr);
  co_return out;
}

x23::Async<SystemStatus<const RetrocausalQueueBlock *>>
SnapshotStorageItem::get_next_rcq_block(uint64_t search_start_block) const
{
  // This method is only valid for RCQ items
  if (!std::holds_alternative<RetrocausalQueueEntry>(entry_)) {
    co_return nullptr;
  }
  auto const &rcq = std::get<RetrocausalQueueEntry>(entry_);
  x23::CoroGuard g;
  co_await g(rcq_mtx_);
  auto res = co_await rcq.get_next_block(db_proxy_, block_id_, addrkey_,
                                         search_start_block);
  // Never `co_return` while holding the guard: ~CoroGuard would resume the
  // next waiter as a nested call on this stack (see rcq_mtx_).
  co_await g.reset_and_return(res);
  panic("unreachable");
}

x23::Async<SystemStatus<std::optional<QueueEntry>>>
SnapshotStorageItem::peek_concurrent_entry(uint32_t index) const
{
  using result_t = SystemStatus<std::optional<QueueEntry>>;
  x23::CoroGuard g;
  co_await g(rcq_mtx_);
  if (index < concurrent_queue_entries_.size()) {
    co_await g.reset_and_return(result_t{concurrent_queue_entries_[index]});
    panic("unreachable");
  }
  if (index != concurrent_queue_entries_.size()) [[unlikely]] {
    error("unrecoverable: bad get_concurrent_rcq_entry access");
    co_await g.reset_and_return(
        result_t{SystemError{SystemErrorCode::Unrecoverable}});
    panic("unreachable");
  }
  co_await g.reset_and_return(result_t{std::nullopt});
  panic("unreachable");
}

x23::Async<SystemStatus<void>>
SnapshotStorageItem::record_concurrent_entry(uint32_t index,
                                             QueueEntry entry) const
{
  x23::CoroGuard g;
  co_await g(rcq_mtx_);
  if (index == concurrent_queue_entries_.size()) {
    concurrent_queue_entries_.push_back(std::move(entry));
  }
  else if (concurrent_queue_entries_[index] != entry) [[unlikely]] {
    error("unrecoverable: mismatch in concurrent rcq return results");
    co_await g.reset_and_return(
        SystemStatus<void>{SystemError{SystemErrorCode::Unrecoverable}});
    panic("unreachable");
  }
  co_await g.reset_and_return(SystemStatus<void>{});
  panic("unreachable");
}

x23::Async<SystemStatus<Nondeterministic<std::optional<QueueEntry>>>>
SnapshotStorageItem::get_concurrent_rcq_entry(uint32_t index) const
{
  auto cached = co_await peek_concurrent_entry(index);
  if (!cached.has_value()) {
    co_return cached.error();
  }
  if (cached.value().has_value()) {
    co_return Nondeterministic<std::optional<QueueEntry>>{cached.value()};
  }

  // Deliberately read with the lock released, then reconcile: a racing load of
  // the same index issues a second RPC but must see the same answer, which the
  // mismatch check in record_concurrent_entry enforces.
  auto db_res =
      co_await db_proxy_.get_concurrent_retrocausal_queue_entry(block_id_,
                                                                addrkey_,
                                                                index);
  if (!db_res.has_value()) {
    co_return db_res.error();
  }
  auto entry = std::move(*db_res);
  if (entry.has_value()) {
    auto recorded = co_await record_concurrent_entry(index, *entry);
    if (!recorded.has_value()) {
      co_return recorded.error();
    }
  }
  co_return entry;
}

} // namespace hogd
