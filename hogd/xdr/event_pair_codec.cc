#include "hogd/xdr/event_pair_codec.h"

#include <utility>

#include "event.hh"
#include "event_rpc.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "transaction.hh"
#include "x23/serialize.h"

namespace hogd {

EncodedTxEvent
EventPairCodec::encode(const TxEventLog &event, const ProposedTransaction &body)
{
  auto pair = x23::try_serialize(event, body);
  CHECK(pair.has_value());
  return EncodedTxEvent{
      .pair = std::move(*pair),
      .event_log_length = static_cast<uint32_t>(x23::xdr_size(event)),
      .nondeterministic_data_length = static_cast<uint32_t>(
          x23::xdr_size(body.nondeterministic_proposal_data)),
  };
}

bool
EventPairCodec::lengths_fit(const EncodedTxEvent &encoded)
{
  return size_t{encoded.event_log_length} +
             encoded.nondeterministic_data_length <=
         encoded.pair.size();
}

} // namespace hogd
