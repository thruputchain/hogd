#pragma once

#include <atomic>
#include <cstdint>

#include "types.hh"

namespace hogd {

class ChangeSet;

// A block's change to the refcount of one contract code hash: the
// Prefix::kContractRefcount row. BlockTX keeps one per hash that a committed
// deployment bumps, in a map of its own: no transaction locks these rows, so
// they stay out of ItemLock.
class ContractRefcount {
public:
  // [base] is the parent state's count.
  explicit ContractRefcount(uint64_t base) : base_(base) {}

  // Relaxed: staging runs after every transaction in the block has committed.
  void add(int64_t delta)
  {
    delta_.fetch_add(delta, std::memory_order_relaxed);
  }

  // Stages the row for [hash]: the parent count plus the sum, removed at 0.
  // Stages nothing if the sum is 0.
  void stage(const SHA256Hash &hash, ChangeSet &changes) const;

private:
  const uint64_t base_;
  std::atomic<int64_t> delta_ = 0;
};

} // namespace hogd
