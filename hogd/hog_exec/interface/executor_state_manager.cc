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
#include "x23/corosync.h"

namespace hogd {

x23::Async<PerThreadARC<ExecutorContext> *>
ExecutorStateManager::get_executor_context_slow(BlockID block_id)
{
  using result_t = PerThreadARC<ExecutorContext> *;
  PerThreadARC<ExecutorContext> *ctx = nullptr;

  x23::CoroGuard g;
  co_await g(active_blocks_lock_);

  if (auto it = active_blocks_.find(block_id); it != active_blocks_.end()) {
    ctx = &it->second.context;
  }
  if (!ctx) {
    co_await g.reset_and_return(result_t{nullptr});
    panic("unreachable");
  }

  if (!ctx->try_acquire_reference()) [[unlikely]] {
    co_await g.reset_and_return(result_t{nullptr});
    panic("unreachable");
  }

  // cache in threadlocal so we avoid contention on the active_blocks_ map
  {
    std::scoped_lock cache_guard(context_cache_->lock_);
    context_cache_->contexts_.emplace(block_id, ctx);
  }
  co_await g.reset_and_return(ctx);
  panic("unreachable");
}

x23::Async<ExecResult>
ExecutorStateManager::open_block(BlockID new_block_id, ExecutionMode mode,
                                 BlockExecutionContext block_execution)
{
  auto [result, unused_cache] =
      co_await open_block_locked(new_block_id, mode, block_execution);
  if (unused_cache != nullptr) {
    recycle_snapshot_cache(std::move(unused_cache));
  }
  co_return result;
}

// Split from open_block() so a snapshot cache the open took but did not
// install is recycled after active_blocks_lock_ is released, not under it.
x23::Async<std::pair<ExecResult, std::unique_ptr<StorageSnapshotCache>>>
ExecutorStateManager::open_block_locked(BlockID new_block_id,
                                        ExecutionMode mode,
                                        BlockExecutionContext block_execution)
{
  using result_t = std::pair<ExecResult, std::unique_ptr<StorageSnapshotCache>>;
  x23::CoroGuard g;
  co_await g(active_blocks_lock_);

  if (auto it = active_blocks_.find(new_block_id); it != active_blocks_.end()) {
    // Increase the refcount on an existing block
    if (it->second.context.get().mode() != mode) {
      co_await g.reset_and_return(
          result_t{ExecResult::ExecResultSystemError, nullptr});
      panic("unreachable");
    }
    // Two opens disagreeing about the block's facts is a scheduler bug, not
    // a refcount bump.
    if (auto const &open = it->second.context.get().block_execution();
        open.block_height != block_execution.block_height ||
        open.block_timepoint != block_execution.block_timepoint) {
      error("Tried to reopen block {} with a different execution context "
            "(height {} vs {}, timepoint {} vs {})",
            new_block_id, open.block_height, block_execution.block_height,
            open.block_timepoint, block_execution.block_timepoint);
      co_await g.reset_and_return(
          result_t{ExecResult::ExecResultSystemError, nullptr});
      panic("unreachable");
    }
    if (it->second.open_block_count <= 0) {
      error("Tried to reopen block {} that is closing", new_block_id);
      co_await g.reset_and_return(
          result_t{ExecResult::ExecResultSystemError, nullptr});
      panic("unreachable");
    }
    assert(it->second.open_block_count > 0);
    it->second.open_block_count++;
    trace("Increased ref count on existing block {} in mode {}", new_block_id,
          mode);
    co_await g.reset_and_return(result_t{ExecResult::ExecResultOK, nullptr});
    panic("unreachable");
  }

  // Create a new block
  // GCC 15 has an assert that ptr is not null when dereferencing, which gcc14
  // and clang21 lack.
  assert(db_proxy_);
  assert(event_server_proxy_);

  std::unique_ptr<StorageSnapshotCache> snapshot_cache =
      get_snapshot_cache(new_block_id, block_execution);

  auto load_db_tip_res = co_await snapshot_cache->load_db_tip();
  if (!load_db_tip_res.has_value()) [[unlikely]] {
    error("Failed to load db tip for block {}: {}", new_block_id,
          load_db_tip_res.error());
    co_await g.reset_and_return(
        result_t{ExecResult::ExecResultSystemError, std::move(snapshot_cache)});
    panic("unreachable");
  }

  [[maybe_unused]] auto [_, inserted] = active_blocks_.emplace(
      std::piecewise_construct, std::forward_as_tuple(new_block_id),
      std::forward_as_tuple(mode, new_block_id, *db_proxy_,
                            std::move(snapshot_cache), *event_server_proxy_));
  assert(inserted);

  // Notify event server that we've opened a block
  auto open_res = co_await event_server_proxy_->open_block(new_block_id);
  if (!open_res.has_value()) [[unlikely]] {
    error("Failed to notify event server of block open: {}", new_block_id);
    auto it = active_blocks_.find(new_block_id);
    CHECK(it != active_blocks_.end());
    auto unused_cache = it->second.context.get().extract_snapshot_cache();
    active_blocks_.erase(it);
    co_await g.reset_and_return(
        result_t{ExecResult::ExecResultSystemError, std::move(unused_cache)});
    panic("unreachable");
  }

  trace("Opened new block {} in mode {}", new_block_id, mode);
  co_await g.reset_and_return(result_t{ExecResult::ExecResultOK, nullptr});
  panic("unreachable");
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
  auto [result, do_gc] = co_await remove_block_locked(block_id);
  if (do_gc) {
    // We hold the last reference, so gc runs here before we return: a late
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

// Split from remove_block() so active_blocks_lock_ is released through
// reset_and_return. Releasing it by letting ~CoroGuard run resumes the next
// waiter as a nested call on this stack, which under contention nests once per
// waiter and grows the stack without bound.
x23::Async<std::pair<ExecResult, bool>>
ExecutorStateManager::remove_block_locked(BlockID block_id)
{
  using result_t = std::pair<ExecResult, bool>;
  ExecResult result = ExecResult::ExecResultOK;
  bool do_gc = false;
  {
    x23::CoroGuard g;
    co_await g(active_blocks_lock_);
    auto it = active_blocks_.find(block_id);
    if (it == active_blocks_.end()) {
      error("Tried to remove block {} that does not exist", block_id);
      co_await g.reset_and_return(
          result_t{ExecResult::ExecResultSystemError, false});
      panic("unreachable");
    }
    if (it->second.open_block_count <= 0) [[unlikely]] {
      // Validate before mutating: a stray remove on an already-closing block
      // (count 0) must not leave the count at -1, which would defeat the
      // reopen guard in open_block and let a shut-down context be revived.
      error("Tried to remove block {} that has a non-positive open_block_count",
            block_id);
      co_await g.reset_and_return(
          result_t{ExecResult::ExecResultSystemError, false});
      panic("unreachable");
    }
    it->second.open_block_count--;

    if (it->second.open_block_count == 0) {
      if (it->second.context.initiate_shutdown()) {
        do_gc = true;
      }
      auto event_error = co_await it->second.context.get().await_event_return();

      // Notify event server that we're closing our handle to this block
      auto close_res = co_await event_server_proxy_->close_block(block_id);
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
    }
    co_await g.reset_and_return(result_t{result, do_gc});
    panic("unreachable");
  }
}

x23::Async<SystemStatus<void>>
ExecutorStateManager::gc_executor_context(BlockID block_id)
{
  trace("Garbage collecting state for block {}", block_id);
  auto [status, snapshot_cache] = co_await gc_executor_context_locked(block_id);
  // The block is gone from active_blocks_ and nothing else holds its cache, so
  // freeing what it loaded holds up no other block.
  CHECK(snapshot_cache != nullptr);
  const StorageSnapshotCache::Stats loaded = snapshot_cache->stats();
  const auto recycle_start = std::chrono::steady_clock::now();
  recycle_snapshot_cache(std::move(snapshot_cache));
  const std::chrono::duration<double> recycle_seconds =
      std::chrono::steady_clock::now() - recycle_start;
  record_block_snapshot_cache(
      BlockSnapshotCacheSample{.items = loaded.snapshot_items,
                               .item_bytes = loaded.snapshot_item_bytes,
                               .contracts = loaded.contracts,
                               .contract_bytes = loaded.contract_bytes,
                               .reset_seconds = recycle_seconds.count()});
  co_return status;
}

// Split from gc_executor_context() so the block's snapshot cache is reset
// after active_blocks_lock_ is released, not under it.
x23::Async<std::pair<SystemStatus<void>, std::unique_ptr<StorageSnapshotCache>>>
ExecutorStateManager::gc_executor_context_locked(BlockID block_id)
{
  using result_t =
      std::pair<SystemStatus<void>, std::unique_ptr<StorageSnapshotCache>>;
  // The blockID must already have had shutdown initiated.
  x23::CoroGuard g;
  co_await g(active_blocks_lock_);

  auto it = active_blocks_.find(block_id);
  assert(it != active_blocks_.end());

  // remove_block() waits before close_block() on the normal shutdown path, but
  // in-flight propose/validate RPCs can still spawn detached event callbacks
  // before the final release_reference() hands off cleanup. Drain again here
  // before recycling the ExecutorContext.
  auto event_error = co_await it->second.context.get().await_event_return();

  auto ul = context_cache_.lock_threads();
  context_cache_.for_each(ul, [block_id](ContextCache &cache) {
    std::scoped_lock g(cache.lock_);
    cache.contexts_.erase(block_id);
  });

  auto snapshot_cache = it->second.context.get().extract_snapshot_cache();
  active_blocks_.erase(it);

  // Abandon here is working-as-intended: this drain runs after close_block()
  // has been sent, so a straggler emit rejected with BadBlockID is expected.
  // Any other late error is a genuine failure the caller must surface.
  if (!event_error.has_value()) {
    co_await g.reset_and_return(
        result_t{SystemStatus<void>{}, std::move(snapshot_cache)});
    panic("unreachable");
  }
  if (event_error.value() == SystemErrorCode::Abandon) {
    warn("Dropped events for block {}: a straggler emit was rejected with "
         "Abandon after close_block (working-as-intended)",
         block_id);
    co_await g.reset_and_return(
        result_t{SystemStatus<void>{}, std::move(snapshot_cache)});
    panic("unreachable");
  }
  co_await g.reset_and_return(
      result_t{SystemStatus<void>{SystemError{event_error.value()}},
               std::move(snapshot_cache)});
  panic("unreachable");
}

void
ExecutorStateManager::recycle_snapshot_cache(
    std::unique_ptr<StorageSnapshotCache> snapshot_cache)
{
  CHECK(snapshot_cache != nullptr);
  // NOLINTNEXTLINE(readability-ambiguous-smartptr-reset-call)
  snapshot_cache->reset();

  std::scoped_lock guard(free_snapshot_caches_lock_);
  if (free_snapshot_caches_.size() < kMaxCachedSnapshotCaches) {
    free_snapshot_caches_.emplace_back(std::move(snapshot_cache));
  }
}

std::unique_ptr<StorageSnapshotCache>
ExecutorStateManager::get_snapshot_cache(
    BlockID block_id, BlockExecutionContext const &block_execution)
{
  std::unique_ptr<StorageSnapshotCache> out;
  {
    std::scoped_lock guard(free_snapshot_caches_lock_);
    if (!free_snapshot_caches_.empty()) {
      out = std::move(free_snapshot_caches_.back());
      free_snapshot_caches_.pop_back();
    }
  }
  if (out == nullptr) {
    return std::make_unique<StorageSnapshotCache>(block_id, block_execution,
                                                  *db_proxy_);
  }
  out->set_block_id(block_id);
  // A recycled cache still carries the previous block's context.
  out->set_block_execution_context(block_execution);
  return out;
}

} // namespace hogd
