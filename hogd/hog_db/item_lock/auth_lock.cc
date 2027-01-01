#include "hogd/hog_db/item_lock/auth_lock.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <span>
#include <tuple>
#include <utility>

#include "address_auth.hh"
#include "auth_claim.hh"
#include "db_conflict.hh"
#include "types.hh"

#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/container/merkle/allocator.h"
#include "hogd/hog_db/change_set.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "x23/serialize.h"
#include "x23/testlock.h"

namespace hogd {

AuthLock::AuthLock(AddressAuthData const *committed_row)
  : committed_row_(committed_row),
    writes_row_(AuthDataItem{}.writes_row(committed_row)),
    active_keys_(AuthDataItem{}.count_active_keys(committed_row))
{}

AuthLock *
AuthLock::make_in(ValueArena &arena, AddressAuthData const *committed_row)
{
  void *p = arena.alloc_bytes(sizeof(AuthLock), alignof(AuthLock));
  return new (p) AuthLock(committed_row);
}

AuthLock *
AuthLock::copy_into(ValueArena &arena) const
{
  // Only admission has run: commit_change() runs on the copy.
  CHECK(!committed_);
  auto *copy = make_in(arena, committed_row_);
  copy->locked_ = locked_;
  return copy;
}

int128_t
AuthLock::committed_cost(const StorageCostModel &cost_model) const
{
  return writes_row_ ? cost_model.get_auth_data_cost(active_keys_) : 0;
}

std::span<const std::byte>
AuthLock::write_row(const AuthDataItem &item, const LockContext &ctx) const
{
  // XDR lays a struct out as its fields in order, so serializing the fields
  // one by one writes the row without copying its keys into a new one.
  static_assert(std::tuple_size_v<AddressAuthData> == 3);
  static_assert(x23::detail::xdr_size_bounds<AddressAuthData>().max_ <=
                    ValueArena::kPerThreadAllocLength,
                "an auth row must fit in one arena chunk");
  static const PublicKeyConfigOpt kNoKey;
  auto key = [&](size_t i) -> PublicKeyConfigOpt const & {
    if (item.pk_changes_[i].has_value()) {
      // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
      return item.pk_changes_[i].value();
    }
    return committed_row_ != nullptr ? committed_row_->public_keys[i] : kNoKey;
  };
  // A missing row is created with kDefaultNewAddressRequiredWeight unless the
  // change writes a threshold.
  decltype(AddressAuthData::required_weight) weight =
      item.required_weight_change_.value_or(
          committed_row_ != nullptr ? committed_row_->required_weight
                                    : Weight{kDefaultNewAddressRequiredWeight});
  // Stamped with the committing block's height, so readers can tell a row
  // newer than the height their query was accepted for (issue #1725).
  decltype(AddressAuthData::last_written_height) height = ctx.block_height;
  auto serialized = [&]<size_t... I>(std::index_sequence<I...>) {
    return x23::serialize(key(I)..., weight, height);
  }(std::make_index_sequence<kMaxSigners>{});
  CHECK_PTR(ctx.arena);
  return ctx.arena->alloc_copy(
      std::as_bytes(std::span(serialized.data(), serialized.size())));
}

AddressAuthData
AuthLock::written_row() const
{
  CHECK(!written_row_.empty());
  AddressAuthData row;
  auto read = x23::try_deserialize(
      &row, x23::BufViewEnd(std::span(reinterpret_cast<const uint8_t *>(
                                          written_row_.data()),
                                      written_row_.size())));
  CHECK(read.has_value());
  return row;
}

HogDbStatus<int128_t>
AuthLock::try_atomic_change_lock(const PointerItem<AuthDataItem> *before,
                                 const PointerItem<AuthDataItem> *after,
                                 const LockContext &ctx)
{

  std::unique_lock<x23::TestLock> ul(lock_);
  if (locked_ && before == nullptr) {
    return ctx.conflict(DbConflictCode::ExclusiveLockDenied);
  }

  if (after != nullptr) {
    // Refused before the lock is taken, so a rejected transaction leaves the
    // address open to the next one in the block.
    if (after->get()->introduces_duplicate_signer(committed_row_)) {
      return ctx.conflict(DbConflictCode::DuplicateSigner);
    }
    locked_ = true;
  }
  else {
    locked_ = false;
  }

  size_t keys = 0;
  // count number of keys created by after
  for (size_t i = 0; i < kMaxSigners; ++i) {
    if (after != nullptr && after->get()->pk_changes_[i].has_value()) {
      // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
      auto const &change = after->get()->pk_changes_[i].value();
      if (change ||
          (committed_row_ != nullptr && committed_row_->public_keys[i])) {
        keys++;
      }
    }
    else {
      if (committed_row_ != nullptr && committed_row_->public_keys[i]) {
        keys++;
      }
    }
  }

  bool writes = after != nullptr ? after->get()->writes_row(committed_row_)
                                 : committed_row_ != nullptr;
  return writes ? ctx.cost_model->get_auth_data_cost(keys) : 0;
}

int128_t
AuthLock::commit_change(bool did_finalize, int128_t snapshot_cost,
                        PointerItem<AuthDataItem> &after,
                        const LockContext &ctx)
{
  std::unique_lock<x23::TestLock> ul(lock_);
  CHECK(locked_);
  // No transaction can take the lock once one has committed (see
  // try_atomic_change_lock), so the row is written once.
  CHECK(!committed_);
  committed_ = true;

  const AuthDataItem &after_item = *after.get();

  // It's this kind of logic that prevents us from pulling the
  // did_finalize/snapshot logic out of the type-specific locks and into the
  // base ItemLock.
  int128_t previous_cost =
      did_finalize ? snapshot_cost : committed_cost(*ctx.cost_model);

  writes_row_ = after_item.writes_row(committed_row_);
  active_keys_ = after_item.count_active_keys(committed_row_);
  if (writes_row_) {
    written_row_ = write_row(after_item, ctx);
  }
  return committed_cost(*ctx.cost_model) - previous_cost;
}

HogDbStatus<void>
AuthLock::stage_committed_changes(const LockContext &ctx,
                                  ChangeSet &changes) const
{
  CHECK(ctx.key.is_address_auth_data());
  if (!writes_row_) {
    return {};
  }
  auto key = make_address_key(ctx.key.get_address(), Prefix::kAddressAuthData);
  changes.put(key, 0, written_row_);
  return {};
}

} // namespace hogd
