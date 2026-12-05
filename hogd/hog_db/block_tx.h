// block_tx.h - transaction handling logic at the granularity of a block.

#pragma once

#include <atomic>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

#include "db_conflict.hh"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/container/concurrent_map.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_db/background_commit_worker.h"
#include "hogd/hog_db/change_set.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "types.hh"
#include "x23/vec.h"

namespace hogd {
// BlockTX manages a set of pending changes made in a block relative to the
// current snapshot state. They can be applied to the ramdb via commit().
// Multiple BlockTXes can be instantiated, but only one should be committed.
class BlockTX {
public:
  struct LockResult {
    ItemLock *lock;
    int128_t storage_cost;
  };

  BlockTX(HogDbDAO &db, const StorageCostModel &cost_model,
          BackgroundCommitWorker &background_commit_worker,
          BlockHeight block_height, BlockExecutionMode mode,
          uint32_t max_savepoint_depth)
    : db_(db), cost_model_(cost_model),
      background_commit_worker_(background_commit_worker),
      block_height_(block_height), mode_(mode),
      max_savepoint_depth_(max_savepoint_depth)
  {}
  ~BlockTX() = default;

  // getters
  HogDbDAO &get_db() const { return db_; }
  BlockHeight get_height() const { return block_height_; }
  BlockExecutionMode mode() const { return mode_; }
  uint32_t max_savepoint_depth() const { return max_savepoint_depth_; }

  void invalidate() { invalidated_.store(true, std::memory_order_release); }
  bool is_invalidated() const
  {
    return invalidated_.load(std::memory_order_acquire);
  }

  void poison() { poisoned_.store(true, std::memory_order_release); }
  bool is_poisoned() const { return poisoned_.load(std::memory_order_acquire); }

  // A transaction calls try_begin_writing() before it requests its first lock
  // in this block, and end_writing() once it holds none again: after it has
  // committed or aborted, or has rolled back or been refused everything it
  // requested. InvokeTX does both (see BlockTXRef).
  //
  // close() stages what the locks hold, and a lock counts what a transaction
  // has reserved from the moment it is reserved (a balance or replay-cache
  // lock has nothing left to do at commit). A block closed over a writer, or
  // written to after its close, would therefore commit state that no set of
  // committed transactions produces. So close() fails if a transaction is
  // writing, and from the first close() on, whether it failed or not,
  // try_begin_writing() returns false: the transaction must not request the
  // lock.
  [[nodiscard]] bool try_begin_writing();
  void end_writing() noexcept;

  // commit applies the staged ChangeSet to the database.
  // Requires close() to have been called first.
  HogDbStatus<void> commit(WorkerPool &pool = WorkerPool::get_default_pool());

  // lock reserves the right to apply change to an item.
  // Lock returns the amount of storage tokens at least as large as what will
  // be needed to support the change, if committed, and its stable lock handle.
  // The handle is borrowed from this block's append-only lock maps. The caller
  // must retain its block reference and finish using the handle before the
  // block is committed (which destroys the map entries).
  HogDbStatus<LockResult>
  lock(const ItemKey &key, ItemChange &change,
       std::optional<DbConflictCode> *conflict_reason = nullptr);
  // modify_lock modifies an existing change to an item that was reserved with
  // lock(). It could still fail if new_change has a conflict.
  // It returns an amount of storage tokens at least as large as what will
  // be needed to support the change, if committed.
  HogDbStatus<int128_t>
  modify_lock(ItemLock &lock, const ItemKey &key, const ItemChange &old_change,
              const ItemChange &new_change,
              std::optional<DbConflictCode> *conflict_reason = nullptr);
  // unlock unreserves the right to apply change to an item and reverts it.
  void unlock(ItemLock &lock, const ItemKey &key, ItemChange &change);
  // commit_change marks a change as committed.
  // returns the increase in committed storage cost.
  // Returns an error if the exclusive commit path reads a live DAO that was
  // mutated by a sibling block commit (stale block).
  HogDbStatus<int128_t> commit_change(ItemLock &lock, const ItemKey &key,
                                      ItemChange change);

  // Returns kStaleBlock if the credit cannot be admitted because a sibling
  // invalidated this block and published to the live balance.
  HogDbStatus<void> release_balance(const Address &addr, int128_t delta);

  HogDbStatus<int128_t> read_nnint128_base(const ItemKey &key);
  HogDbStatus<int128_t> read_balance_base(const Address &addr);

  // Borrowed view of a current-block RCQ entry; valid while the caller holds
  // this BlockTX.
  HogDbStatus<std::optional<x23::BufView>>
  get_concurrent_rcq_entry(const ItemKey &key, uint32_t index);

  // Stage all finalized lock changes into a ChangeSet and compute the hash
  // delta. Returns the final db hash. Must be called before commit().
  // Every transaction in the block must have committed or aborted. If one
  // still holds uncommitted locks, close() fails with kBusy and stages
  // nothing, and so does every later close() of this block: it can only be
  // abandoned (see try_begin_writing()).
  // |pool| runs the lock-map scans, mirroring commit()'s pool parameter so a
  // caller that owns a pool can drive the whole close/commit path on it
  // instead of silently splitting the block across two pools.
  HogDbStatus<StorageLongHash>
  close(const StorageLongHash &base_hash,
        WorkerPool &pool = WorkerPool::get_default_pool());

  // Test/benchmark only: stage changes without computing the hash.
  // Do not use in production code — the db hash is required for consensus.
  HogDbStatus<void> close_skip_hash_for_testing(
      WorkerPool &pool = WorkerPool::get_default_pool());

private:
  HogDbStatus<std::pair<int128_t, ItemLockCacheData>>
  get_snapshot_cost_and_cache_data(const ItemKey &key);

  HogDbStatus<void> check_stale() const
  {
    if (is_invalidated()) [[unlikely]] {
      return HogDbError(HogDbCode::kStaleBlock);
    }
    return {};
  }

  struct SipHash24Hasher {
    size_t operator()(const Address &key) const
    {
      static SipHash24 hasher;
      return hasher(key.as_bytes());
    }
    size_t operator()(const ItemKey &key) const
    {
      return std::hash<ItemKey>{}(key);
    }
  };

  HogDbDAO &db_;
  StorageCostModel cost_model_;
  // Skips ItemLock destructors: only balance locks, which own nothing, reach
  // this map (see the static_asserts below).
  ConcurrentMap<Address, ItemLock, SipHash24Hasher,
                ValueDisposal::kSkipDestructors>
      addr_balance_locks_;
  ConcurrentMap<ItemKey, ItemLock, SipHash24Hasher> item_locks_;
  BackgroundCommitWorker &background_commit_worker_;
  BlockHeight block_height_;
  std::optional<ChangeSet> changeset_;
  std::atomic<bool> invalidated_{false};
  std::atomic<bool> poisoned_{false};
  const BlockExecutionMode mode_;
  uint32_t max_savepoint_depth_;

  // One reference per transaction that is writing (see try_begin_writing()),
  // counted per thread so that transactions on different threads do not
  // contend on it. Its shutdown is the first close: it reports whether a
  // reference is outstanding and refuses every later one, and no interleaving
  // of a try_begin_writing() with it gets past both.
  PerThreadARC<std::monostate> writers_;
  // Set by the close that found no transaction writing. None can have begun
  // to since, so the block can be closed again.
  std::atomic<bool> closed_to_writers_{false};

  // Ends the admission of writing transactions. Fails if one is writing, or
  // was when the block was first closed.
  HogDbStatus<void> close_to_writers();

  HogDbStatus<void> stage_locks(ChangeSet &changes, WorkerPool &pool);

  static inline HogDbStatus<int128_t>
  do_lock(ItemLock &lock, const ItemChange &change, const LockContext &ctx);
  static inline HogDbStatus<int128_t>
  do_modify_lock(ItemLock &lock, const ItemChange &old_change,
                 const ItemChange &new_change, const LockContext &ctx);
  static inline void do_unlock_item(ItemLock &lock, const ItemChange &change,
                                    const LockContext &ctx);
};

// 192 on x86 (kCacheLineSize=64), 256 on aarch64 (kCacheLineSize=256).
static_assert(sizeof(ConcurrentMap<Address, ItemLock>::value_bucket_t) <= 256);
static_assert(sizeof(ConcurrentMap<ItemKey, ItemLock>::value_bucket_t) <= 256);

// addr_balance_locks_ never destroys the states a balance change installs.
static_assert(std::is_trivially_destructible_v<BalanceLock>);
static_assert(std::is_trivially_destructible_v<ExclusiveLock>);

} // namespace hogd
