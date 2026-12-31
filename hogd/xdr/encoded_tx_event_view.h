#pragma once

#include <type_traits>

#include "event.hh"
#include "event_rpc.hh"
#include "hogd/base/types.h"
#include "transaction.hh"
#include "x23/serialize.h"
#include "x23/x23.h"

namespace hogd {

// Serializes as an EncodedTxEvent straight from the structs it refers to, so a
// send encodes them into the RPC's buffer without building the pair first.
class EncodedTxEventView {
public:
  EncodedTxEventView(const TxEventLog &event_log,
                     const ProposedTransaction &body)
    : event_log_(event_log), body_(body),
      event_log_length_(x23::xdr_size(event_log)),
      body_length_(x23::xdr_size(body)),
      nondeterministic_data_length_(
          x23::xdr_size(body.nondeterministic_proposal_data))
  {}

  friend void xdr_serialize(auto &serializer, const EncodedTxEventView &view)
  {
    // XDR encodings are whole words, so the opaque needs no padding.
    serializer.put32(view.event_log_length_ + view.body_length_);
    serializer(view.event_log_);
    serializer(view.body_);
    serializer.put32(view.event_log_length_);
    serializer.put32(view.nondeterministic_data_length_);
  }

private:
  const TxEventLog &event_log_;
  const ProposedTransaction &body_;
  size_t event_log_length_;
  size_t body_length_;
  size_t nondeterministic_data_length_;
};

} // namespace hogd

template<>
struct x23::serialize_equiv<hogd::EncodedTxEvent, hogd::EncodedTxEventView>
  : std::true_type {};
