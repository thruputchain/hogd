#pragma once

#include <chrono>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "exec_result.hh"
#include "hogd/base/log.h"
#include "hogd/base/perthread.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/stall_watchdog.h"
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

namespace hogd {

class ExecutorStateManager {
public:
  // A block still open after [kBlockStallThreshold] logs [describe_executor]
  // (by default, [describe()]) until it is gone.
  ExecutorStateManager(std::unique_ptr<DatabaseProxy> db_proxy,
                       std::unique_ptr<EventServerProxy> event_server_proxy,
                       StallWatchdog::Describe describe_executor = {})
    : db_proxy_(std::move(db_proxy)),
      event_server_proxy_(std::move(event_server_proxy)),
      describe_executor_(std::move(describe_executor))
  {}

  // Stops the block watchdogs before the members their reports read.
  ~ExecutorStateManager();

  ExecutorStateManager(const ExecutorStateManager &) = delete;
  ExecutorStateManager &operator=(const ExecutorStateManager &) = delete;
  ExecutorStateManager(ExecutorStateManager &&) = delete;
  ExecutorStateManager &operator=(ExecutorStateManager &&) = delete;

  static constexpr std::chrono::seconds kBlockStallThreshold{30};

  // This acquires a reference to the executor context, if the returned value is
  // not null. The caller must eventually release the reference and, if
  // appropriate, call gc_executor_context().
  x23::MaybeAsync<PerThreadARC<ExecutorContext> *>
  get_executor_context(BlockID block_id);

  // return ExecResultOk if successful, or ExecResultSystemError if
  // the block_id already exists and is of a different mode.
  // These increase the reference count of the executor context.
  // [watchdog], if given, is told which step is running.
  x23::Async<ExecResult> open_proposal(BlockID new_proposal_id,
                                       BlockExecutionContext block_execution,
                                       StallWatchdog *watchdog = nullptr);
  x23::Async<ExecResult> open_validation(BlockID new_validation_id,
                                         BlockExecutionContext block_execution,
                                         StallWatchdog *watchdog = nullptr);
  // Decreases the reference count of the executor context.
  x23::Async<ExecResult> remove_block(BlockID block_id,
                                      StallWatchdog *watchdog = nullptr);

  // All references to the executor context must be released before calling
  // this. Returns failure if a late event-server error is observed while
  // draining straggler event callbacks (Abandon is treated as
  // working-as-intended and reported as success), or success if the final
  // drain was clean.
  [[nodiscard]] x23::Async<SystemStatus<void>>
  gc_executor_context(BlockID block_id, StallWatchdog *watchdog = nullptr);

  // For stall reports: every open block, who holds active_blocks_lock_, and
  // the hog_db and hog-event calls in flight. Takes no lock a stuck block
  // operation can hold.
  std::string describe() const;
  // One block and who holds active_blocks_lock_, for a stuck open or finish.
  std::string describe_block(BlockID block_id) const;

private:
  // Taken by value, not by reference: these are coroutines, and a reference
  // parameter would dangle across the first suspension.
  x23::Async<ExecResult> open_block(BlockID block_id, ExecutionMode mode,
                                    BlockExecutionContext block_execution,
                                    StallWatchdog *watchdog);

  x23::Async<PerThreadARC<ExecutorContext> *>
  get_executor_context_slow(BlockID block_id);

  // The active_blocks_lock_ half of remove_block(), split out so the lock is
  // released through reset_and_return rather than by ~CoroGuard. Returns the
  // result so far and whether this caller took the last reference.
  x23::Async<std::pair<ExecResult, bool>>
  remove_block_locked(BlockID block_id, StallWatchdog *watchdog);

  void
  stash_snapshot_cache(std::unique_ptr<StorageSnapshotCache> snapshot_cache,
                       TracedCoroGuard const &g);
  std::unique_ptr<StorageSnapshotCache>
  get_snapshot_cache(BlockID block_id,
                     BlockExecutionContext const &block_execution,
                     TracedCoroGuard const &g);

  // What stall reports know about one block in [active_blocks_]. Kept apart,
  // under a plain mutex, because a stuck operation can hold
  // active_blocks_lock_ for good.
  struct BlockTrace {
    ExecutionMode mode;
    BlockHeight height;
    StallWatchdog::Clock::time_point opened;
    // Lives in [active_blocks_]; untrace_block() runs before it is erased.
    const ExecutorContext *context;
    int open_count = 1;
    bool closing = false;
    double open_ms = 0;
    // Set by the remove_block() that dropped the last open count.
    uint32_t emits_at_close = 0;
    double close_lock_ms = 0;
    double close_drain_ms = 0;
    double close_event_ms = 0;
    std::unique_ptr<StallWatchdog> watchdog;
  };

  // Neither holds [block_traces_mutex_] while creating or destroying a
  // StallWatchdog: the watchdog's report takes that mutex under the
  // registry's.
  void trace_block(BlockID block_id, ExecutionMode mode, BlockHeight height,
                   const ExecutorContext *context, double open_ms);
  [[nodiscard]] std::optional<BlockTrace> untrace_block(BlockID block_id);
  // Applies [update] to the block's trace, if it has one.
  void update_trace(BlockID block_id, auto update)
  {
    std::scoped_lock lock(block_traces_mutex_);
    if (auto it = block_traces_.find(block_id); it != block_traces_.end()) {
      update(it->second);
    }
  }
  static std::string describe_trace_locked(BlockID block_id,
                                           BlockTrace const &trace);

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
  LockOwnerTrace active_blocks_lock_trace_;

  std::unordered_map<BlockID, ActiveBlock> active_blocks_;
  constexpr static size_t kMaxCachedSnapshotCaches = 16;
  std::vector<std::unique_ptr<StorageSnapshotCache>> free_snapshot_caches_;

  struct ContextCache {
    std::mutex lock_;
    std::unordered_map<BlockID, PerThreadARC<ExecutorContext> *> contexts_;

    ContextCache() = default;
    ContextCache(ContextCache &&cache) noexcept
      : contexts_(std::move(cache.contexts_))
    {}
  };

  PerThread<ContextCache> context_cache_;

  std::unique_ptr<DatabaseProxy> db_proxy_;
  std::unique_ptr<EventServerProxy> event_server_proxy_;

  const StallWatchdog::Describe describe_executor_;
  mutable std::mutex block_traces_mutex_;
  std::map<BlockID, BlockTrace> block_traces_;
};

inline x23::MaybeAsync<PerThreadARC<ExecutorContext> *>
ExecutorStateManager::get_executor_context(BlockID block_id)
{
  {
    std::scoped_lock g(context_cache_->lock_);
    if (auto it = context_cache_->contexts_.find(block_id);
        it != context_cache_->contexts_.end()) {
      if (!it->second->try_acquire_reference()) [[unlikely]]
        return {nullptr};
      return {it->second};
    }
  }
  return get_executor_context_slow(block_id);
}

} // namespace hogd
