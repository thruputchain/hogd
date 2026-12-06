#include "hogd/hog_db/change_set.h"

#include <cstddef>
#include <limits>
#include <span>
#include <vector>

#include "types.hh"

#include "hogd/base/log.h"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/crypto/lthash16.h"
#include "hogd/hog_db/byte_arena.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/materialized_change.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db_status.h"

namespace hogd {

ChangeSet::ChangeSet(HogDbDAO *dao, bool compute_hash)
  : dao_(dao), compute_hash_(compute_hash)
{}

void // NOLINTNEXTLINE(misc-include-cleaner)
ChangeSet::put(std::span<const std::byte> key, uint8_t type,
               std::span<const std::byte> value)
{
  auto &alloc = *alloc_;
  auto &changes = *changes_;

  auto item = alloc.store_item(key, type, value);

  MaterializedChange change;
  change.op = MaterializedChange::Op::kPut;
  change.type = type;
  change.key_len = key.size();
  change.item = item;

  if (compute_hash_ && is_state_item(key)) {
    auto &hash = *hash_delta_;
    hash.add(key, type, value);
    auto old = dao_->get_ramdb().get(key);
    if (old.has_value()) {
      hash.remove(key, old->type, old->value);
    }
  }

  changes.push_back(change);
}

void
ChangeSet::remove(std::span<const std::byte> key)
{
  auto &alloc = *alloc_;
  auto &changes = *changes_;

  auto old = dao_->get_ramdb().get(key);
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

  changes.push_back(change);
}

void // NOLINTNEXTLINE(misc-include-cleaner)
ChangeSet::reserve(size_t n)
{
  changes_->reserve(n);
}

void
ChangeSet::add_contract_refcount_delta(const SHA256Hash &hash, int64_t delta)
{
  refcount_deltas_->with(
      [&](RefcountDeltas &deltas) { deltas[hash] += delta; });
}

HogDbStatus<void>
ChangeSet::stage_contract_refcounts()
{
  // Every lock has staged, so take the summed deltas and stage each hash once.
  const RefcountDeltas deltas = refcount_deltas_->exchange({});
  for (auto const &[hash, delta] : deltas) {
    if (delta == 0) {
      continue;
    }
    // The parent state's count. Nothing has applied this block's changes yet,
    // and this is the only place a refcount row is staged.
    auto base = dao_->read_contract_refcount(hash);
    if (!base) {
      return base.error();
    }
    const int128_t count = int128_t{*base} + delta;
    // A count below zero means a release without a matching reference, and
    // one above UINT64_MAX cannot happen (it counts addresses). Either is a
    // bug in hog_db, not something a transaction can cause.
    if (count < 0 || count > int128_t{std::numeric_limits<uint64_t>::max()}) {
      error("contract refcount out of range: hash {} count {} delta {}",
            encode_hex(std::as_bytes(std::span(hash))), *base, delta);
      return HogDbError(HogDbCode::kInternal);
    }

    auto key = make_contract_refcount_key(hash);
    if (count == 0) {
      remove(key);
    }
    else {
      put(key, kContractRefcount,
          contract_refcount_to_bytes(static_cast<uint64_t>(count)));
    }
  }
  return {};
}

bool
ChangeSet::has_unstaged_contract_refcounts()
{
  return !refcount_deltas_->with(
      [](const RefcountDeltas &deltas) { return deltas.empty(); });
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
