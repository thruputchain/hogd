#pragma once

#include "event.hh"
#include "event_rpc.hh"
#include "hogd/base/log.h"
#include "hogd/xdr/encoded_tx_event_view.h"
#include "transaction.hh"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {

class EventPairCodec {
public:
  EventPairCodec() = delete;

  // What the event server receives when the executor sends an
  // EncodedTxEventView.
  static EncodedTxEvent encode(const TxEventLog &event,
                               const ProposedTransaction &body)
  {
    auto bytes = x23::try_serialize(EncodedTxEventView(event, body));
    CHECK(bytes.has_value());
    EncodedTxEvent encoded;
    auto status = x23::try_deserialize(&encoded, x23::BufView(*bytes));
    CHECK(status.has_value());
    return encoded;
  }
};

} // namespace hogd
