#pragma once

#include "db_conflict.hh"
#include "event.hh"
#include "event_rpc.hh"
#include "hogd/base/rpc_server.h"
#include "hogd/hog_event/rpc_context.h"
#include "rpc_types.hh"
#include "transaction.hh"
#include "x23/async.h"

namespace hogd {

class EventExecRpc {
public:
  using rpc_service = EventExecutor1;

  EventExecRpc(EventRPCContext &ctx) : ctx_(ctx) {}

  static void eventexecutor_null() {}

  x23::Async<RPCError> eventexecutor_open_block(BlockID block_id);
  x23::Async<RPCError> eventexecutor_close_block(BlockID block_id);

  x23::MaybeAsync<RPCError>
  eventexecutor_emit_event(BlockID block_id, TransactionID tx_id,
                           const TxEventLog &event_log,
                           const ProposedTransaction &proposed_tx);

  RPCError eventexecutor_report_tx_failure(TransactionHash tx_hash,
                                           TxFailureDiagnostic diag);

private:
  // The rest of eventexecutor_emit_event() once [context] is known.
  x23::MaybeAsync<RPCError>
  emit_event_into(BlockID block_id, PerThreadARCRef<EventBlockContext> context,
                  const TxEventLog &event_log,
                  const ProposedTransaction &proposed_tx);
  // eventexecutor_emit_event() after a context-cache miss.
  x23::Async<RPCError> emit_event_after_lookup(
      BlockID block_id,
      x23::MaybeAsync<PerThreadARCRef<EventBlockContext>> lookup,
      TxEventLog event_log, ProposedTransaction proposed_tx);
  // emit_event_into() after add_event() handed off a buffer flush.
  x23::Async<RPCError>
  finish_emit_event(BlockID block_id,
                    PerThreadARCRef<EventBlockContext> context,
                    x23::MaybeAsync<bool> added);
  x23::Async<RPCError> gc_context_and_return(BlockID block_id, RPCError result);

  EventRPCContext &ctx_;
};

static_assert(is_EventExecutor1<EventExecRpc *, x23::MaybeAsync>);

class EventExecServer : public RpcServer<EventExecRpc> {
public:
  explicit EventExecServer(EventRPCContext &ctx) : RpcServer(ctx) {}
};

} // namespace hogd
