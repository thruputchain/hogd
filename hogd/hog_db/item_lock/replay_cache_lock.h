#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include "hogd/base/types.h"
#include "hogd/container/concurrent_set.h"
#include "hogd/container/merkle/allocator.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/item_lock/pointer_lock.h"
#include "hogd/hog_db/status.h"
#include "storage_item.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/testlock.h"

namespace hogd {

// Hash traits for the replay-cache conflict set. Runs the full 128-bit
// (expiry_height, nonce) key through the process-wide keyed SipHash24 rather
// than std::hash<uint128_t>, which is implementation-defined and on libstdc++
// hashes only the low (nonce) limb, so distinct-expiry same-nonce entries all
// collapse into one bucket. (#2663)
struct ReplayConflictSetTraits {
  static constexpr uint128_t kEmpty = uint128_t{};
  static constexpr uint128_t kTombstone = ~uint128_t{};
  static constexpr uint128_t kInserting = ~uint128_t{} - 1;
  static size_t hash(const uint128_t &v);
};

class ReplayCacheLock {
public:
  using change_type = PointerItem<ReplayCacheIt>;

  ReplayCacheLock() : ReplayCacheLock(nullptr) {}

  HogDbStatus<void> initialize(LockContext const &ctx);

  HogDbStatus<int128_t>
  try_atomic_change_lock(const PointerItem<ReplayCacheIt> *before,
                         const PointerItem<ReplayCacheIt> *after,
                         const LockContext &ctx);
  int128_t commit_change(bool did_finalize, int128_t snapshot_cost,
                         PointerItem<ReplayCacheIt> &after,
                         const LockContext &ctx);
  HogDbStatus<void> stage_committed_changes(const LockContext &ctx,
                                            ChangeSet &changes) const;

  // Copies this pending lock into [arena]. What the copy loads or reserves
  // later goes into the arena too.
  ReplayCacheLock *copy_into(ValueArena &arena) const;

private:
  // Without an arena, what the lock loads and reserves lives on the heap and
  // is freed with it.
  explicit ReplayCacheLock(ValueArena *arena)
    : arena_(arena), bases_(BaseMap::allocator_type(arena)),
      conflicts_(ConflictSet::allocator_type(arena))
  {}

  struct ActiveHeight {
    // A height the snapshot has, owning its nonces.
    explicit ActiveHeight(ReplayCacheData &&data)
      : owned(std::move(data)), nonces(owned.nonces)
    {}
    // A height whose nonces are in the arena.
    ActiveHeight(std::span<const uint64_t> arena_nonces, bool is_new)
      : nonces(arena_nonces), is_new(is_new)
    {}
    ActiveHeight() : is_new(true) {}
    ReplayCacheData owned;
    std::span<const uint64_t> nonces;
    std::atomic<int32_t> pending_additions{0};
    bool is_new{false};
  };

  // The snapshot's metadata, with the height list split in two so that each
  // part fits in one arena chunk.
  struct Meta {
    int64_t size = 0;
    std::span<const BlockHeight> heights;
    std::span<const uint32_t> nonce_counts;
  };

  using BaseMap =
      std::map<BlockHeight, ActiveHeight, std::less<>,
               ArenaAllocator<std::pair<const BlockHeight, ActiveHeight>>>;
  using ConflictSet = ConcurrentSet<uint128_t, ReplayConflictSetTraits,
                                    ArenaAllocator<std::atomic<uint128_t>>>;

  HogDbStatus<ReplayCacheData>
  build_result(const LockContext &ctx, BlockHeight block_height,
               const std::span<Uniquifier> &uniquifiers) const;
  static ReplayCacheData merge(const ActiveHeight &base,
                               BlockHeight block_height,
                               std::span<const Uniquifier> uniquifiers);

  HogDbStatus<ActiveHeight *> get_base(const LockContext &ctx,
                                       BlockHeight block_height) const;
  HogDbStatus<const Meta *> get_meta(const LockContext *ctx) const;
  static uint64_t count_pruned(const Meta &meta, BlockHeight block_height);
  void store_meta(const ReplayCacheMetadata &meta) const;

  // An array of [n] in the arena, or in [owned] without one.
  template<typename U>
  std::span<U> new_array(size_t n, std::vector<U> &owned) const
  {
    if (arena_ == nullptr) {
      owned.resize(n);
      return owned;
    }
    if (n == 0) {
      return {};
    }
    return {static_cast<U *>(arena_->alloc_bytes(n * sizeof(U), alignof(U))),
            n};
  }

  // A copy of [from] in [arena].
  template<typename U>
  static std::span<const U> copy_to(ValueArena &arena, std::span<const U> from)
  {
    if (from.empty()) {
      return {};
    }
    auto *to =
        static_cast<U *>(arena.alloc_bytes(from.size_bytes(), alignof(U)));
    std::ranges::copy(from, to);
    return {to, from.size()};
  }

  ValueArena *const arena_;

  mutable BaseMap bases_;
  mutable x23::TestLock bases_lock_;

  mutable std::atomic<const Meta *> meta_{nullptr};
  mutable Meta meta_cell_;
  mutable std::vector<BlockHeight> owned_heights_;
  mutable std::vector<uint32_t> owned_nonce_counts_;
  mutable std::once_flag meta_once_flag_;
  mutable bool meta_poisoned_{false};

  mutable ConflictSet conflicts_;
  mutable std::atomic<uint64_t> committed_additions_{0};

  mutable std::atomic<int32_t> pending_new_heights_{0};

  // Cached result of count_pruned_replay_cache_entries, computed once per block
  // on the first commit_change call. The value depends only on the snapshot
  // metadata and ctx.block_height, both of which are constant within a block.
  mutable std::atomic<uint64_t> cached_pruned_count_{0};
  mutable std::once_flag pruned_count_once_flag_;
  mutable std::atomic<BlockHeight> pruned_count_block_height_{0};

  friend class ReplayCacheIt;
  friend class ReplayCacheLockTestHelper;
};

static_assert(item_lock_unsized<ReplayCacheLock>);
static_assert(item_lock<PointerLock<ReplayCacheLock>>);

} // namespace hogd
