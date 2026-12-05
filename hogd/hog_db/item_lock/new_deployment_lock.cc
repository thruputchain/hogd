#include "hogd/hog_db/item_lock/new_deployment_lock.h"

#include <cassert>

#include "db_conflict.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/change_set.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "x23/serialize.h"

namespace hogd {

HogDbStatus<int128_t>
NewDeploymentLock::try_atomic_change_lock(const DeployedContractData *before,
                                          const DeployedContractData *after,
                                          const LockContext &ctx)
{
  assert(before == nullptr ||
         before->deployed_contract_hash() == deployed_contract_hash_);

  if (after != nullptr &&
      after->deployed_contract_hash() != deployed_contract_hash_) {
    return ctx.conflict(DbConflictCode::ValueMismatch);
  }

  return ctx.cost_model->get_deployment_cost(deployed_contract_hash_);
}

int128_t
NewDeploymentLock::commit_change(bool did_finalize, int128_t snapshot_cost,
                                 DeployedContractData & /*unused*/,
                                 const LockContext &ctx) const
{
  if (did_finalize) {
    return ctx.cost_model->get_deployment_cost(deployed_contract_hash_) -
           snapshot_cost;
  }
  return 0;
}

HogDbStatus<void>
NewDeploymentLock::stage_committed_changes(const LockContext &ctx,
                                           ChangeSet &changes) const
{
  CHECK(ctx.key.is_address_metadata());

  // A code hash's refcount is the number of metadata rows that name it, so it
  // moves only when this row changes from what the parent state holds. The
  // lock admits every transaction in the block that deploys this same hash to
  // this address, and stages once for all of them, so the count is taken here
  // rather than per transaction.
  auto parent = ctx.dao->read_address_metadata(ctx.key.get_address());
  if (!parent) {
    if (parent.error() != HogDbCode::kNotFound) {
      return parent.error();
    }
    changes.add_contract_refcount_delta(deployed_contract_hash_.hash, 1);
  }
  else if (parent->hash != deployed_contract_hash_.hash) {
    // The executor never redeploys an address, but if a row is overwritten
    // the counts must still follow it.
    changes.add_contract_refcount_delta(parent->hash, -1);
    changes.add_contract_refcount_delta(deployed_contract_hash_.hash, 1);
  }

  // Write deployed contract metadata (part of blockchain state).
  auto key = make_address_key(ctx.key.get_address(), Prefix::kAddressMetadata);
  auto serialized = x23::serialize(deployed_contract_hash_);
  changes.put(key, 0, serialized);
  return {};
}

} // namespace hogd
