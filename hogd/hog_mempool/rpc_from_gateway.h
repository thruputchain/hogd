// -*-C++-*-

#pragma once

#include <atomic>
#include <cstdint>
#include <format>
#include <memory>
#include <stdexcept>
#include <utility>

#include "hogd/base/log.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/hog_mempool/rpc_from_coord.h"
#include "hogd/hog_mempool/scheduler.h"
#include "hogd/version.h"
#include "network.hh"
#include "parallel.hh"
#include "rpc_types.hh"
#include "sched_coord.hh"
#include "sched_gateway.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/vec.h"
#include "x23/x23.h"

namespace hogd {

// SchedGateway1 server: the scheduler-side methods exposed to the
// public RPC gateway.  Delegates to MempoolCoordinatorRpc for the
// underlying mempool/scheduler operations.
class MempoolGatewayRpc {
public:
  using rpc_service = SchedGateway1;

  explicit MempoolGatewayRpc(MempoolCoordinatorRpc *coord) : coord_(coord) {}

  MempoolGatewayRpc(const MempoolGatewayRpc &) = delete;
  MempoolGatewayRpc &operator=(const MempoolGatewayRpc &) = delete;
  MempoolGatewayRpc(MempoolGatewayRpc &&) = delete;
  MempoolGatewayRpc &operator=(MempoolGatewayRpc &&) = delete;

  static SchedGatewayIntroOutcome schedgateway_intro(ProtocolCommit protocol)
  {
    if (protocol != version::kHogdProtocol()) {
      return SchedGatewayIntroOutcome::SchedGatewayIntroMismatchedProtocol;
    }
    return SchedGatewayIntroOutcome::SchedGatewayIntroSuccess;
  }

  x23::Async<SchedGatewaySubmitOutcomeBatch>
  schedgateway_submit_tx_batch(ParallelSignedTransactionBatch batch)
  {
    return coord_->submit_unvetted_with_outcomes(std::move(batch));
  }

  x23::Async<ExpectedDBTip> schedgateway_get_tip()
  {
    SchedulerGetTipResult tip = co_await coord_->schedcoord_get_tip();
    if (tip.outcome() == SchedulerGetTipOutcome::SchedulerGetTipOK) {
      ExpectedDBTip out;
      out.error(RPCError::kRPCNone);
      out.db_tip() = tip.db_tip();
      co_return out;
    }
    // Pre-genesis or any other non-OK outcome: surface as kRPCNotFound.
    co_return ExpectedDBTip(RPCError::kRPCNotFound);
  }

  // Bound on a lookup arriving over the public gateway.
  //
  // [MempoolCoordinatorRpc::kMaxLookupTransactionsBatchSize] is sized for
  // chuckd, which legitimately asks for a whole block's worth when repairing
  // a peer's missing transactions.  Nothing on this port is authenticated --
  // [schedgateway_intro] is a protocol compare that records no state -- so
  // the public surface gets its own, far tighter, limit.  Wallet-style
  // receipt lookups are the use case here, and the known client looks
  // transactions up one at a time.
  //
  // [lookup_transactions_by_body] has no limit of its own because this is its
  // only caller; a second caller would need its own bound.
  static constexpr size_t kMaxGatewayLookupTxBatchSize = 1'024;
  static_assert(kMaxGatewayLookupTxBatchSize <
                    MempoolCoordinatorRpc::kMaxLookupTransactionsBatchSize,
                "the unauthenticated surface must not be the looser one");

  x23::XdrVec<x23::XdrSharedPtr<SignedTransaction>>
  schedgateway_lookup_tx(const TransactionHashBatch &tx_hashes)
  {
    if (tx_hashes.size() > kMaxGatewayLookupTxBatchSize) {
      throw std::runtime_error(std::format(
          "schedgateway_lookup_tx: {} hashes requested, limit is {}",
          tx_hashes.size(), kMaxGatewayLookupTxBatchSize));
    }
    return coord_->lookup_transactions_by_body(tx_hashes);
  }

  SchedulerTransactionOutcomeBatch schedgateway_lookup_transaction_outcomes(
      const TransactionHashBatch &tx_hashes)
  {
    return coord_->schedcoord_lookup_transaction_outcomes(tx_hashes);
  }

  PendingTxCount schedgateway_pending_tx_count()
  {
    // size() is the mempool runqueue + stranded count: the full
    // "pending tx" view from the scheduler's perspective.
    return coord_->scheduler()->size();
  }

  void shut_down() { shutdown_flag_ = true; }
  void await_shutdown_request() { shutdown_flag_.wait(false); }

private:
  std::atomic<bool> shutdown_flag_ = false;
  MempoolCoordinatorRpc *coord_;
};

static_assert(is_SchedGateway1<MempoolGatewayRpc *, x23::MaybeAsync>);

class MempoolGatewayServer : public RpcServer<MempoolGatewayRpc> {
public:
  explicit MempoolGatewayServer(MempoolCoordinatorRpc *coord) : RpcServer(coord)
  {}
};

} // namespace hogd
