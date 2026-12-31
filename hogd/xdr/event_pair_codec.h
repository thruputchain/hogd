#pragma once

#include "event.hh"
#include "event_rpc.hh"
#include "transaction.hh"

namespace hogd {

class EventPairCodec {
public:
  EventPairCodec() = delete;

  static EncodedTxEvent encode(const TxEventLog &event,
                               const ProposedTransaction &body);

  // Whether the lengths in [encoded] fit its pair. Does not check the encoding.
  static bool lengths_fit(const EncodedTxEvent &encoded);
};

} // namespace hogd
