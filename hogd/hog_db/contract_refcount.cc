#include "hogd/hog_db/contract_refcount.h"

#include <atomic>
#include <cassert>

#include "hogd/base/types.h"
#include "hogd/hog_db/change_set.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "types.hh"

namespace hogd {

void
ContractRefcount::stage(const SHA256Hash &hash, ChangeSet &changes) const
{
  const int64_t delta = delta_.load(std::memory_order_relaxed);
  if (delta == 0) {
    return;
  }

  // Every -1 takes back a reference already counted, so this never wraps.
  const uint64_t count = base_ + static_cast<uint64_t>(delta);
  assert(delta > 0 ? count > base_ : count < base_);

  auto key = make_contract_refcount_key(hash);
  if (count == 0) {
    changes.remove(key);
  }
  else {
    changes.put(key, kContractRefcount, contract_refcount_to_bytes(count));
  }
}

} // namespace hogd
