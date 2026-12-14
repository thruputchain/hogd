#pragma once

#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "exec_result.hh"
#include "hogd/base/log.h"
#include "hogd/base/perthread.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/execution_mode.h"
#include "hogd/hog_exec/interface/executor_context.h"
#include "hogd/hog_exec/runtime/event_server_proxy.h"
#include "hogd/hog_exec/runtime/item/database_proxy.h"
#include "hogd/hog_exec/runtime/item/storage_snapshot_cache.h"
#include "rpc_types.hh"
#include "x23/async.h"
#include "x23/corosync.h"
#include "x23/mvar.h"

namespace hogd {

class ExecutorStateManager {
public:
  ExecutorStateManager(DatabaseIdentifier db_identifier,
                       EventServerProxy event_server_proxy)
    : db_proxy_(std::move(db_identifier)),
      event_server_proxy_(std::move(event_server_proxy))
  {}

  // This acquires a reference to the executor context, if the returned value is
  // not null. The caller must eventually release the reference and, if
  // appropriate, call gc_executor_context().
  x23::MaybeAsync<PerThreadARC<ExecutorContext> *>
  get_executor_context(BlockID block_id);
  // What find_cached_executor_context() found in this thread's context cache.
  struct CachedContextLookup {
    enum class Outcome { kMiss, kClosing, kAcquired };
    Outcome outcome;
    // The acquired reference; set only for kAcquired.
    PerThreadARC<ExecutorContext> *ctx = nullptr;
  };
  // get_executor_context() from this thread's context cache alone. Never waits.
  CachedContextLookup find_cached_executor_context(BlockID block_id);

  // return ExecResultOk if successful, or ExecResultSystemError if
  // the block_id already exists and is of a different mode.
  // These increase the reference count of the executor context
  x23::Async<ExecResult> open_proposal(BlockID new_proposal_id,
                                       BlockExecutionContext block_execution);
  x23::Async<ExecResult> open_validation(BlockID new_validation_id,
                                         BlockExecutionContext block_execution);
  // Decreases the reference count of the executor context.
  x23::Async<ExecResult> remove_block(BlockID block_id);

  // All references to the executor context must be released before calling
  // this. Returns failure if a late event-server error is observed while
  // draining straggler event callbacks (Abandon is treated as
  // working-as-intended and reported as success), or success if the final
  // drain was clean.
  [[nodiscard]] x23::Async<SystemStatus<void>>
  gc_executor_context(BlockID block_id);

private:
  // Taken by value, not by reference: these are coroutines, and a reference
  // parameter would dangle across the first suspension.
  x23::Async<ExecResult> open_block(BlockID block_id, ExecutionMode mode,
                                    BlockExecutionContext block_execution);

  x23::Async<PerThreadARC<ExecutorContext> *>
  get_executor_context_slow(BlockID block_id);

  // The active_blocks_lock_ half of remove_block(), split out so the lock is
  // released through reset_and_return rather than by ~CoroGuard. Returns the
  // result so far and whether this caller took the last reference.
  x23::Async<std::pair<ExecResult, bool>> remove_block_locked(BlockID block_id);

  // The active_blocks_lock_ halves of open_block() and gc_executor_context().
  // Each also returns the snapshot cache its caller must recycle, if any.
  x23::Async<std::pair<ExecResult, std::unique_ptr<StorageSnapshotCache>>>
  open_block_locked(BlockID block_id, ExecutionMode mode,
                    BlockExecutionContext block_execution);
  x23::Async<
      std::pair<SystemStatus<void>, std::unique_ptr<StorageSnapshotCache>>>
  gc_executor_context_locked(BlockID block_id);

  // Resets the cache, freeing each entry the block loaded, and keeps it for a
  // later block. Must not run under active_blocks_lock_.
  void
  recycle_snapshot_cache(std::unique_ptr<StorageSnapshotCache> snapshot_cache);
  // A cache for [block_id]: a recycled one if any is free, else a new one.
  std::unique_ptr<StorageSnapshotCache>
  get_snapshot_cache(BlockID block_id,
                     BlockExecutionContext const &block_execution);

  struct ActiveBlock {
    ActiveBlock(ExecutionMode mode, BlockID block_id, DatabaseProxy &db_proxy,
                std::unique_ptr<StorageSnapshotCache> snapshot_cache,
                EventServerProxy &event_server_proxy)
      : context(mode, block_id, db_proxy, std::move(snapshot_cache),
                event_server_proxy)
    {}
    PerThreadARC<ExecutorContext> context;
    int open_block_count{1};
  };

  x23::CoroLock active_blocks_lock_;

  std::unordered_map<BlockID, ActiveBlock> active_blocks_;
  constexpr static size_t kMaxCachedSnapshotCaches = 16;
  // Not under active_blocks_lock_, so a cache can be returned without
  // queueing behind block opens.
  x23::MVar<std::vector<std::unique_ptr<StorageSnapshotCache>>>
      free_snapshot_caches_;

  struct ContextCache {
    std::mutex lock_;
    std::unordered_map<BlockID, PerThreadARC<ExecutorContext> *> contexts_;

    ContextCache() = default;
    ContextCache(ContextCache &&cache) noexcept
      : contexts_(std::move(cache.contexts_))
    {}
  };

  PerThread<ContextCache> context_cache_;

  DatabaseProxy db_proxy_;
  EventServerProxy event_server_proxy_;
};

inline ExecutorStateManager::CachedContextLookup
ExecutorStateManager::find_cached_executor_context(BlockID block_id)
{
  using enum CachedContextLookup::Outcome;
  std::scoped_lock g(context_cache_->lock_);
  auto it = context_cache_->contexts_.find(block_id);
  if (it == context_cache_->contexts_.end()) {
    return {.outcome = kMiss};
  }
  if (!it->second->try_acquire_reference()) [[unlikely]] {
    return {.outcome = kClosing};
  }
  return {.outcome = kAcquired, .ctx = it->second};
}

inline x23::MaybeAsync<PerThreadARC<ExecutorContext> *>
ExecutorStateManager::get_executor_context(BlockID block_id)
{
  const CachedContextLookup cached = find_cached_executor_context(block_id);
  if (cached.outcome == CachedContextLookup::Outcome::kMiss) {
    return get_executor_context_slow(block_id);
  }
  return cached.ctx;
}

} // namespace hogd
