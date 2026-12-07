#include "hogd/hog_db/item_lock/contract_refcount_lock.h"

#include <atomic>
#include <cassert>

#include "hogd/base/types.h"
#include "hogd/hog_db/change_set.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"

namespace hogd {

HogDbStatus<void>
ContractRefcountLock::stage_committed_changes(const LockContext &ctx,
                                              ChangeSet &changes) const
{
  const int64_t delta = delta_.load(std::memory_order_relaxed);
  if (delta == 0) {
    return {};
  }

  // Every -1 takes back a reference already counted, so this never wraps.
  const uint64_t count = base_ + static_cast<uint64_t>(delta);
  assert(delta > 0 ? count > base_ : count < base_);

  auto key = make_contract_refcount_key(ctx.key.get_contract_code_hash());
  if (count == 0) {
    changes.remove(key);
  }
  else {
    changes.put(key, kContractRefcount, contract_refcount_to_bytes(count));
  }
  return {};
}

} // namespace hogd
