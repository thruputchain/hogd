#pragma once

#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "exec_result.hh"
#include "hogd/base/log.h"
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
  PerThreadARCRef<ExecutorContext> get_executor_context(BlockID block_id);

  // Return ExecResultOK if successful, or ExecResultSystemError if the open
  // fails. Each block is opened once; a second open panics.
  x23::Async<ExecResult> open_proposal(BlockID new_proposal_id,
                                       BlockExecutionContext block_execution);
  x23::Async<ExecResult> open_validation(BlockID new_validation_id,
                                         BlockExecutionContext block_execution);
  // Closes a block opened above. ExecResultSystemError if it is not open or
  // is already closing.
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

  PerThreadARCRef<ExecutorContext> get_executor_context_slow(BlockID block_id);

  using FreeSnapshotCaches =
      x23::MVar<std::vector<std::unique_ptr<StorageSnapshotCache>>>;

  // Resets the cache, freeing each entry the block loaded, and keeps it in
  // [free_caches] for a later block. Must not run under active_blocks_lock_.
  static void
  recycle_snapshot_cache(FreeSnapshotCaches &free_caches,
                         std::unique_ptr<StorageSnapshotCache> snapshot_cache);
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
    // Set by remove_block(); the block stays until gc erases it.
    bool closing{false};
  };

#ifdef NDEBUG
  using mutex_type = std::mutex;
#else
  using mutex_type = ThreadCheckedMutex<std::mutex>;
#endif

  // Guards active_blocks_. Never held across a co_await, which
  // ThreadCheckedMutex checks in debug builds.
  mutex_type active_blocks_lock_;

  std::unordered_map<BlockID, ActiveBlock> active_blocks_;
  constexpr static size_t kMaxCachedSnapshotCaches = 16;
  // Not under active_blocks_lock_, so returning a cache does not queue behind
  // block opens. Shared: a pool worker can return one after this is destroyed.
  std::shared_ptr<FreeSnapshotCaches> free_snapshot_caches_ =
      std::make_shared<FreeSnapshotCaches>();

  PerThreadARCCache<BlockID, ExecutorContext> context_cache_;

  DatabaseProxy db_proxy_;
  EventServerProxy event_server_proxy_;
};

inline PerThreadARCRef<ExecutorContext>
ExecutorStateManager::get_executor_context(BlockID block_id)
{
  if (auto cached =
          context_cache_.visit(block_id,
                               [](PerThreadARC<ExecutorContext> &ctx) {
                                 return ctx.try_acquire_reference() ? &ctx
                                                                    : nullptr;
                               })) {
    return PerThreadARCRef<ExecutorContext>(*cached);
  }
  return get_executor_context_slow(block_id);
}

} // namespace hogd
