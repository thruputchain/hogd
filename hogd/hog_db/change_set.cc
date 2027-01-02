#include "hogd/hog_db/change_set.h"

#include <cstddef>
#include <limits>
#include <span>
#include <utility>
#include <vector>

#include "auth_rpc.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/crypto/lthash16.h"
#include "hogd/hog_db/byte_arena.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/materialized_change.h"
#include "hogd/ramdb/db_status.h"
#include "hogd/ramdb/scalable_map.h"
#include "x23/serialize.h"

namespace hogd {

ChangeSet::ChangeSet(HogDbDAO &dao, bool compute_hash)
  : dao_(&dao), compute_hash_(compute_hash)
{}

void
ChangeSet::stage_auth(KeyChange change)
{
  const auto key = make_address_key(change.address, Prefix::kAddressAuthData);
  if (change.auth_data) {
    put(key, 0, x23::serialize(*change.auth_data));
  }
  else {
    remove(key);
  }
  key_changes_->push_back(std::move(change));
}

KeyChangeBatch
ChangeSet::snapshot_key_changes()
{
  KeyChangeBatch changes;
  auto lock = key_changes_.lock_threads();
  key_changes_.for_each(lock,
                        [&](const KeyChangeBatch &batch) { changes += batch; });
  return changes;
}

void // NOLINTNEXTLINE(misc-include-cleaner)
ChangeSet::put(std::span<const std::byte> key, uint8_t type,
               std::span<const std::byte> value)
{
  auto &alloc = *alloc_;
  const ScalableMap::HashedKey query(key);

  auto item = alloc.store_item(key, type, value);

  MaterializedChange change;
  change.op = MaterializedChange::Op::kPut;
  change.type = type;
  change.key_len = key.size();
  change.item = item;

  if (compute_hash_ && is_state_item(key)) {
    auto &hash = *hash_delta_;
    hash.add(key, type, value);
    auto old = dao_->get_ramdb().get(query);
    if (old.has_value()) {
      hash.remove(key, old->type, old->value);
    }
  }

  stage(change, query.hash);
}

void
ChangeSet::remove(std::span<const std::byte> key)
{
  auto &alloc = *alloc_;
  const ScalableMap::HashedKey query(key);

  auto old = dao_->get_ramdb().get(query);
  if (!old.has_value()) {
    CHECK(old.error() == DBCode::kNotFound);
    return;
  }

  if (compute_hash_ && is_state_item(key)) {
    hash_delta_->remove(key, old->type, old->value);
  }

  MaterializedChange change;
  change.op = MaterializedChange::Op::kRemove;
  change.key_len = key.size();
  change.item = alloc.store(key);

  stage(change, query.hash);
}

void
ChangeSet::stage(const MaterializedChange &change, uint64_t hash)
{
  CHECK_LE(change.key_len, std::numeric_limits<uint16_t>::max());
  CHECK_LE(change.item.size(), std::numeric_limits<uint32_t>::max());
  changes_->push_back(change);
  (*index_parts_)[index_shard(hash)].push_back(
      {.hash = hash,
       .bytes = change.item.data(),
       .item_len = static_cast<uint32_t>(change.item.size()),
       .key_len = static_cast<uint16_t>(change.key_len)});
}

void // NOLINTNEXTLINE(misc-include-cleaner)
ChangeSet::reserve(size_t n)
{
  changes_->reserve(n);
}

LtHash16
ChangeSet::close()
{
  // Hash deltas were computed inline during put()/remove(), one per thread.
  // Merge all per-thread deltas into a single result.
  LtHash16 delta;
  auto ul = hash_delta_.lock_threads();
  hash_delta_.for_each(ul,
                       [&delta](const LtHash16 &partial) { delta += partial; });
  return delta;
}

} // namespace hogd
