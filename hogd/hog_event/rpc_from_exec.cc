#include "hogd/hog_event/rpc_from_exec.h"

#include <utility>

#include "db_conflict.hh"
#include "event.hh"
#include "hogd/base/log.h"
#include "hogd/base/perthread_arc.h"
#include "rpc_types.hh"
#include "transaction.hh"
#include "x23/async.h"

namespace hogd {

x23::Async<RPCError>
EventExecRpc::eventexecutor_open_block(BlockID block_id)
{
  debug("eventexecutor_open_block: block_id={}", block_id);
  auto context = co_await ctx_.get_context(block_id);
  if (!context) {
    info("eventexecutor_open_block: block_id={} bad_block_id", block_id);
    co_return RPCError::kRPCBadBlockID;
  }

  context->executor_open_block();

  if (context.release_reference()) [[unlikely]] {
    co_await ctx_.gc_context(block_id);
  }

  debug("eventexecutor_open_block: block_id={} done", block_id);
  co_return RPCError::kRPCNone;
}

x23::Async<RPCError>
EventExecRpc::eventexecutor_close_block(BlockID block_id)
{
  debug("eventexecutor_close_block: block_id={}", block_id);
  auto context = co_await ctx_.get_context(block_id);
  if (!context) {
    info("eventexecutor_close_block: block_id={} bad_block_id", block_id);
    co_return RPCError::kRPCBadBlockID;
  }

  context->executor_close_block();

  if (context.release_reference()) [[unlikely]] {
    co_await ctx_.gc_context(block_id);
  }

  debug("eventexecutor_close_block: block_id={} done", block_id);
  co_return RPCError::kRPCNone;
}

x23::MaybeAsync<RPCError>
EventExecRpc::eventexecutor_emit_event(BlockID block_id,
                                       TransactionID /*unused*/,
                                       TxEventLog event_log,
                                       ProposedTransaction proposed_tx)
{
  auto cached = ctx_.find_cached_context(block_id);
  if (!cached) [[unlikely]] {
    // The lookup may wait, so it starts inside the coroutine that awaits it:
    // nothing is in flight while that coroutine's frame is allocated.
    return emit_event_after_lookup(block_id, std::move(event_log),
                                   std::move(proposed_tx));
  }
  return emit_event_with_context(block_id, std::move(*cached), event_log,
                                 proposed_tx);
}

x23::MaybeAsync<RPCError>
EventExecRpc::emit_event_with_context(
    BlockID block_id, PerThreadARCRef<EventBlockContext> context,
    const TxEventLog &event_log, const ProposedTransaction &proposed_tx)
{
  if (!context) {
    return RPCError::kRPCBadBlockID;
  }

  // The body is accumulated alongside the event log and forwarded to the
  // indexer when it pulls the durable committed record.
  const EventBlockContext::StagedEvent staged =
      context->stage_event(event_log, proposed_tx);
  if (staged.needs_flush) [[unlikely]] {
    return emit_event_after_flush(block_id, std::move(context));
  }

  const RPCError result =
      staged.added ? RPCError::kRPCNone : RPCError::kRPCBadBlockID;
  if (context.release_reference()) [[unlikely]] {
    return gc_context_then(block_id, result);
  }
  return result;
}

x23::Async<RPCError>
EventExecRpc::emit_event_after_lookup(BlockID block_id, TxEventLog event_log,
                                      ProposedTransaction proposed_tx)
{
  auto context = co_await ctx_.get_context(block_id);
  co_return co_await emit_event_with_context(block_id, std::move(context),
                                             event_log, proposed_tx);
}

x23::Async<RPCError>
EventExecRpc::emit_event_after_flush(BlockID block_id,
                                     PerThreadARCRef<EventBlockContext> context)
{
  // Starts on the thread that staged the event, before anything waits, as
  // flush_full_buffer() requires.
  co_await context->flush_full_buffer();
  if (context.release_reference()) [[unlikely]] {
    co_await ctx_.gc_context(block_id);
  }
  co_return RPCError::kRPCNone;
}

x23::Async<RPCError>
EventExecRpc::gc_context_then(BlockID block_id, RPCError result)
{
  co_await ctx_.gc_context(block_id);
  co_return result;
}

RPCError
EventExecRpc::eventexecutor_report_tx_failure(TransactionHash tx_hash,
                                              TxFailureDiagnostic diag)
{
  ctx_.enqueue_tx_failure(std::move(tx_hash), std::move(diag));
  return RPCError::kRPCNone;
}

} // namespace hogd
