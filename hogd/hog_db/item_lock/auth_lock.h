#pragma once

#include <cstddef>
#include <span>
#include <type_traits>

#include "address_auth.hh"
#include "auth_claim.hh"
#include "hogd/base/types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/item_lock/pointer_lock.h"
#include "hogd/hog_db/status.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "x23/testlock.h"
#include "x23/vec.h"

namespace hogd {

// TODO(geoff): This version of the auth lock does not implement multiple
// transactions modifying the auth data in one block.  We can, and probably
// should, implement that eventually. However, before we lock down what the
// precise format of the auth data is, and how pieces of it other than the
// public keys are modified, I'm leaving this as the simple implementation.
// Getting the concurrent version right requires sufficiently complex, bugprone
// code that is difficult to change. Once we finalize what are all the ways to
// modify the auth data and the auth data's exact format, we can revisit this to
// implement a concurrent version.
class AuthLock {
public:
  using change_type = PointerItem<AuthDataItem>;

  // A lock on an address whose committed row is *committed_row, or that has
  // none if committed_row is null. The row must outlive the lock.
  explicit AuthLock(AddressAuthData const *committed_row);

  static AuthLock *make_in(ValueArena &arena,
                           AddressAuthData const *committed_row);
  AuthLock *copy_into(ValueArena &arena) const;

  HogDbStatus<int128_t>
  try_atomic_change_lock(const PointerItem<AuthDataItem> *before,
                         const PointerItem<AuthDataItem> *after,
                         const LockContext &ctx);
  int128_t commit_change(bool did_finalize, int128_t snapshot_cost,
                         PointerItem<AuthDataItem> &after,
                         const LockContext &ctx);
  HogDbStatus<void> stage_committed_changes(const LockContext &ctx,
                                            ChangeSet &changes) const;

  // The row the committed change writes, read back from the block's arena.
  AddressAuthData written_row() const;

  // Whether the committed changes leave a row to write. An address with no
  // committed row gets one only once a change registers a key or writes a
  // threshold; until then the lock is held, but nothing is written or charged.
  bool writes_row() const { return writes_row_; }

private:
  int128_t committed_cost(const StorageCostModel &cost_model) const;
  std::span<const std::byte> write_row(const AuthDataItem &item,
                                       const LockContext &ctx) const;

  AddressAuthData const *committed_row_;
  x23::TestLock lock_;
  bool locked_{false};
  bool committed_{false};
  // Describe the row an empty change would write until a change commits.
  bool writes_row_;
  size_t active_keys_;
  // The written row, serialized in the block's arena.
  std::span<const std::byte> written_row_;
};

static_assert(item_lock_unsized<AuthLock>);
static_assert(item_lock<PointerLock<AuthLock>>);
// Owns nothing, so a copy in the arena needs no destructor.
static_assert(std::is_trivially_destructible_v<AuthLock>);

} // namespace hogd
