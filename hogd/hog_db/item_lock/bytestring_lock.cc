#include "hogd/hog_db/item_lock/bytestring_lock.h"

#include <cassert>
#include <cstddef>
#include <span>

#include "db_conflict.hh"
#include "hogd/base/log.h"
#include "hogd/base/span.h"
#include "hogd/base/types.h"
#include "hogd/container/merkle/allocator.h"
#include "hogd/hog_db/change_set.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "storage_item.hh"

namespace hogd {

HogDbStatus<int128_t>
BytestringLock::try_atomic_change_lock(const Bytes *before, const Bytes *after,
                                       const LockContext &ctx)
{
  assert(before == nullptr || before->value_view() == bytestring_);
  if (after != nullptr && after->value_view() != bytestring_) {
    return ctx.conflict(DbConflictCode::ValueMismatch);
  }
  return get_storage_cost_of_committed_value(ctx.cost_model);
}

std::span<const std::byte>
BytestringLock::copy_for_publication(const Bytes &change,
                                     const LockContext &ctx)
{
  static_assert(kBytestringCeilingLen <= ValueArena::kPerThreadAllocLength,
                "a bytestring must fit in one arena chunk");
  CHECK_PTR(ctx.arena);
  return ctx.arena->alloc_copy(change.value_view());
}

HogDbStatus<void>
BytestringLock::stage_committed_changes(const LockContext &ctx,
                                        ChangeSet &changes) const
{
  auto key = make_contract_data_key(ctx.key);
  changes.put(key, kBytes, bytestring_);
  return {};
}

} // namespace hogd
