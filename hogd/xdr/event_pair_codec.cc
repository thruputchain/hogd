#include "hogd/xdr/event_pair_codec.h"

#include <expected>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "event.hh"
#include "event_rpc.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "indexer.hh"
#include "transaction.hh"
#include "x23/serialize.h"
#include "x23/vec.h"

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

size_t
EventPairCodec::encoded_size(const TxEventLogBatch &event_logs,
                             const ProposedTransactionBatch &tx_bodies)
{
  // The file has no counts; an encoded batch starts with one.
  return x23::xdr_size(event_logs) + x23::xdr_size(tx_bodies) -
         (2 * sizeof(uint32_t));
}

std::expected<EventBlockPairs, std::string>
EventPairCodec::decode(std::span<const uint8_t> bytes, std::string_view name)
{
  // Each decoder reports how many bytes it consumed.
  EventBlockPairs pairs;
  size_t offset = 0;
  while (offset < bytes.size()) {
    TxEventLog event;
    ProposedTransaction body;
    auto used = x23::try_deserialize_from(
        &event, x23::BufViewEnd(x23::BufView(bytes.data() + offset,
                                             bytes.size() - offset)));
    if (!used) [[unlikely]] {
      return std::unexpected(
          std::format("malformed events file {}: {}", name, used.error()));
    }
    offset += *used;
    if (offset >= bytes.size()) {
      return std::unexpected(
          std::format("events file {} ends with an event log that has no "
                      "transaction body",
                      name));
    }
    used = x23::try_deserialize_from(&body,
                                     x23::BufViewEnd(
                                         x23::BufView(bytes.data() + offset,
                                                      bytes.size() - offset)));
    if (!used) [[unlikely]] {
      return std::unexpected(
          std::format("malformed events file {}: {}", name, used.error()));
    }
    offset += *used;
    pairs.event_logs.push_back(std::move(event));
    pairs.tx_bodies.push_back(std::move(body));
  }
  return pairs;
}

} // namespace hogd
