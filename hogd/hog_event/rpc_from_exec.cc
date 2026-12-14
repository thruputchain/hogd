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

RPCError
EventExecRpc::eventexecutor_open_block(BlockID block_id)
{
  debug("eventexecutor_open_block: block_id={}", block_id);
  auto context = ctx_.get_context(block_id);
  if (!context) {
    info("eventexecutor_open_block: block_id={} bad_block_id", block_id);
    return RPCError::kRPCBadBlockID;
  }

  context->executor_open_block();

  if (context.release_reference()) [[unlikely]] {
    ctx_.gc_context(block_id);
  }

  debug("eventexecutor_open_block: block_id={} done", block_id);
  return RPCError::kRPCNone;
}

RPCError
EventExecRpc::eventexecutor_close_block(BlockID block_id)
{
  debug("eventexecutor_close_block: block_id={}", block_id);
  auto context = ctx_.get_context(block_id);
  if (!context) {
    info("eventexecutor_close_block: block_id={} bad_block_id", block_id);
    return RPCError::kRPCBadBlockID;
  }

  context->executor_close_block();

  if (context.release_reference()) [[unlikely]] {
    ctx_.gc_context(block_id);
  }

  debug("eventexecutor_close_block: block_id={} done", block_id);
  return RPCError::kRPCNone;
}

x23::MaybeAsync<RPCError>
EventExecRpc::eventexecutor_emit_event(BlockID block_id,
                                       TransactionID /*unused*/,
                                       const TxEventLog &event_log,
                                       const ProposedTransaction &proposed_tx)
{
  auto context = ctx_.get_context(block_id);
  if (!context) {
    return RPCError::kRPCBadBlockID;
  }

  // The body is accumulated alongside the event log and forwarded to the
  // indexer when it pulls the durable committed record. add_event() is done
  // with both arguments by the time it returns, whichever arm it returns.
  auto added = context->add_event(event_log, proposed_tx);
  if (!added.has_value()) [[unlikely]] {
    return emit_event_after_flush(block_id, std::move(context),
                                  std::move(added));
  }

  const RPCError result =
      added.value() ? RPCError::kRPCNone : RPCError::kRPCBadBlockID;
  if (context.release_reference()) [[unlikely]] {
    ctx_.gc_context(block_id);
  }
  return result;
}

x23::Async<RPCError>
EventExecRpc::emit_event_after_flush(BlockID block_id,
                                     PerThreadARCRef<EventBlockContext> context,
                                     x23::MaybeAsync<bool> added) noexcept
{
  const bool ok = co_await added;
  if (context.release_reference()) [[unlikely]] {
    ctx_.gc_context(block_id);
  }
  co_return ok ? RPCError::kRPCNone : RPCError::kRPCBadBlockID;
}

RPCError
EventExecRpc::eventexecutor_report_tx_failure(TransactionHash tx_hash,
                                              TxFailureDiagnostic diag)
{
  ctx_.enqueue_tx_failure(std::move(tx_hash), std::move(diag));
  return RPCError::kRPCNone;
}

} // namespace hogd
