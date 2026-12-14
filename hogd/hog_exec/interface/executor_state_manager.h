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
#include "hogd/base/thread_checked_mutex.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/execution_mode.h"
#include "hogd/hog_exec/interface/executor_context.h"
#include "hogd/hog_exec/runtime/event_server_proxy.h"
#include "hogd/hog_exec/runtime/item/database_proxy.h"
#include "hogd/hog_exec/runtime/item/storage_snapshot_cache.h"
#include "rpc_types.hh"
#include "x23/async.h"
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
  PerThreadARC<ExecutorContext> *get_executor_context(BlockID block_id);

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

#ifdef NDEBUG
  using mutex_type = std::mutex;
#else
  using mutex_type = ThreadCheckedMutex<std::mutex>;
#endif

  // open_block() of a block that is already in active_blocks_: bumps its
  // count if the open agrees with it and it is not closing. [lock] is the
  // held active_blocks_lock_.
  static ExecResult open_existing(ActiveBlock &block, BlockID block_id,
                                  ExecutionMode mode,
                                  BlockExecutionContext const &block_execution,
                                  std::scoped_lock<mutex_type> const &lock);

  // Guards active_blocks_. Never held across a co_await, which
  // ThreadCheckedMutex checks in debug builds.
  mutex_type active_blocks_lock_;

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

} // namespace hogd
