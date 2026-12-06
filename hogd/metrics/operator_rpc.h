#pragma once

#include "hogd/metrics/health.h"
#include "operator.hh"
#include "x23/async.h"

namespace hogd {

// Serves the operator program (protocol/operator.x) from the process's
// [Health]. It has no intro: the program version selects the decoder, and the
// protocol token is reported only as provenance.
class OperatorRpc {
public:
  using rpc_service = Operator1;

  static x23::Async<void> operator_null() { co_return; }

  static x23::Async<OperatorStatus> operator_status()
  {
    co_return co_await Health::instance().operator_status();
  }
};

} // namespace hogd
