#include "hogd/hog_exec/runtime/event_server_proxy.h"

#include "db_conflict.hh"
#include "event.hh"
#include "event_rpc.hh"
#include "ffi_enums.hh"
#include "hogd/base/log.h"
#include "hogd/base/rpc_client.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/xdr/event_pair_codec.h"
#include "outbound_queue.hh"
#include "rpc_types.hh"
#include "transaction.hh"
#include "x23/async.h"
#include "x23/cpumap.h"
#include "x23/serialize.h"
#include "x23/sockio.h"

namespace hogd {

namespace {

auto
connect_to_event_server(x23::HostPort const &host_port, x23::CpuMap const &map,
                        size_t max_message_size)
{
  info("Connecting to event server on host port {}", host_port.show());
  return connect_rpc_multiclient(host_port, true, map, max_message_size)
      ->try_client<EventExecutor1>();
}

} // namespace

EventServerProxy::EventServerProxy(x23::HostPort const &host_port,
                                   x23::CpuMap const &map,
                                   size_t max_message_size)
  : client_(connect_to_event_server(host_port, map, max_message_size))
{}

PerTransactionEventServerProxy::PerTransactionEventServerProxy(
    EventServerProxy &event_server_proxy, BlockID block_id, TransactionID tx_id)
  : event_server_proxy_(event_server_proxy), block_id_(block_id), tx_id_(tx_id)
{}

SystemStatus<void>
EventServerProxy::rpc_status(char const *method, x23::XdrStatus<RPCError> reply)
{
  if (!reply) [[unlikely]] {
    error("Unrecoverable: {} failed before an RPC status: {}", method,
          reply.error());
    return SystemError{SystemErrorCode::Unrecoverable};
  }
  const RPCError r = *reply;
  if (r != RPCError::kRPCNone) {
    error("{} failed: {}", method, r);
  }
  switch (r) {
  case RPCError::kRPCNone:
    return {};
  case RPCError::kRPCBadBlockID:
    return SystemError{SystemErrorCode::Abandon};
  default:
    error("Unrecoverable: Received unhandled error type from event server: {}",
          r);
    return SystemError{SystemErrorCode::Unrecoverable};
  }
}

x23::Async<SystemStatus<void>>
EventServerProxy::open_block(BlockID block_id)
{
  auto r = co_await client_.eventexecutor_open_block(block_id);
  co_return rpc_status("open_block", r);
}

x23::Async<SystemStatus<void>>
EventServerProxy::close_block(BlockID block_id)
{
  auto r = co_await client_.eventexecutor_close_block(block_id);
  co_return rpc_status("close_block", r);
}

x23::Async<SystemStatus<void>>
EventServerProxy::emit_event(BlockID block_id, TransactionID tx_id,
                             TxEventLog const &tx_event_log,
                             ProposedTransaction const &proposed_tx,
                             OutboundMessageBatch const &outbound_messages)
{
  const EncodedTxEvent event =
      EventPairCodec::encode(tx_event_log, proposed_tx);
  auto r = co_await client_.eventexecutor_emit_event(block_id, tx_id, event,
                                                     outbound_messages);
  co_return rpc_status("emit_event", r);
}

x23::Async<SystemStatus<void>>
PerTransactionEventServerProxy::emit_events(
    TxEventLog const &tx_event_log, ProposedTransaction const &proposed_tx,
    OutboundMessageBatch const &outbound_messages)
{
  if (emitted_event_) {
    co_return SystemStatus<void>{SystemError{SystemErrorCode::Unrecoverable}};
  }
  emitted_event_ = true;
  co_return co_await event_server_proxy_.emit_event(block_id_, tx_id_,
                                                    tx_event_log, proposed_tx,
                                                    outbound_messages);
}

x23::Detached
EventServerProxy::report_tx_failure(TransactionHash tx_hash,
                                    TxFailureDiagnostic diag)
{
  // Copy the client up front (the body runs synchronously in the caller until
  // the first co_await, so this happens while the caller still owns the
  // proxy): the detached send then owns its own refcounted ClientRef and can
  // safely outlive this proxy. Unlike
  // emit_events, nothing drains these at finish_block, so the send must not
  // depend on `this`.
  client_t client = client_;
  auto r = co_await client.eventexecutor_report_tx_failure(tx_hash, diag);
  if (!r) {
    warn("tx-failure report send failed: {}", r.error());
  }
  else if (*r != RPCError::kRPCNone) {
    warn("tx-failure report dropped by event server: {}", *r);
  }
}

} // namespace hogd
