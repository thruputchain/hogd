#pragma once

#include <atomic>
#include <cstdint>

#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"

namespace hogd {

class ChangeSet;

// A block's change to the refcount of one contract code hash: the
// Prefix::kContractRefcount row. No transaction locks it. A deployment adds to
// it, or to the hash it replaces, when its address first commits
// (NewDeploymentLock::commit_change), and the lock stages the parent count
// plus the sum.
class ContractRefcountLock {
public:
  explicit ContractRefcountLock(uint64_t base) : base_(base) {}

  // Relaxed: staging runs after every transaction in the block has committed.
  void add(int64_t delta)
  {
    delta_.fetch_add(delta, std::memory_order_relaxed);
  }

  HogDbStatus<void> stage_committed_changes(const LockContext &ctx,
                                            ChangeSet &changes) const;

private:
  // The parent state's count.
  const uint64_t base_;
  std::atomic<int64_t> delta_ = 0;
};

// The refcounts a deployment moves on its first commit at its address, worked
// out by BlockTX::commit_change from the parent state's row there.
struct DeploymentRefcounts {
  // The deployed hash's, unless the parent row already names that hash.
  ContractRefcountLock *added = nullptr;
  // The hash the parent row names, if it is another one.
  ContractRefcountLock *removed = nullptr;
};

} // namespace hogd
