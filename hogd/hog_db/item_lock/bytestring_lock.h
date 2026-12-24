#pragma once

#include <cstddef>
#include <cstring>
#include <memory>
#include <span>
#include <utility>

#include "hogd/base/types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "hogd/storage_cost/storage_cost_model.h"

namespace hogd {

class BytestringLock {
public:
  // Keeps the bytes in ctx.arena if it has one, else owns a copy of them
  // until publish().
  BytestringLock(const Bytes &change, const LockContext &ctx)
  {
    if (ctx.arena != nullptr) {
      bytestring_ = copy_for_publication(change, ctx);
      return;
    }
    auto bytestring = change.value_view();
    if (!bytestring.empty()) {
      owned_ = std::make_unique_for_overwrite<std::byte[]>(bytestring.size());
      std::memcpy(owned_.get(), bytestring.data(), bytestring.size());
    }
    bytestring_ = {owned_.get(), bytestring.size()};
  }

  // Copies the committing change's bytes into the block's arena.
  static std::span<const std::byte>
  copy_for_publication(const Bytes &change, const LockContext &ctx);

  // Switches to the arena copy under ItemLock's mutex, before readers stop
  // taking it, and returns the owned copy for the caller to free.
  std::unique_ptr<std::byte[]> publish(std::span<const std::byte> committed)
  {
    bytestring_ = committed;
    return std::move(owned_);
  }

  using change_type = Bytes;

  // On success, returns a (deterministic) upper bound on the storage cost
  // required to commit the after value. Is a no-op on failure.
  // If after is nullptr, the storage cost output should be ignored.
  HogDbStatus<int128_t> try_atomic_change_lock(const Bytes *before,
                                               const Bytes *after,
                                               const LockContext &ctx);

  int128_t get_storage_cost_of_committed_value(
      const StorageCostModel *cost_model) const noexcept
  {
    return cost_model->get_bytestring_cost(bytestring_.size());
  }

  int128_t commit_change(bool did_finalize, int128_t snapshot_cost,
                         Bytes & /*unused*/, const LockContext &ctx) const
  {
    if (did_finalize) {
      return ctx.cost_model->get_bytestring_cost(bytestring_.size()) -
             snapshot_cost;
    }
    return 0;
  }

  HogDbStatus<void> stage_committed_changes(const LockContext &ctx,
                                            ChangeSet &changes) const;

private:
  std::unique_ptr<std::byte[]> owned_;
  std::span<const std::byte> bytestring_;
};

static_assert(item_lock<BytestringLock>);

} // namespace hogd
