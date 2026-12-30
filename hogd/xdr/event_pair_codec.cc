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
  auto event_log = x23::try_serialize(event);
  CHECK(event_log.has_value());
  auto signed_tx = x23::try_serialize(body.signed_tx);
  CHECK(signed_tx.has_value());
  auto nondeterministic_data =
      x23::try_serialize(body.nondeterministic_proposal_data);
  CHECK(nondeterministic_data.has_value());
  return EncodedTxEvent{
      .event_log = std::move(*event_log),
      .signed_tx = std::move(*signed_tx),
      .nondeterministic_data = std::move(*nondeterministic_data),
  };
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
