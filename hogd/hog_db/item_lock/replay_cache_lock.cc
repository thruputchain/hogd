#include "hogd/hog_db/item_lock/replay_cache_lock.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <iterator>
#include <mutex>
#include <new>
#include <ranges>
#include <span>
#include <utility>
#include <vector>

#include "db_conflict.hh"
#include "hogd/base/compiler.h"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/container/concurrent_set.h"
#include "hogd/container/merkle/allocator.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_db/change_set.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "storage_item.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/serialize.h"
#include "x23/testlock.h"
#include "x23/vec.h"

namespace hogd {

// A height's nonces, and the metadata's heights, each fit in one arena chunk.
static_assert(kReplayCacheNoncesMaxLen * sizeof(uint64_t) + alignof(uint64_t) -
                  1 <=
              ValueArena::kPerThreadAllocLength);

size_t
ReplayConflictSetTraits::hash(const uint128_t &v)
{
  return SipHash24::get_default()(std::as_bytes(std::span(&v, 1)));
}

void
ReplayCacheLock::store_meta(const ReplayCacheMetadata &meta) const
{
  auto heights = new_array(meta.heights.size(), owned_heights_);
  auto nonce_counts = new_array(meta.heights.size(), owned_nonce_counts_);
  for (size_t i = 0; i < meta.heights.size(); i++) {
    heights[i] = meta.heights[i].height;
    nonce_counts[i] = meta.heights[i].nonce_count;
  }
  meta_cell_ = {.size = meta.size,
                .heights = heights,
                .nonce_counts = nonce_counts};
  meta_.store(&meta_cell_, std::memory_order_release);
}

HogDbStatus<const ReplayCacheLock::Meta *>
ReplayCacheLock::get_meta(const LockContext *ctx) const
{
  const Meta *r = meta_.load(std::memory_order_acquire);
  if (r != nullptr) {
    return {r};
  }

  if (!ctx) {
    return HogDbError{HogDbCode::kInternal};
  }

  HogDbStatus<void> ret;
  std::call_once(meta_once_flag_, [this, &ctx, &ret]() {
    assert(ctx->dao);
    auto meta =
        ctx->dao->read_address_replay_cache_meta(ctx->key.get_address());
    if (!meta) {
      if (meta.error() == HogDbCode::kNotFound) {
        store_meta(ReplayCacheMetadata{});
      }
      else {
        meta_poisoned_ = true;
        ret = meta.error();
        return;
      }
    }
    else {
      store_meta(*meta);
    }
    ret = {};
  });

  // First caller gets the specific error from ret.
  if (!ret.has_value()) {
    return ret.error();
  }

  // Subsequent callers: call_once provides happens-before, so
  // meta_poisoned_ is safely visible without an atomic.
  if (meta_poisoned_) {
    return HogDbError{HogDbCode::kInternal};
  }

  while ((r = meta_.load(std::memory_order_acquire)) == nullptr) {
    cpu_relax();
  }

  return {r};
}

HogDbStatus<ReplayCacheData>
ReplayCacheLock::build_result(const LockContext &ctx, BlockHeight block_height,
                              const std::span<Uniquifier> &uniquifiers) const
{
  CHECK(block_height >= ctx.block_height);

  auto r = get_base(ctx, block_height);
  if (!r) {
    return r.error();
  }
  return merge(*r.value(), block_height, uniquifiers);
}

ReplayCacheData
ReplayCacheLock::merge(const ActiveHeight &base, BlockHeight block_height,
                       std::span<const Uniquifier> uniquifiers)
{
  // Get an iterator to the range of additions with matching
  // block_expiry_height. Caller must sort uniquifiers so the
  // block_expiry_height projection is non-decreasing; Uniquifier's
  // default order (block_expiry_height, then nonce) satisfies this.
  assert(std::ranges::is_sorted(uniquifiers, {},
                                &Uniquifier::block_expiry_height));
  auto [b, e] = std::ranges::equal_range(uniquifiers, block_height, {},
                                         &Uniquifier::block_expiry_height);
  auto filtered_nonces = std::ranges::subrange(b, e) |
                         std::views::transform([](const auto &uniquifier) {
                           return uniquifier.nonce;
                         });

  ReplayCacheData result;
  // An extra iteration over filtered_nonces avoids extra allocs.
  result.nonces.reserve(base.nonces.size() + std::distance(b, e));
  // Merge sorted ranges to produce a sorted base nonce list.
  std::ranges::set_union(base.nonces, filtered_nonces,
                         std::back_inserter(result.nonces));

  return result;
}

HogDbStatus<ReplayCacheLock::ActiveHeight *>
ReplayCacheLock::get_base(const LockContext &ctx,
                          BlockHeight block_height) const
{
  std::unique_lock<x23::TestLock> ul(bases_lock_);

  auto it = bases_.find(block_height);
  if (it != bases_.end()) {
    return &it->second;
  }

  auto base = ctx.dao->read_address_replay_cache_data(ctx.key.get_address(),
                                                      block_height);

  if (!base) {
    if (base.error() != HogDbCode::kNotFound) {
      return base.error();
    }
    // New height. Check global active height limit. The cap counts only
    // unexpired heights (protocol/storage_item.x): heights below the current
    // block are pruned by stage_committed_changes(), so they must not consume
    // the budget here -- otherwise a snapshot full of expired heights would
    // reject the fresh change that triggers their close-time GC (#2581).
    auto meta = get_meta(&ctx);
    if (!meta) {
      return meta.error();
    }
    const auto &heights = meta.value()->heights;
    auto live_begin = std::ranges::lower_bound(heights, ctx.block_height);
    auto live_height_count =
        static_cast<size_t>(std::distance(live_begin, heights.end()));
    auto pending = pending_new_heights_.fetch_add(1, std::memory_order_relaxed);
    if (live_height_count + pending + 1 > kReplayCacheHeightsMaxLen) {
      pending_new_heights_.fetch_sub(1, std::memory_order_relaxed);
      return ctx.conflict(DbConflictCode::CapacityExceeded);
    }
    auto [res, inserted] = bases_.try_emplace(block_height);
    CHECK(inserted);
    return &res->second;
  }

  if (arena_ == nullptr) {
    auto [res, inserted] = bases_.try_emplace(block_height, std::move(*base));
    CHECK(inserted);
    return &res->second;
  }
  auto [res, inserted] =
      bases_.try_emplace(block_height,
                         copy_to(*arena_,
                                 std::span<const uint64_t>(base->nonces)),
                         /*is_new=*/false);
  CHECK(inserted);
  return &res->second;
}

uint64_t
ReplayCacheLock::count_pruned(const Meta &meta, BlockHeight block_height)
{
  auto prune_end = std::ranges::lower_bound(meta.heights, block_height);
  auto n_pruned = static_cast<size_t>(prune_end - meta.heights.begin());

  uint64_t pruned_count = 0;
  for (uint32_t count : meta.nonce_counts.first(n_pruned)) {
    pruned_count += count;
  }
  return pruned_count;
}

namespace {

class UniquifierHelper {
public:
  static Uniquifier from_uint128(uint128_t v)
  {
    return Uniquifier(v >> 64, v & 0xFFFFFFFFFFFFFFFF);
  }
  static uint128_t to_uint128(const Uniquifier &u)
  {
    return (static_cast<uint128_t>(u.block_expiry_height) << 64) | u.nonce;
  }
};

} // namespace

HogDbStatus<int128_t>
ReplayCacheLock::try_atomic_change_lock(
    const PointerItem<ReplayCacheIt> *before,
    const PointerItem<ReplayCacheIt> *after, const LockContext &ctx)
{
  // No single transaction is allowed to add to the replay cache twice.
  if (before != nullptr && after != nullptr) {
    return ctx.conflict(DbConflictCode::ReplayProtection);
  }

  // Need to remove a previously added Uniquifier (e.g. if a tx aborts).
  if (after == nullptr) {
    auto u = before->get()->addition();
    auto r = get_base(ctx, u.block_expiry_height);
    if (!r.has_value()) {
      return HogDbError{HogDbCode::kInternal};
    }
    auto &base = *r.value();
    conflicts_.erase(UniquifierHelper::to_uint128(u));
    base.pending_additions.fetch_sub(1, std::memory_order_relaxed);
    return {};
  }

  const auto &addition = after->get()->addition();

  // Check expiry
  if (addition.block_expiry_height < ctx.block_height) {
    trace("attempted to consume {}.{} at height {}",
          addition.block_expiry_height, addition.nonce, ctx.block_height);
    return ctx.conflict(DbConflictCode::ReplayProtection);
  }

  auto addition_key = UniquifierHelper::to_uint128(addition);

  // Check if this nonce already exists in the base data for this height.
  auto r = get_base(ctx, addition.block_expiry_height);
  if (!r) {
    return r.error();
  }
  auto &base = *r.value();

  if (std::ranges::binary_search(base.nonces, addition.nonce)) {
    trace("attempted to consume {}.{} but it was already the base cache",
          addition.block_expiry_height, addition.nonce);
    return ctx.conflict(DbConflictCode::ReplayProtection);
  }

  // Reserve slot
  auto additions =
      base.pending_additions.fetch_add(1, std::memory_order_relaxed);

  // Check limit
  if (base.nonces.size() + additions + 1 > kReplayCacheNoncesMaxLen) {
    base.pending_additions.fetch_sub(1, std::memory_order_relaxed);
    return ctx.conflict(DbConflictCode::CapacityExceeded);
  }

  // Either rejection is invalid replay input. kAlreadyPresent means another
  // transaction in this block already claimed the uniquifier; kValueReserved
  // means it packs to a value conflicts_ cannot store -- e.g. the all-zero
  // {expiry=0, nonce=0}, reachable at executing height 0 (#3188).
  if (conflicts_.try_insert(addition_key) != InsertResult::kInserted) {
    base.pending_additions.fetch_sub(1, std::memory_order_relaxed);
    return ctx.conflict(DbConflictCode::ReplayProtection);
  }

  auto meta = get_meta(&ctx);
  if (!meta) {
    return meta.error();
  }

  // Reservation stays snapshot-based. GC credit is only applied once this
  // change commits, so multiple txs cannot spend the same future refund.
  return ctx.cost_model->get_replay_cache_cost(meta.value()->size + 1);
}

int128_t
ReplayCacheLock::commit_change(bool /*did_finalize*/, int128_t snapshot_cost,
                               PointerItem<ReplayCacheIt> & /*after*/,
                               const LockContext &ctx)
{
  assert(meta_.load(std::memory_order_acquire) != nullptr);
  auto &meta = **get_meta(nullptr);

  std::call_once(pruned_count_once_flag_, [this, &meta, &ctx]() {
    uint64_t pruned = count_pruned(meta, ctx.block_height);
    CHECK_LE(pruned, static_cast<uint64_t>(meta.size));
    cached_pruned_count_.store(pruned, std::memory_order_relaxed);
    pruned_count_block_height_.store(ctx.block_height,
                                     std::memory_order_relaxed);
  });
  assert(pruned_count_block_height_.load(std::memory_order_relaxed) ==
         ctx.block_height);
  uint64_t pruned_count = cached_pruned_count_.load(std::memory_order_relaxed);

  uint64_t live_size_after_gc = static_cast<uint64_t>(meta.size) - pruned_count;
  uint64_t committed_additions_before =
      committed_additions_.fetch_add(1, std::memory_order_relaxed);

  uint64_t committed_size_before =
      live_size_after_gc + committed_additions_before;
  uint64_t committed_size_after = committed_size_before + 1;
  CHECK_GT(committed_size_after, 0U);

  // Reservations and commits are not the same thing: later in-block additions
  // may already be reserved in conflicts_ but still abort. The committed
  // counter, not ItemLock finalization state, defines the first committed
  // replay-cache addition that may realize the snapshot->post-GC transition.
  // Later commits charge incremental growth from the already-committed size.
  int128_t previous_cost =
      committed_additions_before == 0
          ? snapshot_cost
          : ctx.cost_model->get_replay_cache_cost(committed_size_before);
  int128_t new_cost =
      ctx.cost_model->get_replay_cache_cost(committed_size_after);

  return new_cost - previous_cost;
}

ReplayCacheLock *
ReplayCacheLock::copy_into(ValueArena &arena) const
{
  // Only admission has run: commit_change() runs on the copy. Every admitted
  // change loaded the metadata.
  CHECK_EQ(committed_additions_.load(std::memory_order_relaxed), 0U);
  auto const *meta = meta_.load(std::memory_order_acquire);
  CHECK_PTR(meta);

  auto *copy =
      new (arena.alloc_bytes(sizeof(ReplayCacheLock), alignof(ReplayCacheLock)))
          ReplayCacheLock(&arena);
  copy->meta_cell_ = {.size = meta->size,
                      .heights = copy_to(arena, meta->heights),
                      .nonce_counts = copy_to(arena, meta->nonce_counts)};
  copy->meta_.store(&copy->meta_cell_, std::memory_order_release);

  for (auto const &[height, base] : bases_) {
    auto [it, inserted] =
        copy->bases_.try_emplace(height, copy_to(arena, base.nonces),
                                 base.is_new);
    CHECK(inserted);
    it->second.pending_additions.store(base.pending_additions.load(
                                           std::memory_order_relaxed),
                                       std::memory_order_relaxed);
  }
  for (uint128_t value : conflicts_) {
    CHECK(copy->conflicts_.try_insert(value) == InsertResult::kInserted);
  }
  copy->pending_new_heights_.store(pending_new_heights_.load(
                                       std::memory_order_relaxed),
                                   std::memory_order_relaxed);
  return copy;
}

HogDbStatus<void>
ReplayCacheLock::stage_committed_changes(const LockContext &ctx,
                                         ChangeSet &changes) const
{
  CHECK(ctx.key.is_replay_cache());

  CHECK(meta_.load(std::memory_order_acquire) != nullptr);
  auto const &meta = **get_meta(nullptr);

  std::unique_lock<x23::TestLock> ul(bases_lock_);

  x23::Vec<ReplayCacheHeightCount> new_heights;
  new_heights.reserve(meta.heights.size() + bases_.size());

  size_t prune_end = std::ranges::lower_bound(meta.heights, ctx.block_height) -
                     meta.heights.begin();

  // Prune old heights.
  size_t pruned_count = 0;
  for (size_t i = 0; i < prune_end; i++) {
    auto key =
        make_replay_cache_data_key(ctx.key.get_address(), meta.heights[i]);
    changes.remove(key);
    pruned_count += meta.nonce_counts[i];
  }

  size_t i = prune_end;
  size_t end = meta.heights.size();

  std::vector<Uniquifier> all_additions;
  all_additions.reserve(conflicts_.size());
  for (const uint128_t &value : conflicts_) {
    all_additions.push_back(UniquifierHelper::from_uint128(value));
  }
  std::ranges::sort(all_additions);

  for (auto const &[height, base] : bases_) {
    CHECK(height >= ctx.block_height);

    while (i != end && meta.heights[i] < height) {
      new_heights.emplace_back(meta.heights[i], meta.nonce_counts[i]);
      ++i;
    }
    if (i != end && meta.heights[i] == height) {
      ++i;
    }

    auto res = merge(base, height, all_additions);

    // A fresh (is_new) height whose only reservation was aborted leaves an
    // empty base here. Skip serializing so we don't persist a zero-count
    // meta entry or an empty data row.
    if (res.nonces.empty()) {
      continue;
    }

    auto key = make_replay_cache_data_key(ctx.key.get_address(), height);
    auto buf = x23::serialize(res);
    changes.put(key, 0, buf);

    new_heights.emplace_back(height,
                             static_cast<unsigned int>(res.nonces.size()));
  }

  while (i != end) {
    new_heights.emplace_back(meta.heights[i], meta.nonce_counts[i]);
    ++i;
  }

  ReplayCacheMetadata staged{.size =
                                 static_cast<int64_t>(meta.size - pruned_count +
                                                      all_additions.size()),
                             .heights = std::move(new_heights)};

  auto meta_key = make_address_key(ctx.key.get_address(), Prefix::kReplayCache);
  auto meta_buf = x23::serialize(staged);
  changes.put(meta_key, 0, meta_buf);

  return {};
}

} // namespace hogd
