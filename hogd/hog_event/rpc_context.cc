#include "hogd/hog_event/rpc_context.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception> // NOLINT(misc-include-cleaner)
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "consensus.hh"
#include "db_conflict.hh"
#include "event_outbox_internal.hh"
#include "event_rpc.hh"
#include "hogd/base/coropoll.h"
#include "hogd/base/log.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/time.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_event/event_block_context.h"
#include "hogd/hog_event/indexer_outbox.h"
#include "hogd/hog_event/status.h"
#include "hogd/version.h"
#include "indexer.hh"
#include "indexer_payload_validation.h"
#include "network.hh"
#include "rpc_types.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/corosync.h"
#include "x23/threadpool.h"
#include "x23/vec.h"

namespace hogd {

namespace {

IndexerOutboxStore
open_indexer_outbox_store(std::string_view work_directory)
{
  auto store = IndexerOutboxStore::open_or_create_in(work_directory);
  if (!store) {
    panic("failed to open indexer outbox under '{}': {}", work_directory,
          store.error());
  }
  return std::move(*store);
}

EventIndexerPullResult
pull_failure(EventIndexerPullOutcome outcome, std::string diagnostic)
{
  if (diagnostic.size() > 1024) {
    diagnostic.resize(1024);
  }
  EventIndexerPullResult result(outcome);
  result.diagnostic() =
      IndexerFailureMessage(diagnostic.data(), diagnostic.size());
  return result;
}

EventIndexerPullResult
pull_caught_up(const IndexerOutboxOrigin &origin)
{
  EventIndexerPullResult result(
      EventIndexerPullOutcome::EventIndexerPullCaughtUp);
  result.origin() = origin;
  return result;
}

EventIndexerPullResult
pull_block(IndexerOutboxOrigin origin, IndexerCommittedBlock block)
{
  EventIndexerPullResult result(EventIndexerPullOutcome::EventIndexerPullBlock);
  result.pulled_block() = EventIndexerPulledBlock{
      .origin = std::move(origin),
      .block = std::move(block),
  };
  return result;
}

IndexerOutboxOrigin
pull_origin(const IndexerOutboxEpochOriginInfo &origin)
{
  return {
      .protocol = origin.protocol,
      .epoch_sequence = origin.epoch_sequence,
      .first_height = origin.first_height,
      .first_prev_hash = origin.first_prev_hash,
  };
}

// Initialized and CaughtUp share the cursor arm; CaughtUp is Initialized plus
// a request to wait at the tail.
bool
carries_cursor(const IndexerProgress &progress)
{
  using enum IndexerProgressState;
  return progress.state() == IndexerProgressInitialized ||
         progress.state() == IndexerProgressCaughtUp;
}

} // namespace

EventRPCContext::EventRPCContext(std::string_view work_directory,
                                 EventsFileSweep sweep)
  : work_directory_(work_directory), sweep_(sweep),
    indexer_outbox_store_(open_indexer_outbox_store(work_directory))
{
  tx_failure_mailbox_.reserve(kMaxTxFailureNotices);
}

EventRPCContext::~EventRPCContext()
{
  // Nothing else can be using the object by now, so the unlocked read is
  // safe, and a context that never deferred a sync does not touch the pool.
  if (!pending_outbox_sync_) {
    return;
  }
  // Not a coroutine, so hop onto the pool and block on the result, as
  // release_indexer_pulls() does. The sync holds a pointer to this object and
  // its handle must be awaited before it is destroyed.
  [](EventRPCContext &self) -> x23::Async<void> {
    co_await default_threadpool().bg();
    co_await self.flush_outbox_sync();
  } (*this)();
}

x23::Async<void>
EventRPCContext::flush_outbox_sync()
{
  x23::CoroGuard guard;
  co_await guard(outbox_sync_lock_);
  co_await drain_outbox_sync(guard);
}

x23::Async<void>
EventRPCContext::drain_outbox_sync(const x23::CoroGuard &sync_guard)
{
  CHECK(sync_guard.lkp_ == &outbox_sync_lock_);
  if (pending_outbox_sync_) {
    co_await *pending_outbox_sync_;
    pending_outbox_sync_.reset();
  }
}

x23::Async<void>
EventRPCContext::sync_committed_record(BlockHeight block_height)
{
  // The fsyncs block for as long as the device takes to flush. Pool workers
  // are reserved for work that does not block, so run them on a thread
  // outside the pool; this coroutine resumes in the pool once they are done.
  auto *pool = x23::ThreadPool::get_thread_pool();
  if (pool == nullptr) {
    pool = &default_threadpool();
  }
  auto synced = co_await pool->async([this, block_height] {
    if (outbox_sync_test_hook_) {
      outbox_sync_test_hook_(block_height);
    }
    return indexer_outbox_store_.sync_committed(block_height);
  });
  if (!synced) {
    // The commit was already acknowledged, and after a failed fsync the
    // record's state on disk is unknown. There is nothing to return this to;
    // a restart reconciles against whatever reached the disk.
    panic("failed to sync committed indexer outbox record at height {} "
          "under '{}': {}",
          static_cast<std::int64_t>(block_height), work_directory_,
          synced.error());
  }
  // Only now is the record pullable. commit_block() checked that it extends
  // the tail by exactly one; anything else (a retry of the tail itself, a
  // commit before reconciliation installed a tail) leaves the tail alone.
  x23::CoroGuard guard;
  co_await guard(outbox_commit_lock_);
  if (finalized_indexer_tail_ && *finalized_indexer_tail_ != INT64_MAX &&
      *finalized_indexer_tail_ + 1 == block_height) {
    finalized_indexer_tail_ = block_height;
    // Bumped under the publication lock: a pull that sampled the counter under
    // this same lock either already saw the new tail or wakes on this bump.
    publish_indexer_wake();
  }
}

void
EventRPCContext::release_indexer_pulls()
{
  // Not a coroutine -- the caller is a destructor -- so hop onto the pool and
  // block on the result. The tail does not move, so woken handlers answer
  // rather than re-park.
  [](EventRPCContext &self) -> x23::Async<void> {
    co_await default_threadpool().bg();
    x23::CoroGuard guard;
    co_await guard(self.outbox_commit_lock_);
    self.publish_indexer_wake();
  } (*this)();
}

void
EventRPCContext::publish_indexer_wake()
{
  indexer_publications_.rmw([](std::uint64_t &count) { ++count; });
  // broadcast() only schedules the waiters, so it is safe under the lock. It
  // defaults to the calling thread's pool, which is null when a caller such
  // as reconcile_outbox_tip runs inline on a non-pool thread.
  auto *pool = x23::ThreadPool::get_thread_pool();
  if (pool == nullptr) {
    pool = &default_threadpool();
  }
  indexer_publications_.broadcast(pool);
}

x23::Async<EventStatus<void>>
EventRPCContext::open_block(BlockID block_id)
{
  ElapsedTimer open_timer;
  const auto lock_start = std::chrono::steady_clock::now();
  std::int64_t lock_wait_ns;
  debug("EventRPCContext::open_block: block_id={} acquiring lock", block_id);
  {
    std::scoped_lock g(lock_);
    lock_wait_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now() - lock_start)
                       .count();
    EventBlockContext::warn_slow_phase("open_lock_wait", block_id,
                                       lock_wait_ns);
    debug("EventRPCContext::open_block: block_id={} lock acquired", block_id);
    // Reserve the id before creating its file.  A duplicate open must not
    // reach create_events_file(): that unlinks and recreates the temp name,
    // which would pull the live block's file out from under it and fail its
    // publish.  While reserved as kOpening, a close/commit/abandon of this id
    // fails its own reservation, as it should for a block that is not open.
    if (block_operations_.contains(block_id) ||
        event_block_contexts_.contains(block_id)) {
      co_return EventError{EventErrorCode::kExists};
    }
    block_operations_.emplace(block_id, BlockOperation::kOpening);
  }
  if (open_reserved_test_hook_) {
    open_reserved_test_hook_(block_id);
  }

  // The only disk I/O on the open path.  Done outside lock_ so a slow
  // filesystem delays this open alone, not every operation on the context.
  x23::UniqueFd events_file =
      EventBlockContext::create_events_file(work_directory_, block_id);

  std::scoped_lock g(lock_);
  // try_emplace, not emplace: emplace may construct the context node before
  // discovering the key exists (libstdc++ does), and destroying that
  // still-kActive context trips the assert in ~EventBlockContext. try_emplace
  // guarantees no construction -- and no move from cached_blocks_.back() --
  // unless the insertion happens.  The id is reserved, so it does.
  bool inserted = false;
  if (!cached_blocks_.empty()) {
    std::tie(std::ignore, inserted) =
        event_block_contexts_.try_emplace(block_id, work_directory_, block_id,
                                          std::move(cached_blocks_.back()),
                                          std::move(events_file));
    if (inserted) {
      cached_blocks_.pop_back();
    }
  }
  else {
    std::tie(std::ignore, inserted) =
        event_block_contexts_.try_emplace(block_id, work_directory_, block_id,
                                          std::move(events_file));
  }
  CHECK(inserted);
  event_block_contexts_.at(block_id).get().log_stats.open_lock_wait_ns =
      lock_wait_ns;
  EventBlockContext::warn_slow_phase("open", block_id,
                                     static_cast<std::int64_t>(
                                         open_timer.elapsed() * 1e9));
  block_operations_.erase(block_id);
  co_return EventStatus<void>();
}

x23::Async<EventStatus<EventBlockRoots>>
EventRPCContext::close_block(BlockID block_id, BlockHeight block_height)
{
  if (!reserve_block_operation(block_id, BlockOperation::kClosing)) {
    co_return EventError{EventErrorCode::kBadBlockID};
  }
  if (close_reserved_test_hook_) {
    close_reserved_test_hook_(block_id);
  }

  // The scheduler closes a block exactly once. A second close is a scheduler
  // bug, not a retry to absorb: set_block_height() below fail-stops on it.

  ElapsedTimer timer;
  double last_stage_ts = 0.0;
  auto record_stage = [&](double &stage_out) {
    const double now = timer.elapsed();
    stage_out = now - last_stage_ts;
    last_stage_ts = now;
  };
  double stage_wait_executors_closed = 0.0;
  double stage_wait_lock = 0.0;
  double stage_prepare_context_and_async = 0.0;

  PerThreadARC<EventBlockContext> *context = nullptr;
  {
    std::scoped_lock g(lock_);
    auto it = event_block_contexts_.find(block_id);
    if (it == event_block_contexts_.end() ||
        !it->second.try_acquire_reference()) {
      block_operations_.erase(block_id);
      co_return EventError{EventErrorCode::kBadBlockID};
    }
    context = &it->second;
  }

  bool executors_closed = co_await context->get().await_all_executors_closed();
  record_stage(stage_wait_executors_closed);
  EventBlockContext::warn_slow_phase("wait_executors_closed", block_id,
                                     static_cast<std::int64_t>(
                                         stage_wait_executors_closed * 1e9));
  if (!executors_closed) {
    finish_block_operation(block_id, context, false);
    co_return EventError{EventErrorCode::kBadBlockID};
  }

  std::int64_t close_lock_wait_ns;
  {
    const auto lock_start = std::chrono::steady_clock::now();
    std::scoped_lock g(lock_);
    close_lock_wait_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now() - lock_start)
                             .count();
    EventBlockContext::warn_slow_phase("close_lock_wait", block_id,
                                       close_lock_wait_ns);
    record_stage(stage_wait_lock);

    context->get().set_block_height(block_height);
    context->get().set_closing();
  }

  EventBlockRoots roots;
#ifdef __cpp_exceptions
  try
#endif
  {
    // Overlap the events-file drain with root-hash computation. Neither
    // depends on the other: await_all_executors_closed() has already returned
    // and add_event() refuses once the last executor handle is gone, so no
    // further events can arrive and the events hash and outbound tree are
    // final. finish_file_write() is I/O bound (it flushes the residual
    // per-thread buffers and fsyncs the events file) while the hashes are CPU
    // bound.
    //
    // The bg() hop is what makes the overlap real. x23::Async is eager, so
    // without it finish_file_write() would run inline on this thread through
    // its fsync before get_events_hash() ever started.
    auto file_write = [](EventBlockContext &ctx) -> x23::Async<void> {
      auto *pool = x23::ThreadPool::get_thread_pool();
      if (pool == nullptr) {
        pool = &default_threadpool();
      }
      co_await pool->bg();
      co_await ctx.finish_file_write();
    }(context->get());

    // Always drain file_write before leaving this scope: an in-flight
    // x23::Async must not be destroyed un-awaited, and letting that assert
    // fire during unwinding would mask the real hashing failure.
#ifdef __cpp_exceptions
    std::exception_ptr hash_ex;
    try {
#endif
      roots.events_hash = context->get().get_events_hash();
      roots.outbound_hash = context->get().get_outbound_hash();
#ifdef __cpp_exceptions
    } catch (...) {
      hash_ex = std::current_exception();
    }
#endif
    co_await file_write;
#ifdef __cpp_exceptions
    if (hash_ex) {
      std::rethrow_exception(hash_ex);
    }
#endif

    // add_event() streamed every event/body pair as it ingested them, so by now
    // the block's payload is already on disk. All that is left is to make it
    // durable and give it its content-addressed name: finish_file_write() above
    // fsynced the bytes, and finish_file() renames to <event root>.events and
    // fsyncs the directory.
    //
    // That file is the block's durable record. Promotion at commit opens it by
    // the finalized ProposalHeader.events_hash, which is exactly this name, so
    // a crash between close and commit loses nothing.
    // Claim the name before publishing under it, not after.  Another block
    // with the same event root may already have published this file and be
    // tearing down; if it dropped the last claim in the window between our
    // link() and our claim, it would unlink the file we are about to depend
    // on at commit.  Claiming first means the count never reaches zero while
    // this block still needs the name.
    {
      std::scoped_lock g(lock_);
      retain_events_file(g, roots.events_hash);
    }
    co_await context->get().finish_file(roots.events_hash);
  }
#ifdef __cpp_exceptions
  catch (const std::exception &e) {
    panic("failed to durably close event block {}: {}", block_id, e.what());
  } catch (...) {
    panic("failed to durably close event block {} with unknown exception",
          block_id);
  }
#endif
  record_stage(stage_prepare_context_and_async);
  // Complete diagnostics before releasing the reservation/reference: commit
  // may start and destroy the context as soon as it is released.
  auto &stats = context->get().log_stats;
  stats.wait_executors_closed_s = stage_wait_executors_closed;
  stats.wait_lock_s = stage_wait_lock;
  stats.close_lock_wait_ns = close_lock_wait_ns;
  stats.prepare_context_and_async_s = stage_prepare_context_and_async;
  stats.close_total_s = timer.elapsed();
  stats.close_total_ns = static_cast<std::int64_t>(*stats.close_total_s * 1e9);
  EventBlockContext::warn_slow_phase(
      "prepare_context_and_async", block_id,
      static_cast<std::int64_t>(stage_prepare_context_and_async * 1e9));
  EventBlockContext::warn_slow_phase("close_total", block_id,
                                     *stats.close_total_ns);

  debug("close_block() stages: wait_executors_closed={:.6f}, "
        "wait_lock={:.6f}, prepare_context_and_async={:.6f}, total={:.6f}, "
        "outcome={}, block_id={}",
        stage_wait_executors_closed, stage_wait_lock,
        stage_prepare_context_and_async, timer.elapsed(), "ok", block_id);
  finish_block_operation(block_id, context, false);
  co_return roots;
}

x23::Async<EventStatus<BlockHeight>>
EventRPCContext::commit_block(BlockID block_id, ConsensusValue consensus_value)
{
  ElapsedTimer commit_timer;
  if (!reserve_block_operation(block_id, BlockOperation::kCommitting)) {
    co_return EventError{EventErrorCode::kBadBlockID};
  }

  const auto lock_start = std::chrono::steady_clock::now();
  std::int64_t lock_wait_ns;
  debug("EventRPCContext::commit_block: block_id={} acquiring lock", block_id);
  PerThreadARC<EventBlockContext> *context_ptr = nullptr;
  {
    std::scoped_lock g(lock_);
    lock_wait_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now() - lock_start)
                       .count();
    EventBlockContext::warn_slow_phase("commit_lock_wait", block_id,
                                       lock_wait_ns);
    debug("EventRPCContext::commit_block: block_id={} lock acquired", block_id);
    auto it = event_block_contexts_.find(block_id);
    if (it != event_block_contexts_.end()) {
      context_ptr = &it->second;
      if (!context_ptr->get().closing() ||
          !context_ptr->try_acquire_reference()) {
        block_operations_.erase(block_id);
        co_return EventError{EventErrorCode::kBadBlockID};
      }
    }
  }

  const BlockHeight block_height = consensus_value.proposal_header.block_height;
  // The previous commit's record must be durable before this one is written.
  // Not flush_outbox_sync(): the lock must stay held until this commit's own
  // sync is registered below.
  x23::CoroGuard sync_guard;
  co_await sync_guard(outbox_sync_lock_);
  co_await drain_outbox_sync(sync_guard);
  bool sync_deferred = false;
  x23::CoroGuard outbox_guard;
  co_await outbox_guard(outbox_commit_lock_);
  auto committed_exists = indexer_outbox_store_.has_committed(block_height);
  if (!committed_exists) {
    error("failed to inspect committed indexer outbox record at height {}: {}",
          block_height, committed_exists.error());
    finish_block_operation(block_id, context_ptr, false);
    co_return EventError{EventErrorCode::kInternal};
  }
  if (*committed_exists) {
    // An idempotent retry: the record's header carries the consensus hash, so
    // the retry is matched without reading the payload back.
    auto info =
        indexer_outbox_store_.load_committed_record_info_raw(block_height);
    if (!info) {
      error("failed to load committed indexer outbox record at height {}: {}",
            block_height, info.error());
      finish_block_operation(block_id, context_ptr, false);
      co_return EventError{EventErrorCode::kInternal};
    }
    if (info->consensus_hash != sha256(consensus_value)) {
      finish_block_operation(block_id, context_ptr, false);
      co_return EventError{EventErrorCode::kBadBlockID};
    }
  }
  else if (context_ptr != nullptr) {
    // The live commit path publishes the record by reference. This block
    // computed the event root itself over the exact pairs it streamed, and
    // close made the file durable before returning, so there is nothing to
    // read back or recompute -- the root only has to match the finalized
    // header, and the store still probes that the referenced file exists and
    // fits the pull RPC's replay record.
    if (!context_ptr->get().has_root_hash() ||
        context_ptr->get().root_hash() !=
            consensus_value.proposal_header.events_hash) {
      error("commit_block: block {} root does not match finalized events_hash",
            block_id);
      finish_block_operation(block_id, context_ptr, false);
      co_return EventError{EventErrorCode::kBadBlockID};
    }
    const IndexerOutboxCommittedStoredPayload stored{
        .format_version = kIndexerOutboxFormatVersion,
        .consensus_value = consensus_value,
    };
    if (auto published =
            co_await indexer_outbox_store_.publish_committed_reference(stored);
        !published) {
      error("failed to publish committed indexer outbox record for block {} "
            "under '{}': {}",
            block_id, work_directory_, published.error());
      // A failed publication may have linked the record; sync what it left.
      if (indexer_outbox_store_.has_committed(block_height).value_or(true)) {
        if (auto synced = indexer_outbox_store_.sync_committed(block_height);
            !synced) {
          panic("failed to sync committed indexer outbox record left at "
                "height {} under '{}' by a failed publication: {}",
                static_cast<std::int64_t>(block_height), work_directory_,
                synced.error());
        }
      }
      finish_block_operation(block_id, context_ptr, false);
      co_return EventError{EventErrorCode::kInternal};
    }
    // The record is linked but not durable, so its sync is owed from here on
    // whatever the checks below decide. It cannot move the tail before they
    // run: it needs outbox_commit_lock_, which this coroutine still holds.
    sync_deferred = true;
    pending_outbox_sync_.emplace(sync_committed_record(block_height));
  }
  else {
    // Restart promotion: no live context vouches for the file, so read it
    // back and validate the full payload. The file is content-addressed by
    // the event root and the finalized ConsensusValue carries exactly that
    // root, so there is nothing to search for.
    auto pairs =
        read_final_events_file(work_directory_,
                               consensus_value.proposal_header.events_hash);
    if (!pairs) {
      error("failed to read events file for committed height {}: {}",
            block_height, pairs.error());
      finish_block_operation(block_id, context_ptr, false);
      co_return EventError{EventErrorCode::kInternal};
    }
    auto outbound_messages = indexer_outbox_store_.load_outbound_file(
        consensus_value.proposal_header.events_hash);
    if (!outbound_messages) {
      error("failed to read outbound file for committed height {}: {}",
            block_height, outbound_messages.error());
      finish_block_operation(block_id, context_ptr, false);
      co_return EventError{EventErrorCode::kInternal};
    }
    IndexerOutboxCommittedPayload committed{
        .format_version = kIndexerOutboxFormatVersion,
        .consensus_value = consensus_value,
        .event_logs = std::move(pairs->event_logs),
        .tx_bodies = std::move(pairs->tx_bodies),
        .outbound_messages = std::move(*outbound_messages),
    };
    if (auto published =
            co_await indexer_outbox_store_.publish_committed(committed);
        !published) {
      error("failed to publish committed indexer outbox record for block {} "
            "under '{}': {}",
            block_id, work_directory_, published.error());
      finish_block_operation(block_id, context_ptr, false);
      co_return EventError{EventErrorCode::kInternal};
    }
  }
  // Startup recovery can durably receive a finalized commit before HogDB's
  // tip has been reconciled. Keep it invisible until reconciliation installs
  // a tail; once reconciled, commit itself is the publication barrier.
  if (finalized_indexer_tail_ && block_height < *finalized_indexer_tail_) {
    error("stale indexer publication at height {} below tail {}", block_height,
          *finalized_indexer_tail_);
    finish_block_operation(block_id, context_ptr, false);
    co_return EventError{EventErrorCode::kInternal};
  }
  if (finalized_indexer_tail_ && block_height != *finalized_indexer_tail_ &&
      (*finalized_indexer_tail_ == INT64_MAX ||
       block_height != *finalized_indexer_tail_ + 1)) {
    error("indexer publication skipped from height {} to {}",
          *finalized_indexer_tail_, block_height);
    finish_block_operation(block_id, context_ptr, false);
    co_return EventError{EventErrorCode::kInternal};
  }
  // A record may have been durably written by an earlier attempt that failed
  // the tail checks above. Its first successful publication still needs a
  // summary; a retry of an already visible height does not. A live context
  // always means this process opened and closed the block (commit GCs it),
  // including a re-execution after a crash between outbox and HogDB commit.
  const bool log_commit =
      !*committed_exists || context_ptr != nullptr ||
      (finalized_indexer_tail_ && block_height > *finalized_indexer_tail_);
  // A deferred record becomes pullable when its sync completes; see
  // sync_committed_record(). Every other path published durably above.
  if (finalized_indexer_tail_ && !sync_deferred) {
    finalized_indexer_tail_ = block_height;
    // Bumped under the publication lock: a pull that sampled the counter under
    // this same lock either already saw the new tail or wakes on this bump.
    publish_indexer_wake();
  }

  outbox_guard.reset();
  sync_guard.reset();

  // The committed record references the events file rather than embedding the
  // pairs, so the file must outlive every block context that shares its root.
  // Take a claim on the record's behalf; it is never released, matching the
  // record's own retention. finish_block_operation below then releases the
  // block's claim without the count reaching zero.
  {
    std::scoped_lock g(lock_);
    retain_events_file(g, consensus_value.proposal_header.events_hash);
  }

  EventBlockContext::warn_slow_phase("commit", block_id,
                                     static_cast<std::int64_t>(
                                         commit_timer.elapsed() * 1e9));
  // Recovery without a context omits timings this process did not collect.
  if (log_commit) {
    std::string fields;
    auto append = [&fields](std::string_view key, const auto &value) {
      if (!value) {
        return;
      }
      if constexpr (std::is_floating_point_v<
                        std::remove_cvref_t<decltype(*value)>>) {
        fields += std::format(" {}={:.6f}", key, *value);
      }
      else {
        fields += std::format(" {}={}", key, *value);
      }
    };
    if (context_ptr != nullptr) {
      auto &s = context_ptr->get().log_stats;
      s.commit_lock_wait_ns = lock_wait_ns;
      append("open_lock_wait_ns", s.open_lock_wait_ns);
      append("close_lock_wait_ns", s.close_lock_wait_ns);
      append("commit_lock_wait_ns", s.commit_lock_wait_ns);
      append("write_events_ns", s.write_events_ns);
      append("pending_writes_ns", s.pending_writes_ns);
      append("residual_write_ns", s.residual_write_ns);
      append("residual_buffers", s.residual_buffers);
      append("sync_ns", s.sync_ns);
      append("publish_ns", s.publish_ns);
      append("wait_executors_closed_s", s.wait_executors_closed_s);
      append("wait_lock_s", s.wait_lock_s);
      append("prepare_context_and_async_s", s.prepare_context_and_async_s);
      append("close_total_s", s.close_total_s);
      append("close_total_ns", s.close_total_ns);
      append("residual_bytes", s.residual_bytes);
    }
    else {
      fields += std::format(" commit_lock_wait_ns={}", lock_wait_ns);
    }
    info("block committed height={} block_id={}{} outcome=ok",
         static_cast<std::int64_t>(block_height), block_id, fields);
  }
  debug("EventRPCContext::commit_block: block_id={} height={} done, gc",
        block_id, static_cast<std::int64_t>(block_height));
  finish_block_operation(block_id, context_ptr, context_ptr != nullptr);
  co_return block_height;
}

x23::Async<EventStatus<void>>
EventRPCContext::reconcile_outbox_tip(BlockID block_id,
                                      ConsensusValue consensus_value)
{
  outbox_reconciled_.store(false, std::memory_order_release);
  // Reconciliation reads the durable outbox, so a sync still running from a
  // commit before a re-reconcile has to land first.
  co_await flush_outbox_sync();
  const BlockHeight tip_height = consensus_value.proposal_header.block_height;
  const ConsensusValueHash tip_hash =
      tip_height == -1 ? ConsensusValueHash{} : sha256(consensus_value);
  const ProtocolCommit current_protocol = version::kHogdProtocol();
  const BlockHeight max_allowed_height =
      tip_height == INT64_MAX ? INT64_MAX : tip_height + 1;

  // Validation phase. No durable state is changed until every retained origin
  // and committed record, the protocol sequence, the promotion boundary,
  // and scheduler-tip relationship have passed.
  auto history =
      co_await indexer_outbox_store_
          .validate_and_cache_committed_history_snapshot(max_allowed_height);
  if (!history) {
    error("failed to validate committed indexer outbox history: {}",
          history.error());
    co_return EventError{EventErrorCode::kInternal};
  }
  auto *records = &history->records;
  auto *origins = &history->origins;
  auto *current_origin = &history->current_origin;
  // Whether this consensus value has been committed at all, under any protocol.
  //
  // Protocol is deliberately not part of this test. Promotion has to key off
  // "has this been committed", because the events file cannot answer it: unlike
  // the candidate record it replaces, the events file is retained after commit
  // rather than removed, so its presence says nothing about commit state.
  // Matching on the current protocol as well would re-promote every
  // already-committed height whose record is tagged with an archival protocol.
  const bool committed_under_any_protocol =
      std::ranges::any_of(*records, [&](const auto &record) {
        return record.block_height == tip_height &&
               record.consensus_hash == tip_hash;
      });

  // When the scheduler's tip is not in the committed outbox at all, the block's
  // events file is what recovers it: the file is content-addressed by the event
  // root, and the finalized ConsensusValue carries exactly that root. A missing
  // file simply means there is nothing to promote. A file that exists but does
  // not parse is fatal, and is rejected here in the validation phase so that no
  // durable state changes first; commit_block() re-reads it to promote.
  bool promotion_needed = false;
  if (!committed_under_any_protocol && tip_height >= 0) {
    const std::string events_file = EventBlockContext::final_events_filename(
        work_directory_, consensus_value.proposal_header.events_hash);
    std::error_code ec;
    const bool exists = std::filesystem::exists(events_file, ec);
    if (ec) {
      error("failed to inspect canonical events file {}: {}", events_file,
            ec.message());
      co_return EventError{EventErrorCode::kInternal};
    }
    if (exists) {
      if (auto pairs = read_final_events_file(
              work_directory_, consensus_value.proposal_header.events_hash);
          !pairs) {
        error("canonical events file for tip height {} is unreadable: {}",
              tip_height, pairs.error());
        co_return EventError{EventErrorCode::kInternal};
      }
      if (auto outbound = indexer_outbox_store_.load_outbound_file(
              consensus_value.proposal_header.events_hash);
          !outbound) {
        error("canonical outbound file for tip height {} is unreadable: {}",
              tip_height, outbound.error());
        co_return EventError{EventErrorCode::kInternal};
      }
      promotion_needed = true;
    }
  }

  std::optional<IndexerOutboxCommittedRecordInfo> previous_current;
  if (history->latest && history->latest->protocol == current_protocol) {
    previous_current = history->latest;
  }
  const bool saw_current_epoch = previous_current.has_value();
  const BlockHeight last_current_height =
      previous_current ? previous_current->block_height : -1;
  std::optional<IndexerOutboxCommittedRecordInfo> previous_record =
      history->latest;
  std::optional<IndexerOutboxCanonicalBoundary> canonical_boundary =
      history->canonical_boundary;

  std::optional<std::pair<BlockHeight, ConsensusValueHash>> planned_origin;
  if (promotion_needed) {
    if (tip_height < 0 ||
        (canonical_boundary &&
         (tip_height != canonical_boundary->height ||
          consensus_value.prev_hash != canonical_boundary->consensus_hash)) ||
        (previous_record &&
         (previous_record->block_height == INT64_MAX ||
          tip_height != previous_record->block_height + 1 ||
          consensus_value.prev_hash != previous_record->consensus_hash))) {
      error("recovered events file does not append to validated outbox "
            "history");
      co_return EventError{EventErrorCode::kInternal};
    }
    if (!previous_record && saw_current_epoch) {
      error("current outbox epoch state is internally inconsistent");
      co_return EventError{EventErrorCode::kInternal};
    }
    if (!saw_current_epoch) {
      if (*current_origin) {
        if ((*current_origin)->origin.first_height != tip_height ||
            (*current_origin)->origin.first_prev_hash !=
                consensus_value.prev_hash) {
          error("current outbox origin does not match recovered block");
          co_return EventError{EventErrorCode::kInternal};
        }
      }
      else {
        error("recovered block promotion requires an established current "
              "outbox origin");
        co_return EventError{EventErrorCode::kInternal};
      }
    }
  }
  else if (previous_current) {
    if (last_current_height < tip_height) {
      error("current outbox epoch ends at {}, behind canonical tip {}",
            last_current_height, tip_height);
      co_return EventError{EventErrorCode::kInternal};
    }
    if (last_current_height == tip_height) {
      if (previous_current->consensus_hash != tip_hash) {
        error(
            "committed outbox tip does not match the canonical scheduler tip");
        co_return EventError{EventErrorCode::kInternal};
      }
    }
    else if (tip_height != INT64_MAX && last_current_height == tip_height + 1) {
      if (previous_current->prev_hash != tip_hash) {
        error("single outbox-ahead record does not link to scheduler tip");
        co_return EventError{EventErrorCode::kInternal};
      }
      info("finalized event outbox is one block ahead of HogDB at height {}",
           last_current_height);
    }
    else {
      error("invalid committed outbox-ahead state");
      co_return EventError{EventErrorCode::kInternal};
    }
  }
  else if (*current_origin) {
    if (tip_height == INT64_MAX ||
        (*current_origin)->origin.first_height != tip_height + 1 ||
        (*current_origin)->origin.first_prev_hash != tip_hash ||
        (canonical_boundary && ((*current_origin)->origin.first_height !=
                                    canonical_boundary->height ||
                                (*current_origin)->origin.first_prev_hash !=
                                    canonical_boundary->consensus_hash)) ||
        (previous_record && (previous_record->block_height == INT64_MAX ||
                             (*current_origin)->origin.first_height !=
                                 previous_record->block_height + 1 ||
                             (*current_origin)->origin.first_prev_hash !=
                                 previous_record->consensus_hash))) {
      error("current outbox epoch origin without records is not the canonical "
            "next publication");
      co_return EventError{EventErrorCode::kInternal};
    }
  }
  else if (previous_record) {
    if (previous_record->block_height != tip_height ||
        previous_record->consensus_hash != tip_hash ||
        tip_height == INT64_MAX) {
      error("validated archival outbox does not end at the canonical scheduler "
            "tip");
      co_return EventError{EventErrorCode::kInternal};
    }
    planned_origin = {tip_height + 1, tip_hash};
  }
  else if (canonical_boundary) {
    if (tip_height == INT64_MAX ||
        canonical_boundary->height != tip_height + 1 ||
        canonical_boundary->consensus_hash != tip_hash) {
      error("all-empty archival outbox boundary does not match the canonical "
            "scheduler tip");
      co_return EventError{EventErrorCode::kInternal};
    }
    planned_origin = {canonical_boundary->height,
                      canonical_boundary->consensus_hash};
  }
  else if (tip_height == 0) {
    if (indexer_outbox_store_.recognized_temporary_residue_on_open()) {
      error("refusing to initialize genesis outbox origin after cleaning "
            "recognized temporary residue");
      co_return EventError{EventErrorCode::kInternal};
    }
    planned_origin = {1, tip_hash};
  }
  else if (tip_height != -1) {
    error("new outbox epoch without history is not linked to the canonical "
          "scheduler tip");
    co_return EventError{EventErrorCode::kInternal};
  }

  // Committed records reference their <event_root>.events files, so every
  // validated record takes a permanent claim on its file's name. This is what
  // stops a later live block that happens to share a root (every empty block
  // does) from unlinking a record's payload when it is abandoned. Records
  // committed after this point take their claim in commit_block.
  {
    std::scoped_lock g(lock_);
    for (const auto &record : *records) {
      retain_events_file(g, record.event_root);
    }
  }

  // Mutation phase. Every rejection above preserves events files and committed
  // records byte-for-byte.
  if (planned_origin) {
    auto initialized =
        co_await indexer_outbox_store_.initialize_current_epoch_origin(
            planned_origin->first, planned_origin->second);
    if (!initialized) {
      error("failed to initialize current indexer outbox epoch origin "
            "under '{}': {}",
            work_directory_, initialized.error());
      co_return EventError{EventErrorCode::kInternal};
    }
    auto loaded_current_origin =
        indexer_outbox_store_.load_current_epoch_origin();
    if (!loaded_current_origin || !*loaded_current_origin) {
      error("current indexer outbox epoch origin was not durably initialized");
      co_return EventError{EventErrorCode::kInternal};
    }
    *current_origin = std::move(**loaded_current_origin);
    const IndexerOutboxEpochOriginInfo initialized_origin{
        .protocol = current_protocol,
        .epoch_sequence = (**current_origin).origin.epoch_sequence,
        .first_height = (**current_origin).origin.first_height,
        .first_prev_hash = (**current_origin).origin.first_prev_hash,
    };
    origins->push_back(initialized_origin);
  }

  if (promotion_needed) {
    auto promoted = co_await commit_block(block_id, consensus_value);
    if (!promoted) {
      co_return promoted.error();
    }
    auto promoted_record =
        co_await indexer_outbox_store_.lookup_validated_committed_record(
            tip_height);
    if (!promoted_record || !*promoted_record ||
        (**promoted_record).protocol != current_protocol ||
        (**promoted_record).consensus_hash != tip_hash ||
        (**promoted_record).prev_hash != consensus_value.prev_hash) {
      error("promoted recovered block is not the committed outbox tip");
      co_return EventError{EventErrorCode::kInternal};
    }
    previous_record = std::move(**promoted_record);
    if (previous_record->block_height == INT64_MAX) {
      canonical_boundary.reset();
    }
    else {
      canonical_boundary = IndexerOutboxCanonicalBoundary{
          .height = previous_record->block_height + 1,
          .consensus_hash = previous_record->consensus_hash,
      };
    }
  }

  x23::CoroGuard outbox_guard;
  co_await outbox_guard(outbox_commit_lock_);
  auto stable =
      co_await indexer_outbox_store_.cache_validated_committed_append_tip(
          previous_record, *current_origin, canonical_boundary);
  if (!stable) {
    error("committed indexer outbox advanced during reconciliation: {}",
          stable.error());
    co_return EventError{EventErrorCode::kInternal};
  }

  // Every file still needed has a claim: retained records', the promoted tip's
  // and in-flight blocks', which claim before publishing. outbox_commit_lock_
  // holds off new records, and lock_ holds blocks still, while this sweeps.
  IndexerOutboxStatus<void> swept;
  if (sweep_ == EventsFileSweep::kOn) {
    std::scoped_lock g(lock_);
    std::unordered_set<BlockID> live_blocks;
    for (const auto &entry : event_block_contexts_) {
      live_blocks.insert(entry.first);
    }
    for (const auto &entry : block_operations_) {
      live_blocks.insert(entry.first);
    }
    swept =
        indexer_outbox_store_.remove_unclaimed_events_files(events_file_refs_,
                                                            live_blocks);
  }
  if (!swept) {
    error("failed to remove unclaimed events files: {}", swept.error());
    co_return EventError{EventErrorCode::kInternal};
  }

  // eventsched_commit_block is called only after finalization, so a retained
  // record from the event/HogDB parallel-commit crash window remains safe to
  // publish even when it is one block ahead of the recovered HogDB tip.
  finalized_indexer_tail_ =
      previous_record ? previous_record->block_height : tip_height;
  current_indexer_origin_.reset();
  if (*current_origin) {
    current_indexer_origin_ = (**current_origin).origin;
  }
  indexer_origins_ = std::move(*origins);
  outbox_reconciled_.store(true, std::memory_order_release);
  // A pull parked across a re-reconcile must re-read the tail it installed.
  publish_indexer_wake();
  co_return EventStatus<void>();
}

x23::Async<EventIndexerPullResult>
EventRPCContext::pull_indexer_next(const EventIndexerPullRequest &request)
{
  static const std::atomic<bool> never_draining{false};
  co_return co_await pull_indexer_next(request, never_draining);
}

x23::Async<EventIndexerPullResult>
EventRPCContext::pull_indexer_next(const EventIndexerPullRequest &request,
                                   const std::atomic<bool> &draining)
{
  using enum EventIndexerPullOutcome;
  if (request.protocol != version::kHogdProtocol()) {
    co_return pull_failure(EventIndexerPullMismatchedProtocol,
                           "event/indexer protocol mismatch");
  }
  if (!outbox_reconciled_.load(std::memory_order_acquire)) {
    co_return pull_failure(EventIndexerPullNotReady,
                           "event outbox is not reconciled");
  }

  IndexerOutboxOrigin current_origin;
  IndexerOutboxOrigin response_origin;
  std::optional<IndexerOutboxEpochOriginInfo> retained_origin;
  std::optional<IndexerOutboxEpochOriginInfo> next_retained_origin;
  BlockHeight finalized_tail = -1;
  {
    x23::CoroGuard guard;
    co_await guard(outbox_commit_lock_);
    if (!outbox_reconciled_.load(std::memory_order_acquire) ||
        !current_indexer_origin_ || !finalized_indexer_tail_) {
      co_return pull_failure(EventIndexerPullNotReady,
                             "event outbox origin is unavailable");
    }
    current_origin = *current_indexer_origin_;
    finalized_tail = *finalized_indexer_tail_;
    if (carries_cursor(request.progress)) {
      const auto it =
          std::ranges::find_if(indexer_origins_, [&](const auto &o) {
            return o.protocol == request.progress.initialized().origin.protocol;
          });
      if (it != indexer_origins_.end()) {
        retained_origin = *it;
        if (std::next(it) != indexer_origins_.end()) {
          next_retained_origin = *std::next(it);
        }
      }
    }
    else {
      CHECK(!indexer_origins_.empty());
      response_origin = pull_origin(indexer_origins_.front());
    }
  }

  BlockHeight next_height = response_origin.first_height;
  if (carries_cursor(request.progress)) {
    const IndexerInitializedProgress &progress = request.progress.initialized();
    if (!retained_origin) {
      co_return pull_failure(EventIndexerPullProgressConflict,
                             "indexer progress uses an unknown outbox origin");
    }
    if (retained_origin->protocol != progress.origin.protocol) {
      co_return pull_failure(EventIndexerPullProgressConflict,
                             "indexer progress protocol conflicts with origin");
    }
    if (retained_origin->epoch_sequence != progress.origin.epoch_sequence) {
      co_return pull_failure(
          EventIndexerPullProgressConflict,
          "indexer progress epoch sequence conflicts with origin");
    }
    if (retained_origin->first_height != progress.origin.first_height) {
      co_return pull_failure(EventIndexerPullProgressConflict,
                             "indexer progress height conflicts with origin");
    }
    if (retained_origin->first_prev_hash != progress.origin.first_prev_hash) {
      co_return pull_failure(
          EventIndexerPullProgressConflict,
          "indexer progress parent hash conflicts with origin");
    }
    if (progress.contiguous_height < progress.origin.first_height - 1 ||
        progress.contiguous_height > finalized_tail) {
      co_return pull_failure(EventIndexerPullProgressConflict,
                             "indexer progress height is outside the outbox");
    }

    const BlockHeight origin_boundary = progress.origin.first_height - 1;
    if (progress.contiguous_height < 0) {
      if (progress.contiguous_height != origin_boundary ||
          progress.last_consensus_hash != progress.origin.first_prev_hash) {
        co_return pull_failure(
            EventIndexerPullProgressConflict,
            "indexer progress conflicts with epoch boundary");
      }
    }
    else {
      auto progress_record =
          co_await indexer_outbox_store_.lookup_validated_committed_record(
              progress.contiguous_height);
      if (!progress_record) {
        error("failed to inspect pulled indexer progress at height {}: {}",
              progress.contiguous_height, progress_record.error());
        co_return pull_failure(EventIndexerPullInternalFailure,
                               "durable outbox progress record is unavailable");
      }
      const bool empty_epoch_boundary =
          progress.contiguous_height == origin_boundary &&
          progress.last_consensus_hash == progress.origin.first_prev_hash;
      bool validate_retained_record = true;
      if (empty_epoch_boundary && !*progress_record) {
        validate_retained_record = false;
      }
      if (validate_retained_record) {
        if (!*progress_record) {
          error("validated indexer progress record is unavailable at height {}",
                progress.contiguous_height);
          co_return pull_failure(
              EventIndexerPullInternalFailure,
              "durable outbox progress record is unavailable");
        }
        if ((**progress_record).block_height != progress.contiguous_height ||
            (**progress_record).consensus_hash !=
                progress.last_consensus_hash ||
            (progress.contiguous_height == origin_boundary &&
             progress.last_consensus_hash != progress.origin.first_prev_hash) ||
            (progress.contiguous_height > origin_boundary &&
             (**progress_record).protocol != progress.origin.protocol)) {
          co_return pull_failure(
              EventIndexerPullProgressConflict,
              "indexer progress identity conflicts with retained outbox");
        }
      }
    }

    response_origin = progress.origin;
    if (progress.origin == current_origin) {
      if (progress.contiguous_height == INT64_MAX) {
        next_height = INT64_MAX;
      }
      else {
        next_height = progress.contiguous_height + 1;
      }
    }
    else {
      if (!next_retained_origin || progress.contiguous_height == INT64_MAX) {
        co_return pull_failure(EventIndexerPullProgressConflict,
                               "indexer progress has no valid successor epoch");
      }
      const IndexerOutboxOrigin next_origin =
          pull_origin(*next_retained_origin);
      next_height = progress.contiguous_height + 1;
      if (next_height > next_origin.first_height) {
        co_return pull_failure(
            EventIndexerPullProgressConflict,
            "indexer progress crosses its successor epoch boundary");
      }
      if (next_height == next_origin.first_height) {
        if (progress.last_consensus_hash != next_origin.first_prev_hash) {
          co_return pull_failure(
              EventIndexerPullProgressConflict,
              "indexer progress does not reach its successor epoch boundary");
        }
        response_origin = next_origin;
      }
    }
  }

  // True when the caller has nothing left to pull: past the tail, or at the
  // exhausted height.
  const auto caught_up_at = [&](BlockHeight tail) {
    return next_height > tail ||
           (next_height == INT64_MAX && carries_cursor(request.progress) &&
            request.progress.initialized().contiguous_height == INT64_MAX);
  };

  // Park at the tail instead of answering "caught up" and being asked again
  // later; at the tip that re-ask, not the ingest, was the dominant term in
  // how long a committed block took to become queryable. Each pass re-reads
  // the tail under the publication lock, and a pass that finds a block falls
  // through to serve it.
  bool woken = false;
  while (caught_up_at(finalized_tail)) {
    x23::CoroGuard guard;
    co_await guard(outbox_commit_lock_);
    if (!outbox_reconciled_.load(std::memory_order_acquire) ||
        !current_indexer_origin_ || !finalized_indexer_tail_) {
      co_return pull_failure(EventIndexerPullNotReady,
                             "event outbox origin is unavailable");
    }
    if (*current_indexer_origin_ != current_origin) {
      co_return pull_failure(EventIndexerPullNotReady,
                             "event outbox origin changed");
    }
    finalized_tail = *finalized_indexer_tail_;
    if (!caught_up_at(finalized_tail)) {
      break;
    }
    if (woken) {
      // Woken without a publication for this caller: a release at teardown,
      // or a re-reconcile that kept the tail. Answer so the server can drain;
      // a live client simply asks again.
      co_return pull_caught_up(response_origin);
    }
    // The progress state says which question this is. Initialized asks
    // whether it is caught up and needs the answer now: IndexerPullController
    // sends that on the first pull of every connection and marks itself
    // caught up only on the reply, which gates its health and startup. A
    // client that reconnected or restarted with persisted progress is asking
    // exactly that, and must not be mistaken for one that wants to wait.
    // CaughtUp has been answered on this connection already and is asking to
    // be told about the next block, so it parks here.
    if (request.progress.state() !=
        IndexerProgressState::IndexerProgressCaughtUp) {
      co_return pull_caught_up(response_origin);
    }
    // Sampled under the publication lock, which is also where commit bumps
    // it, so wait(seen) cannot miss a publication that lands after the tail
    // was read: it simply does not suspend. The lock is released first;
    // commit needs it to publish the very record being waited for.
    const std::uint64_t seen = indexer_publications_.load();
    // Also under the lock: ~EventIndexerServer sets [draining] before
    // release_indexer_pulls() bumps the counter under this same lock. A pull
    // whose sample precedes the release is woken by that bump; one whose
    // sample follows it reads the flag here and answers instead of parking
    // on a count nothing will move past.
    if (draining.load(std::memory_order_acquire)) {
      co_return pull_caught_up(response_origin);
    }
    // Checked after the sample: a notice enqueued before it is in the mailbox
    // here, and one enqueued after it bumps past [seen] so wait() does not
    // suspend. Either way the client is answered, drains, asks again, parks.
    {
      const std::lock_guard notices(tx_failure_mutex_);
      if (!tx_failure_mailbox_.empty()) {
        co_return pull_caught_up(response_origin);
      }
    }
    guard.reset();
    co_await indexer_publications_.wait(seen);
    woken = true;
  }

  auto record =
      co_await indexer_outbox_store_.lookup_validated_committed_record(
          next_height);
  if (!record) {
    error("failed to inspect pullable committed outbox record {}: {}",
          next_height, record.error());
    co_return pull_failure(EventIndexerPullInternalFailure,
                           "pullable durable outbox record is unavailable");
  }
  if (!*record) {
    error("pullable committed outbox record {} is missing", next_height);
    co_return pull_failure(EventIndexerPullInternalFailure,
                           "pullable durable outbox record is unavailable");
  }
  if ((**record).protocol != response_origin.protocol) {
    if (response_origin != current_origin) {
      x23::CoroGuard guard;
      co_await guard(outbox_commit_lock_);
      if (!outbox_reconciled_.load(std::memory_order_acquire) ||
          !current_indexer_origin_ ||
          *current_indexer_origin_ != current_origin) {
        co_return pull_failure(EventIndexerPullNotReady,
                               "event outbox state changed during pull");
      }
      co_return pull_caught_up(response_origin);
    }
    error("pullable committed outbox record {} has the wrong epoch",
          next_height);
    co_return pull_failure(EventIndexerPullInternalFailure,
                           "pullable durable outbox record has wrong epoch");
  }
  auto loaded = co_await indexer_outbox_store_.load_committed_record(
      next_height, response_origin.protocol);
  if (!loaded) {
    error("failed to load pullable committed outbox record {}: {}", next_height,
          loaded.error());
    co_return pull_failure(EventIndexerPullInternalFailure,
                           "pullable durable outbox payload is invalid");
  }
  if (loaded->info != **record) {
    error("pullable committed outbox record {} failed identity validation",
          next_height);
    co_return pull_failure(EventIndexerPullInternalFailure,
                           "pullable durable outbox identity is invalid");
  }
  // The loaded record validated the header's consensus_hash, and the store
  // has established the file's roots -- when it published or promoted the
  // record, or once on this process's first load -- so preserve that durable
  // identity instead of hashing the consensus value again.
  IndexerCommittedBlock block{
      .payload = std::move(loaded->payload),
      .identity =
          IndexerCommittedBlockIdentity{
              .consensus_hash = loaded->info.consensus_hash,
          },
  };

  {
    x23::CoroGuard guard;
    co_await guard(outbox_commit_lock_);
    if (!outbox_reconciled_.load(std::memory_order_acquire) ||
        !current_indexer_origin_ ||
        *current_indexer_origin_ != current_origin ||
        !finalized_indexer_tail_ || *finalized_indexer_tail_ < next_height) {
      co_return pull_failure(EventIndexerPullNotReady,
                             "event outbox state changed during pull");
    }
  }
  co_return pull_block(std::move(response_origin), std::move(block));
}

void
EventRPCContext::enqueue_tx_failure(TransactionHash tx_hash,
                                    TxFailureDiagnostic diagnostic)
{
  {
    std::lock_guard guard(tx_failure_mutex_);
    if (tx_failure_mailbox_.size() == kMaxTxFailureNotices) {
      warn_every_n_sec(5.0F, "tx-failure notice dropped: mailbox is full");
      return;
    }
    tx_failure_mailbox_.push_back(IndexerTxFailureNotice{
        .tx_hash = std::move(tx_hash),
        .diagnostic = std::move(diagnostic),
    });
  }
  // The indexer drains notices only after a block pull returns, so a pull
  // parked at the tip would hold this one until the next commit. Wake it: it
  // answers caught-up and the client drains.
  publish_indexer_wake();
}

IndexerTxFailureNoticeBatch
EventRPCContext::pull_tx_failures()
{
  IndexerTxFailureNoticeBatch notices;
  std::lock_guard guard(tx_failure_mutex_);
  notices.reserve(tx_failure_mailbox_.size());
  for (auto &notice : tx_failure_mailbox_) {
    notices.push_back(std::move(notice));
  }
  tx_failure_mailbox_.clear();
  return notices;
}

x23::Async<EventStatus<void>>
EventRPCContext::abandon_block(BlockID block_id)
{
  if (!reserve_block_operation(block_id, BlockOperation::kAbandoning)) {
    co_return EventError{EventErrorCode::kBadBlockID};
  }
  info("EventRPCContext::abandon_block: block_id={} acquiring lock", block_id);

  PerThreadARC<EventBlockContext> *context_ptr = nullptr;
  bool closing = false;
  {
    std::scoped_lock g(lock_);
    info("EventRPCContext::abandon_block: block_id={} lock acquired", block_id);

    auto it = event_block_contexts_.find(block_id);
    if (it != event_block_contexts_.end()) {
      context_ptr = &it->second;
      if (!context_ptr->try_acquire_reference()) {
        block_operations_.erase(block_id);
        co_return EventError{EventErrorCode::kBadBlockID};
      }
      closing = context_ptr->get().closing();
      CHECK(!context_ptr->initiate_shutdown());
    }
  }

  if (context_ptr == nullptr) {
    finish_block_operation(block_id, nullptr, false);
    co_return EventError{EventErrorCode::kBadBlockID};
  }

  if (closing) {
    co_await context_ptr->get().wait_file_done();
  }
  else {
    info("EventRPCContext::abandon_block: block_id={} awaiting abandon",
         block_id);
    co_await context_ptr->get().await_abandon();
    context_ptr->get().delete_events_file();
  }

  info("EventRPCContext::abandon_block: block_id={} done (post-close), gc",
       block_id);
  finish_block_operation(block_id, context_ptr, true);
  co_return EventStatus<void>();
}

bool
EventRPCContext::reserve_block_operation(BlockID block_id,
                                         BlockOperation operation)
{
  std::scoped_lock g(lock_);
  return block_operations_.try_emplace(block_id, operation).second;
}

void
EventRPCContext::finish_block_operation(
    BlockID block_id, PerThreadARC<EventBlockContext> *context, bool shutdown)
{
  x23::UniqueFd events_file;
  {
    std::scoped_lock g(lock_);
    if (context != nullptr) {
      auto it = event_block_contexts_.find(block_id);
      CHECK(it != event_block_contexts_.end());
      CHECK(&it->second == context);
      bool released = context->release_reference();
      if (released || (shutdown && context->initiate_shutdown())) {
        events_file = gc_context_internal(g, it);
      }
    }
    block_operations_.erase(block_id);
  }
  if (events_file) {
    close_events_file_async(std::move(events_file));
  }
}

void
EventRPCContext::gc_context(BlockID block_id)
{
  x23::UniqueFd events_file;
  {
    std::scoped_lock g(lock_);

    auto it = event_block_contexts_.find(block_id);
    assert(it != event_block_contexts_.end());
    events_file = gc_context_internal(g, it);
  }
  if (events_file) {
    close_events_file_async(std::move(events_file));
  }
}

x23::Detached
EventRPCContext::close_events_file_async(x23::UniqueFd events_file)
{
  // The last close of an unlinked events file frees its blocks, which blocks
  // for milliseconds on a large block.  Pool workers are reserved for work
  // that does not block (see ThreadPool::spawn), so run it on a thread
  // outside the pool; this coroutine resumes in the pool once it is done.
  // The reply that triggered the teardown does not wait for it either way.
  auto *pool = x23::ThreadPool::get_thread_pool();
  if (pool == nullptr) {
    pool = &default_threadpool();
  }
  const int fd = events_file.release();
  co_await pool->async([fd] { x23::UniqueFd closer(fd); });
}

void
EventRPCContext::retain_events_file(
    std::scoped_lock<mutex_type> const & /*unused*/, SHA256Hash const &hash)
{
  ++events_file_refs_[hash];
}

void
EventRPCContext::release_events_file(
    std::scoped_lock<mutex_type> const & /*unused*/, SHA256Hash const &hash)
{
  auto it = events_file_refs_.find(hash);
  CHECK(it != events_file_refs_.end());
  CHECK_GT(it->second, 0U);
  if (--it->second > 0) {
    return;
  }
  events_file_refs_.erase(it);
  for (const std::string &name :
       {EventBlockContext::final_events_filename(work_directory_, hash),
        EventBlockContext::final_outbound_filename(work_directory_, hash)}) {
    if (std::remove(name.c_str()) != 0) {
      warn("failed to remove '{}': {}", name, strerror(errno));
    }
  }
}

x23::UniqueFd
EventRPCContext::gc_context_internal(
    std::scoped_lock<mutex_type> const &held,
    std::unordered_map<BlockID, PerThreadARC<EventBlockContext>>::iterator it)
{
  // the block must already have been shutdown by this point,
  // and should have no outstanding references
  //
  // Drop this block's claim on its events file before the context goes away.
  // By here the block is settled: a committed block has already published its
  // durable outbox record (commit_block publishes before it finishes the block
  // operation), and an abandoned block lost to a sibling that committed.  What
  // the file's name may still be needed for is some *other* live block that
  // shares the same event root, which is what the refcount tracks.
  if (it->second.get().has_root_hash()) {
    release_events_file(held, it->second.get().root_hash());
  }

  cache_.erase(it->first);

  // Take the descriptor before the context is destroyed: ~EventBlockContext
  // would otherwise close it here, under lock_.  See the declaration.
  x23::UniqueFd events_file = it->second.get().take_events_fd();
  if (cached_blocks_.size() < kMaxCachedBlocks) {
    cached_blocks_.emplace_back(it->second.get().extract_data());
  }

  event_block_contexts_.erase(it);
  return events_file;
}

PerThreadARCRef<EventBlockContext>
EventRPCContext::get_context(BlockID block_id)
{
  if (auto cached =
          cache_.visit(block_id, [](PerThreadARC<EventBlockContext> &ctx) {
            // A context found closed/closing yields a null reference.
            return ctx.try_acquire_reference() ? &ctx : nullptr;
          })) {
    return PerThreadARCRef<EventBlockContext>(*cached);
  }

  std::scoped_lock g(lock_);
  auto it = event_block_contexts_.find(block_id);
  if (it == event_block_contexts_.end() ||
      !it->second.try_acquire_reference()) {
    return PerThreadARCRef<EventBlockContext>(nullptr);
  }
  // Put the context in this thread's cache so the next lookup skips lock_.
  cache_.insert(block_id, &it->second);
  return PerThreadARCRef<EventBlockContext>(&it->second);
}

} // namespace hogd
