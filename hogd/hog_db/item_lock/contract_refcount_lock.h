#pragma once

#include <atomic>
#include <cstdint>
#include <optional>

#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "types.hh"

namespace hogd {

class ChangeSet;

// A block's change to the refcount of one contract code hash: the
// Prefix::kContractRefcount row. No transaction locks it: BlockTX adds each
// deployment's ContractRefcountMoves to it, and the lock stages the parent
// count plus the sum.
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

// The refcounts a deployment moves on its first commit at its address. The
// address's shard works them out from its parent row; they apply on the shard
// that holds the code (BlockTX::apply_contract_refcount_moves).
struct ContractRefcountMoves {
  // The deployed hash, unless the parent row already names it.
  std::optional<SHA256Hash> added;
  // The hash the parent row names, if it is another one.
  std::optional<SHA256Hash> removed;
};

} // namespace hogd
