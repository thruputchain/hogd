#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>

#include "event.hh"
#include "event_rpc.hh"
#include "indexer.hh"
#include "transaction.hh"

namespace hogd {

// Event logs and the transaction bodies that produced them, paired by index.
struct EventBlockPairs {
  TxEventLogBatch event_logs;
  ProposedTransactionBatch tx_bodies;
};

// The encoding of an events file: a flat sequence of
// [TxEventLog][ProposedTransaction] pairs with no header or counts.
class EventPairCodec {
public:
  EventPairCodec() = delete;

  static EncodedTxEvent encode(const TxEventLog &event,
                               const ProposedTransaction &body);

  // Whether the lengths in [encoded] fit its bytes, with room for the event
  // log's leading tx_hash. Does not check the encoding.
  static bool lengths_fit(const EncodedTxEvent &encoded);

  // The size of the events file that holds these batches.
  static size_t encoded_size(const TxEventLogBatch &event_logs,
                             const ProposedTransactionBatch &tx_bodies);

  // [name] is used in diagnostics only.
  static std::expected<EventBlockPairs, std::string>
  decode(std::span<const uint8_t> bytes, std::string_view name);
};

} // namespace hogd
