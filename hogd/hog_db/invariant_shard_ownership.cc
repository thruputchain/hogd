#include "hogd/hog_db/invariant_shard_ownership.h"

#include <atomic>
#include <cstddef>
#include <optional>
#include <span>

#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db_status.h"

namespace hogd {

bool
ShardOwnershipInvariant::check()
{
  size_t count = wrong_shard_changes_.load(std::memory_order_relaxed);
  if (count != 0) {
    error("shard {} of {} changed {} keys of other shards", identity_.shard_id,
          identity_.total_shards, count);
    return false;
  }
  return true;
}

void
ShardOwnershipInvariant::log_item_change(std::span<const std::byte> key,
                                         HogDbStatus<DBItem> const & /*before*/,
                                         HogDbStatus<DBItem> const & /*after*/)
{
  std::optional<size_t> owner = owning_shard(key, identity_.total_shards);
  if (owner && *owner != identity_.shard_id) {
    error("shard {} changed a key with prefix {} that belongs to shard {}",
          identity_.shard_id, std::to_integer<int>(key[0]), *owner);
    wrong_shard_changes_.fetch_add(1, std::memory_order_relaxed);
  }
}

} // namespace hogd
