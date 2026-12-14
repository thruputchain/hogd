#include "hogd/hog_exec/interface/executor_state_manager.h"

#include <cassert>
#include <chrono>
#include <memory>
#include <mutex>
#include <tuple>
#include <utility>

#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/log.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/execution_mode.h"
#include "hogd/hog_exec/interface/executor_context.h"
#include "hogd/hog_exec/runtime/item/storage_snapshot_cache.h"
#include "hogd/hog_exec/shared.h"
#include "rpc_types.hh"
#include "x23/async.h"

namespace hogd {

PerThreadARC<ExecutorContext> *
ExecutorStateManager::get_executor_context(BlockID block_id)
{
  {
    std::scoped_lock g(context_cache_->lock_);
    if (auto it = context_cache_->contexts_.find(block_id);
        it != context_cache_->contexts_.end()) {
      if (!it->second->try_acquire_reference()) [[unlikely]] {
        return nullptr;
      }
      return it->second;
    }
  }

  std::scoped_lock g(active_blocks_lock_);
  auto it = active_blocks_.find(block_id);
  if (it == active_blocks_.end() ||
      !it->second.context.try_acquire_reference()) {
    return nullptr;
  }
  // cache in threadlocal so we avoid contention on the active_blocks_ map
  {
    std::scoped_lock cache_guard(context_cache_->lock_);
    context_cache_->contexts_.emplace(block_id, &it->second.context);
  }
  return &it->second.context;
}

ExecResult
ExecutorStateManager::open_existing(
    ActiveBlock &block, BlockID block_id, ExecutionMode mode,
    BlockExecutionContext const &block_execution,
    std::scoped_lock<mutex_type> const & /*lock*/)
{
  if (block.context.get().mode() != mode) {
    return ExecResult::ExecResultSystemError;
  }
  // Two opens disagreeing about the block's facts is a scheduler bug, not
  // a refcount bump.
  if (auto const &open = block.context.get().block_execution();
      open.block_height != block_execution.block_height ||
      open.block_timepoint != block_execution.block_timepoint) {
    error("Tried to reopen block {} with a different execution context "
          "(height {} vs {}, timepoint {} vs {})",
          block_id, open.block_height, block_execution.block_height,
          open.block_timepoint, block_execution.block_timepoint);
    return ExecResult::ExecResultSystemError;
  }
  if (block.open_block_count <= 0) {
    error("Tried to reopen block {} that is closing", block_id);
    return ExecResult::ExecResultSystemError;
  }
  block.open_block_count++;
  trace("Increased ref count on existing block {} in mode {}", block_id, mode);
  return ExecResult::ExecResultOK;
}

x23::Async<ExecResult>
ExecutorStateManager::open_block(BlockID new_block_id, ExecutionMode mode,
                                 BlockExecutionContext block_execution)
{
  {
    std::scoped_lock g(active_blocks_lock_);
    if (auto it = active_blocks_.find(new_block_id);
        it != active_blocks_.end()) {
      co_return open_existing(it->second, new_block_id, mode, block_execution,
                              g);
    }
  }

  // A new block. Its tip load and event-server open run with no lock held,
  // and it is published only once both succeed, so lookups never see it half
  // open. A concurrent open of the same block may run them too; the loser
  // undoes its event-server open below.
  std::unique_ptr<StorageSnapshotCache> snapshot_cache =
      get_snapshot_cache(new_block_id, block_execution);

  auto load_db_tip_res = co_await snapshot_cache->load_db_tip();
  if (!load_db_tip_res.has_value()) [[unlikely]] {
    error("Failed to load db tip for block {}: {}", new_block_id,
          load_db_tip_res.error());
    recycle_snapshot_cache(std::move(snapshot_cache));
    co_return ExecResult::ExecResultSystemError;
  }

  // Notify event server that we've opened a block
  auto open_res = co_await event_server_proxy_.open_block(new_block_id);
  if (!open_res.has_value()) [[unlikely]] {
    error("Failed to notify event server of block open: {}", new_block_id);
    recycle_snapshot_cache(std::move(snapshot_cache));
    co_return ExecResult::ExecResultSystemError;
  }

  ExecResult result = ExecResult::ExecResultOK;
  std::unique_ptr<StorageSnapshotCache> unused_cache;
  {
    std::scoped_lock g(active_blocks_lock_);
    if (auto it = active_blocks_.find(new_block_id);
        it != active_blocks_.end()) {
      result =
          open_existing(it->second, new_block_id, mode, block_execution, g);
      unused_cache = std::move(snapshot_cache);
    }
    else {
      active_blocks_.emplace(std::piecewise_construct,
                             std::forward_as_tuple(new_block_id),
                             std::forward_as_tuple(mode, new_block_id,
                                                   db_proxy_,
                                                   std::move(snapshot_cache),
                                                   event_server_proxy_));
    }
  }
  if (unused_cache == nullptr) {
    trace("Opened new block {} in mode {}", new_block_id, mode);
    co_return ExecResult::ExecResultOK;
  }

  // A concurrent open published the block first. Give back the event-server
  // handle opened above.
  if (auto close_res = co_await event_server_proxy_.close_block(new_block_id);
      !close_res.has_value()) [[unlikely]] {
    error("Failed to notify event server of block close: {}", new_block_id);
  }
  recycle_snapshot_cache(std::move(unused_cache));
  co_return result;
}

x23::Async<ExecResult>
ExecutorStateManager::open_proposal(BlockID new_proposal_id,
                                    BlockExecutionContext block_execution)
{
  return open_block(new_proposal_id, ExecutionMode::kProposing,
                    block_execution);
}

x23::Async<ExecResult>
ExecutorStateManager::open_validation(BlockID new_validation_id,
                                      BlockExecutionContext block_execution)
{
  return open_block(new_validation_id, ExecutionMode::kValidating,
                    block_execution);
}

x23::Async<ExecResult>
ExecutorStateManager::remove_block(BlockID block_id)
{
  trace("Removing reference to block {}", block_id);
  PerThreadARC<ExecutorContext> *ctx = nullptr;
  {
    std::scoped_lock g(active_blocks_lock_);
    auto it = active_blocks_.find(block_id);
    if (it == active_blocks_.end()) {
      error("Tried to remove block {} that does not exist", block_id);
      co_return ExecResult::ExecResultSystemError;
    }
    if (it->second.open_block_count <= 0) [[unlikely]] {
      // Validate before mutating: a stray remove on an already-closing block
      // (count 0) must not leave the count at -1, which would defeat the
      // reopen guard in open_block and let a shut-down context be revived.
      error("Tried to remove block {} that has a non-positive open_block_count",
            block_id);
      co_return ExecResult::ExecResultSystemError;
    }
    if (--it->second.open_block_count > 0) {
      co_return ExecResult::ExecResultOK;
    }
    // Hold a reference across the close below. It keeps the context alive
    // with no lock held, and since gc runs on the last release, it keeps gc
    // from running before close_block() has been sent.
    ctx = &it->second.context;
    CHECK(ctx->try_acquire_reference());
    CHECK(!ctx->initiate_shutdown());
  }

  ExecResult result = ExecResult::ExecResultOK;
  auto event_error = co_await ctx->get().await_event_return();

  // Notify event server that we're closing our handle to this block
  auto close_res = co_await event_server_proxy_.close_block(block_id);
  if (!close_res.has_value()) [[unlikely]] {
    error("Failed to notify event server of block close: {}", block_id);
    result = ExecResult::ExecResultSystemError;
  }

  if (event_error.has_value()) [[unlikely]] {
    switch (event_error.value()) {
    case SystemErrorCode::Abandon:
      result = ExecResult::ExecResultSystemError;
      break;
    case SystemErrorCode::ValidationFailure:
      result = ExecResult::ExecResultTxValidationFailure;
      break;
    case SystemErrorCode::Unrecoverable:
      error("Unrecoverable: Received system unrecoverable error code from "
            "event server");
      result = ExecResult::ExecResultUnrecoverable;
      break;
    default:
      error("Unrecoverable: Received unhandled system error code from "
            "event server: {}",
            event_error.value());
      result = ExecResult::ExecResultUnrecoverable;
      break;
    }
  }

  if (ctx->release_reference()) {
    // We held the last reference, so gc runs here before we return: a late
    // event error from a straggler callback can still be folded into the
    // finish_block result. (gc_executor_context filters Abandon as WAI; the
    // only remaining code an emit can produce is Unrecoverable.)
    if (auto gc_status = co_await gc_executor_context(block_id);
        !gc_status.has_value()) [[unlikely]] {
      error("Unrecoverable: late event-server error {} during gc of block {}",
            std::to_underlying(gc_status.error().code()), block_id);
      result = ExecResult::ExecResultUnrecoverable;
    }
  }
  co_return result;
}

x23::Async<SystemStatus<void>>
ExecutorStateManager::gc_executor_context(BlockID block_id)
{
  trace("Garbage collecting state for block {}", block_id);
  // The blockID must already have had shutdown initiated.
  PerThreadARC<ExecutorContext> *ctx = nullptr;
  {
    std::scoped_lock g(active_blocks_lock_);
    auto it = active_blocks_.find(block_id);
    CHECK(it != active_blocks_.end());
    ctx = &it->second.context;
  }

  // remove_block() waits before close_block() on the normal shutdown path, but
  // in-flight propose/validate RPCs can still spawn detached event callbacks
  // before the final release_reference() hands off cleanup. Drain again here
  // before recycling the ExecutorContext. Shutdown has started, so nothing new
  // can reference it, and only this call erases it.
  auto event_error = co_await ctx->get().await_event_return();

  std::unique_ptr<StorageSnapshotCache> snapshot_cache;
  {
    std::scoped_lock g(active_blocks_lock_);
    auto ul = context_cache_.lock_threads();
    context_cache_.for_each(ul, [block_id](ContextCache &cache) {
      std::scoped_lock cache_guard(cache.lock_);
      cache.contexts_.erase(block_id);
    });
    auto it = active_blocks_.find(block_id);
    CHECK(it != active_blocks_.end());
    snapshot_cache = it->second.context.get().extract_snapshot_cache();
    active_blocks_.erase(it);
  }

  // The block is gone from active_blocks_ and nothing else holds its cache, so
  // freeing what it loaded holds up no other block.
  CHECK(snapshot_cache != nullptr);
  const auto recycle_start = std::chrono::steady_clock::now();
  recycle_snapshot_cache(std::move(snapshot_cache));
  const std::chrono::duration<double> recycle_seconds =
      std::chrono::steady_clock::now() - recycle_start;
  snapshot_cache_reset_seconds_metric.record(recycle_seconds.count());

  // Abandon here is working-as-intended: this drain runs after close_block()
  // has been sent, so a straggler emit rejected with BadBlockID is expected.
  // Any other late error is a genuine failure the caller must surface.
  if (!event_error.has_value()) {
    co_return SystemStatus<void>{};
  }
  if (event_error.value() == SystemErrorCode::Abandon) {
    warn("Dropped events for block {}: a straggler emit was rejected with "
         "Abandon after close_block (working-as-intended)",
         block_id);
    co_return SystemStatus<void>{};
  }
  co_return SystemStatus<void>{SystemError{event_error.value()}};
}

void
ExecutorStateManager::recycle_snapshot_cache(
    std::unique_ptr<StorageSnapshotCache> snapshot_cache)
{
  CHECK(snapshot_cache != nullptr);
  // NOLINTNEXTLINE(readability-ambiguous-smartptr-reset-call)
  snapshot_cache->reset();

  if (auto pool = free_snapshot_caches_.take();
      pool->size() < kMaxCachedSnapshotCaches) {
    pool->emplace_back(std::move(snapshot_cache));
  }
}

std::unique_ptr<StorageSnapshotCache>
ExecutorStateManager::get_snapshot_cache(
    BlockID block_id, BlockExecutionContext const &block_execution)
{
  std::unique_ptr<StorageSnapshotCache> out;
  if (auto pool = free_snapshot_caches_.take(); !pool->empty()) {
    out = std::move(pool->back());
    pool->pop_back();
  }
  if (out == nullptr) {
    snapshot_cache_created_count_metric.increment();
    return std::make_unique<StorageSnapshotCache>(block_id, block_execution,
                                                  db_proxy_);
  }
  out->set_block_id(block_id);
  // A recycled cache still carries the previous block's context.
  out->set_block_execution_context(block_execution);
  return out;
}

} // namespace hogd
