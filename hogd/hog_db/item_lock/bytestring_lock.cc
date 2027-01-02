#include "hogd/hog_db/item_lock/bytestring_lock.h"

#include <cassert>

#include "db_conflict.hh"
#include "hogd/base/span.h" // IWYU pragma: keep
#include "hogd/base/types.h"
#include "hogd/hog_db/change_set.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"

namespace hogd {

HogDbStatus<int128_t>
BytestringLock::try_atomic_change_lock(const Bytes *before, const Bytes *after,
                                       const LockContext &ctx)
{
  auto bytes = bytestring_.value_view();
  assert(before == nullptr || before->value_view() == bytes);
  if (after != nullptr && after->value_view() != bytes) {
    return ctx.conflict(DbConflictCode::ValueMismatch);
  }
  return get_storage_cost_of_committed_value(ctx.cost_model);
}

HogDbStatus<void>
BytestringLock::stage_committed_changes(const LockContext &ctx,
                                        ChangeSet &changes) const
{
  auto key = make_contract_data_key(ctx.key);
  changes.put(key, kBytes, bytestring_.value_view());
  return {};
}

} // namespace hogd
