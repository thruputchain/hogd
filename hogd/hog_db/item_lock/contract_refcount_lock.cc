#include "hogd/hog_db/item_lock/contract_refcount_lock.h"

#include <atomic>
#include <limits>
#include <span>

#include "hogd/base/log.h"
#include "hogd/base/string.h"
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
  CHECK(ctx.key.is_contract_refcount());

  const int64_t delta = delta_.load(std::memory_order_relaxed);
  if (delta == 0) {
    return {};
  }

  const auto hash = ctx.key.get_contract_code_hash();
  const int128_t count = int128_t{base_} + delta;
  // Out of range is a hog_db bug; no transaction can cause it.
  if (count < 0 || count > int128_t{std::numeric_limits<uint64_t>::max()}) {
    error("contract refcount out of range: hash {} count {} delta {}",
          encode_hex(std::as_bytes(std::span(hash))), base_, delta);
    return HogDbError(HogDbCode::kInternal);
  }

  auto key = make_contract_refcount_key(hash);
  if (count == 0) {
    changes.remove(key);
  }
  else {
    changes.put(key, kContractRefcount,
                contract_refcount_to_bytes(static_cast<uint64_t>(count)));
  }
  return {};
}

} // namespace hogd
