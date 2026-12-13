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

// Called once per emitted event, so the common case -- the block is in this
// thread's context cache and the event fits in the staging buffer -- answers
// without a coroutine frame. A cache miss, a buffer flush, or dropping the
// block's last reference hands off to a coroutine.
x23::MaybeAsync<RPCError>
EventExecRpc::eventexecutor_emit_event(BlockID block_id,
                                       TransactionID /*unused*/,
                                       const TxEventLog &event_log,
                                       const ProposedTransaction &proposed_tx)
{
  auto context = ctx_.get_context(block_id);
  if (!context.has_value()) [[unlikely]] {
    // The dispatcher frees the decoded arguments once the handler suspends,
    // so the coroutine takes its own copies.
    return emit_event_after_lookup(block_id, std::move(context), event_log,
                                   proposed_tx);
  }
  return emit_event_into(block_id, context(), event_log, proposed_tx);
}

x23::MaybeAsync<RPCError>
EventExecRpc::emit_event_into(BlockID block_id,
                              PerThreadARCRef<EventBlockContext> context,
                              const TxEventLog &event_log,
                              const ProposedTransaction &proposed_tx)
{
  if (!context) {
    return RPCError::kRPCBadBlockID;
  }

  // The body is accumulated alongside the event log and forwarded to the
  // indexer when it pulls the durable committed record. add_event() is done
  // with both arguments by the time it returns, whichever arm it returns.
  auto added = context->add_event(event_log, proposed_tx);
  if (!added.has_value()) [[unlikely]] {
    return finish_emit_event(block_id, std::move(context), std::move(added));
  }

  const RPCError result =
      added() ? RPCError::kRPCNone : RPCError::kRPCBadBlockID;
  if (context.release_reference()) [[unlikely]] {
    return gc_context_and_return(block_id, result);
  }
  return result;
}

x23::Async<RPCError>
EventExecRpc::emit_event_after_lookup(
    BlockID block_id,
    x23::MaybeAsync<PerThreadARCRef<EventBlockContext>> lookup,
    TxEventLog event_log, ProposedTransaction proposed_tx)
{
  auto context = co_await lookup;
  co_return co_await emit_event_into(block_id, std::move(context), event_log,
                                     proposed_tx);
}

x23::Async<RPCError>
EventExecRpc::finish_emit_event(BlockID block_id,
                                PerThreadARCRef<EventBlockContext> context,
                                x23::MaybeAsync<bool> added)
{
  const bool ok = co_await added;
  if (context.release_reference()) [[unlikely]] {
    co_await ctx_.gc_context(block_id);
  }
  co_return ok ? RPCError::kRPCNone : RPCError::kRPCBadBlockID;
}

x23::Async<RPCError>
EventExecRpc::gc_context_and_return(BlockID block_id, RPCError result)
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
