#pragma once

#include "coord_sched.hh"
#include "hogd/base/types.h"
#include "proposal.hh"
#include "transaction.hh"
#include "x23/async.h"

namespace hogd {

class DevCoordinatorSchedRpc {
public:
  using rpc_service = CoordScheduler1;

  DevCoordinatorSchedRpc() = default;

  static void coordscheduler_null() {}

  static void
  coordscheduler_notify_vetted(const ParallelSignedTransactionBatch & /*txs*/)
  {}

  void shut_down()
  {
    // v1 mirrors MempoolTestInfra's fake coordinator: there is no persistent
    // coordinator state to drain, and process shutdown owns the surrounding
    // server lifetime.
  }
};
static_assert(is_CoordScheduler1<DevCoordinatorSchedRpc *, x23::MaybeAsync>);

} // namespace hogd
