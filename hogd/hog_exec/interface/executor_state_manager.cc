#include "hogd/hog_exec/interface/executor_state_manager.h"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ratio>
#include <string>
#include <tuple>
#include <utility>

#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/log.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/stall_watchdog.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/execution_mode.h"
#include "hogd/hog_exec/interface/executor_context.h"
#include "hogd/hog_exec/runtime/item/storage_snapshot_cache.h"
#include "rpc_types.hh"
#include "types.hh"
#include "x23/async.h"

namespace hogd {

namespace {

using Clock = StallWatchdog::Clock;

double
ms_since(Clock::time_point start)
{
  return std::chrono::duration<double, std::milli>(Clock::now() - start)
      .count();
}

void
set_stage(StallWatchdog *watchdog, const char *stage)
{
  if (watchdog != nullptr) {
    watchdog->stage(stage);
  }
}

const char *
block_kind(ExecutionMode mode)
{
  return mode == ExecutionMode::kProposing ? "proposal" : "validation";
}

} // namespace

ExecutorStateManager::~ExecutorStateManager()
{
  std::map<BlockID, BlockTrace> traces;
  {
    std::scoped_lock lock(block_traces_mutex_);
    traces.swap(block_traces_);
  }
  // [traces], and with them the watchdogs, go here, outside the lock.
}

x23::Async<PerThreadARC<ExecutorContext> *>
ExecutorStateManager::get_executor_context_slow(BlockID block_id)
{
  using result_t = PerThreadARC<ExecutorContext> *;
  PerThreadARC<ExecutorContext> *ctx = nullptr;

  TracedCoroGuard g(active_blocks_lock_trace_, "get_executor_context");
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
                                 BlockExecutionContext block_execution,
                                 StallWatchdog *watchdog)
{
  const Clock::time_point started = Clock::now();
  set_stage(watchdog, "waiting for active_blocks_lock_");
  TracedCoroGuard g(active_blocks_lock_trace_, "open_block");
  co_await g(active_blocks_lock_);

  if (auto it = active_blocks_.find(new_block_id); it != active_blocks_.end()) {
    // Increase the refcount on an existing block
    if (it->second.context.get().mode() != mode) {
      co_await g.reset_and_return(ExecResult::ExecResultSystemError);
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
      co_await g.reset_and_return(ExecResult::ExecResultSystemError);
      panic("unreachable");
    }
    if (it->second.open_block_count <= 0) {
      error("Tried to reopen block {} that is closing", new_block_id);
      co_await g.reset_and_return(ExecResult::ExecResultSystemError);
      panic("unreachable");
    }
    assert(it->second.open_block_count > 0);
    it->second.open_block_count++;
    update_trace(new_block_id,
                 [count = it->second.open_block_count](BlockTrace &trace) {
                   trace.open_count = count;
                 });
    trace("Increased ref count on existing block {} in mode {}", new_block_id,
          mode);
    co_await g.reset_and_return(ExecResult::ExecResultOK);
    panic("unreachable");
  }

  // Create a new block
  // GCC 15 has an assert that ptr is not null when dereferencing, which gcc14
  // and clang21 lack.
  assert(db_proxy_);
  assert(event_server_proxy_);

  std::unique_ptr<StorageSnapshotCache> snapshot_cache =
      get_snapshot_cache(new_block_id, block_execution, g);

  set_stage(watchdog, "loading the db tip");
  g.relabel("open_block: loading the db tip");
  auto load_db_tip_res = co_await snapshot_cache->load_db_tip();
  if (!load_db_tip_res.has_value()) [[unlikely]] {
    error("Failed to load db tip for block {}: {}", new_block_id,
          load_db_tip_res.error());
    co_await g.reset_and_return(ExecResult::ExecResultSystemError);
    panic("unreachable");
  }

  [[maybe_unused]] auto [opened, inserted] = active_blocks_.emplace(
      std::piecewise_construct, std::forward_as_tuple(new_block_id),
      std::forward_as_tuple(mode, new_block_id, *db_proxy_,
                            std::move(snapshot_cache), *event_server_proxy_));
  assert(inserted);
  // Elements of an unordered_map keep their address until erased.
  const ExecutorContext *opened_context = &opened->second.context.get();

  // Notify event server that we've opened a block
  set_stage(watchdog, "hog-event open_block");
  g.relabel("open_block: hog-event open_block");
  auto open_res = co_await event_server_proxy_->open_block(new_block_id);
  if (!open_res.has_value()) [[unlikely]] {
    error("Failed to notify event server of block open: {}", new_block_id);
    auto it = active_blocks_.find(new_block_id);
    CHECK(it != active_blocks_.end());
    stash_snapshot_cache(it->second.context.get().extract_snapshot_cache(), g);
    active_blocks_.erase(it);
    co_await g.reset_and_return(ExecResult::ExecResultSystemError);
    panic("unreachable");
  }

  trace("Opened new block {} in mode {}", new_block_id, mode);
  trace_block(new_block_id, mode, block_execution.block_height, opened_context,
              ms_since(started));
  co_await g.reset_and_return(ExecResult::ExecResultOK);
  panic("unreachable");
}

x23::Async<ExecResult>
ExecutorStateManager::open_proposal(BlockID new_proposal_id,
                                    BlockExecutionContext block_execution,
                                    StallWatchdog *watchdog)
{
  return open_block(new_proposal_id, ExecutionMode::kProposing, block_execution,
                    watchdog);
}

x23::Async<ExecResult>
ExecutorStateManager::open_validation(BlockID new_validation_id,
                                      BlockExecutionContext block_execution,
                                      StallWatchdog *watchdog)
{
  return open_block(new_validation_id, ExecutionMode::kValidating,
                    block_execution, watchdog);
}

x23::Async<ExecResult>
ExecutorStateManager::remove_block(BlockID block_id, StallWatchdog *watchdog)
{
  trace("Removing reference to block {}", block_id);
  auto [result, do_gc] = co_await remove_block_locked(block_id, watchdog);
  if (do_gc) {
    // We hold the last reference, so gc runs here before we return: a late
    // event error from a straggler callback can still be folded into the
    // finish_block result. (gc_executor_context filters Abandon as WAI; the
    // only remaining code an emit can produce is Unrecoverable.)
    if (auto gc_status = co_await gc_executor_context(block_id, watchdog);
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
ExecutorStateManager::remove_block_locked(BlockID block_id,
                                          StallWatchdog *watchdog)
{
  using result_t = std::pair<ExecResult, bool>;
  ExecResult result = ExecResult::ExecResultOK;
  bool do_gc = false;
  {
    const Clock::time_point started = Clock::now();
    set_stage(watchdog, "waiting for active_blocks_lock_");
    TracedCoroGuard g(active_blocks_lock_trace_, "finish_block");
    co_await g(active_blocks_lock_);
    const double lock_ms = ms_since(started);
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
    update_trace(block_id,
                 [count = it->second.open_block_count](BlockTrace &trace) {
                   trace.open_count = count;
                   trace.closing = count == 0;
                 });

    if (it->second.open_block_count == 0) {
      if (it->second.context.initiate_shutdown()) {
        do_gc = true;
      }
      const std::uint32_t emits =
          it->second.context.get().pending_event_calls();
      set_stage(watchdog, "draining event emits");
      g.relabel("finish_block: draining event emits");
      const Clock::time_point drain_started = Clock::now();
      auto event_error = co_await it->second.context.get().await_event_return();
      const double drain_ms = ms_since(drain_started);

      // Notify event server that we're closing our handle to this block
      set_stage(watchdog, "hog-event close_block");
      g.relabel("finish_block: hog-event close_block");
      const Clock::time_point close_started = Clock::now();
      auto close_res = co_await event_server_proxy_->close_block(block_id);
      update_trace(block_id, [&](BlockTrace &trace) {
        trace.emits_at_close = emits;
        trace.close_lock_ms = lock_ms;
        trace.close_drain_ms = drain_ms;
        trace.close_event_ms = ms_since(close_started);
      });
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
ExecutorStateManager::gc_executor_context(BlockID block_id,
                                          StallWatchdog *watchdog)
{
  trace("Garbage collecting state for block {}", block_id);
  const Clock::time_point started = Clock::now();
  // The blockID must already have had shutdown initiated.
  set_stage(watchdog, "gc: waiting for active_blocks_lock_");
  TracedCoroGuard g(active_blocks_lock_trace_, "gc");
  co_await g(active_blocks_lock_);

  auto it = active_blocks_.find(block_id);
  assert(it != active_blocks_.end());

  // remove_block() waits before close_block() on the normal shutdown path, but
  // in-flight propose/validate RPCs can still spawn detached event callbacks
  // before the final release_reference() hands off cleanup. Drain again here
  // before recycling the ExecutorContext.
  set_stage(watchdog, "gc: draining event emits");
  g.relabel("gc: draining event emits");
  auto event_error = co_await it->second.context.get().await_event_return();

  set_stage(watchdog, "gc: clearing per-thread context caches");
  g.relabel("gc: clearing per-thread context caches");
  {
    // Release this before reset_and_return() below. It hands
    // active_blocks_lock_ to the next waiter and runs it on this thread at
    // once, but only queues our caller, and only the caller destroys this
    // frame. A lock_threads() lock still in the frame would stay held all that
    // time. That's the mutex PerThread takes to register a thread, so any
    // worker's first context_cache_ access would block on it, the waiter
    // included. Once those blocked workers include every worker that could
    // run our caller, the executor deadlocks.
    auto ul = context_cache_.lock_threads();
    context_cache_.for_each(ul, [block_id](ContextCache &cache) {
      std::scoped_lock g(cache.lock_);
      cache.contexts_.erase(block_id);
    });
  }

  stash_snapshot_cache(it->second.context.get().extract_snapshot_cache(), g);
  // Untrace first: the trace points into the context erased below.
  std::optional<BlockTrace> finished = untrace_block(block_id);
  active_blocks_.erase(it);
  if (finished) {
    info("finished block {} ({} at height {}) after {:.1f}s open: opened in "
         "{:.1f} ms; the last finish_block waited {:.1f} ms for "
         "active_blocks_lock_, drained {} event emits in {:.1f} ms, closed on "
         "hog-event in {:.1f} ms; gc {:.1f} ms",
         block_id, block_kind(finished->mode), finished->height,
         std::chrono::duration<double>(Clock::now() - finished->opened).count(),
         finished->open_ms, finished->close_lock_ms, finished->emits_at_close,
         finished->close_drain_ms, finished->close_event_ms, ms_since(started));
  }

  // Abandon here is working-as-intended: this drain runs after close_block()
  // has been sent, so a straggler emit rejected with BadBlockID is expected.
  // Any other late error is a genuine failure the caller must surface.
  if (!event_error.has_value()) {
    co_await g.reset_and_return(SystemStatus<void>{});
    panic("unreachable");
  }
  if (event_error.value() == SystemErrorCode::Abandon) {
    warn("Dropped events for block {}: a straggler emit was rejected with "
         "Abandon after close_block (working-as-intended)",
         block_id);
    co_await g.reset_and_return(SystemStatus<void>{});
    panic("unreachable");
  }
  co_await g.reset_and_return(
      SystemStatus<void>{SystemError{event_error.value()}});
  panic("unreachable");
}

void
ExecutorStateManager::stash_snapshot_cache(
    std::unique_ptr<StorageSnapshotCache> snapshot_cache,
    TracedCoroGuard const & /*unused*/)
{
  if (free_snapshot_caches_.size() < kMaxCachedSnapshotCaches) {
    free_snapshot_caches_.emplace_back(std::move(snapshot_cache));
  }
}

std::unique_ptr<StorageSnapshotCache>
ExecutorStateManager::get_snapshot_cache(
    BlockID block_id, BlockExecutionContext const &block_execution,
    TracedCoroGuard const & /*unused*/)
{
  if (free_snapshot_caches_.empty()) {
    return std::make_unique<StorageSnapshotCache>(block_id, block_execution,
                                                  *db_proxy_);
  }
  auto out = std::move(free_snapshot_caches_.back());
  CHECK(out != nullptr);
  out->set_block_id(block_id);
  // A recycled cache still carries the previous block's context.
  out->set_block_execution_context(block_execution);
  free_snapshot_caches_.pop_back();
  return out;
}

void
ExecutorStateManager::trace_block(BlockID block_id, ExecutionMode mode,
                                  BlockHeight height,
                                  const ExecutorContext *context,
                                  double open_ms)
{
  auto watchdog = std::make_unique<StallWatchdog>(
      std::format("executor block {} ({} at height {})", block_id,
                  block_kind(mode), height),
      [this] { return describe_executor_ ? describe_executor_() : describe(); },
      kBlockStallThreshold);
  std::scoped_lock lock(block_traces_mutex_);
  block_traces_.insert_or_assign(block_id,
                                 BlockTrace{.mode = mode,
                                            .height = height,
                                            .opened = Clock::now(),
                                            .context = context,
                                            .open_ms = open_ms,
                                            .watchdog = std::move(watchdog)});
}

std::optional<ExecutorStateManager::BlockTrace>
ExecutorStateManager::untrace_block(BlockID block_id)
{
  std::scoped_lock lock(block_traces_mutex_);
  auto node = block_traces_.extract(block_id);
  if (node.empty()) {
    return std::nullopt;
  }
  // The caller destroys the watchdog, outside the lock.
  return std::move(node.mapped());
}

std::string
ExecutorStateManager::describe_trace_locked(BlockID block_id,
                                            BlockTrace const &trace)
{
  const double age =
      std::chrono::duration<double>(Clock::now() - trace.opened).count();
  return std::format(
      "{} ({} at height {}) open {:.1f}s, {}, {} event emits pending", block_id,
      block_kind(trace.mode), trace.height, age,
      trace.closing ? std::string("closing")
                    : std::format("{} opens outstanding", trace.open_count),
      trace.context->pending_event_calls());
}

std::string
ExecutorStateManager::describe() const
{
  std::string blocks;
  {
    std::scoped_lock lock(block_traces_mutex_);
    for (auto const &[block_id, trace] : block_traces_) {
      if (!blocks.empty()) {
        blocks += "; ";
      }
      blocks += describe_trace_locked(block_id, trace);
    }
  }
  return std::format("\n  blocks: {}"
                     "\n  active_blocks_lock_: {}"
                     "\n  outgoing calls: {}; {}",
                     blocks.empty() ? "none" : blocks,
                     active_blocks_lock_trace_.describe(),
                     db_proxy_->describe_calls(),
                     event_server_proxy_->describe_calls());
}

std::string
ExecutorStateManager::describe_block(BlockID block_id) const
{
  std::string block;
  {
    std::scoped_lock lock(block_traces_mutex_);
    auto it = block_traces_.find(block_id);
    block = it == block_traces_.end()
                ? std::format("block {} not open", block_id)
                : "block " + describe_trace_locked(block_id, it->second);
  }
  return std::format("{}; active_blocks_lock_ {}", block,
                     active_blocks_lock_trace_.describe());
}

} // namespace hogd
