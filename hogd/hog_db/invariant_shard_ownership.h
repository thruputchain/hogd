// -*-C++-*-

#pragma once

#include <atomic>
#include <cstddef>
#include <span>

#include "sched_db.hh"

#include "hogd/hog_db/invariant.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db_status.h"

namespace hogd {

// ShardOwnershipInvariant fails if a block changes a key that belongs to
// another shard. If a shard writes a key of another shard, the hash of the
// whole database is wrong.
class ShardOwnershipInvariant : public HogdbInvariant {
public:
  explicit ShardOwnershipInvariant(ShardIdentity identity) : identity_(identity)
  {}

  bool check() override;
  void log_item_change(std::span<const std::byte> key,
                       HogDbStatus<DBItem> const &before,
                       HogDbStatus<DBItem> const &after) override;

private:
  ShardIdentity identity_;
  std::atomic<size_t> wrong_shard_changes_{0};
};

} // namespace hogd
