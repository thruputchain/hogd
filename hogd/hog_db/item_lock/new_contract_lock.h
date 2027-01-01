#pragma once

#include <cstdint>
#include <span>

#include "contract.hh"
#include "hogd/base/types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "x23/vec.h"

namespace hogd {

class NewContractLock {
public:
  using change_type = NewContractData;

  // Holds nothing until the first commit. The key is the contract's hash, so
  // every change on it carries the same contract; it is paid for on deployment.
  static HogDbStatus<int128_t>
  try_atomic_change_lock(const NewContractData * /*before*/,
                         const NewContractData * /*after*/,
                         const LockContext & /*ctx*/)
  {
    return 0;
  }
  static int128_t commit_change(bool /*unused*/, int128_t /*unused*/,
                                NewContractData & /*unused*/,
                                const LockContext & /*ctx*/)
  {
    return 0;
  }

  // Serializes the change's contract into the arena as the RAMDB items that
  // stage_committed_changes() writes; returns the serialization to free.
  x23::Buf publish(const NewContractData &change, const LockContext &ctx);

  HogDbStatus<void> stage_committed_changes(const LockContext &ctx,
                                            ChangeSet &changes) const;

private:
  struct CodeItem {
    std::span<const std::byte> key;
    std::span<const std::byte> value;
    uint8_t type;
  };
  std::span<const CodeItem> items_;
};

static_assert(item_lock<NewContractLock>);

} // namespace hogd
