#pragma once

#include <atomic>
#include <cstdint>

#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"

namespace hogd {

class ChangeSet;

// A block's change to the refcount of one contract code hash: the
// Prefix::kContractRefcount row. No transaction locks it: a deployment's first
// commit at its address adds to it through LockContext::contract_refcount, and
// the lock stages the parent count plus the sum.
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

} // namespace hogd
