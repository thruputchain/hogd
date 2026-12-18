#include "hogd/xdr/indexer_payload_validation.h"

#include <cstddef>
#include <expected>
#include <format>
#include <span>

#include "event.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/container/merkle/allocator.h"
#include "hogd/container/merkle/hex_array.h"
#include "hogd/container/merkle/merkle_trie.h"
#include "hogd/container/merkle/node.h"
#include "hogd/container/merkle/outbound_tree.h"
#include "hogd/crypto/crypto.h"
#include "indexer.hh"
#include "outbound_queue.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {
size_t
serialize_event_commitment_leaf(
    x23::Buf &buf, const TxEventLog &event,
    const NondeterministicProposalData &nondeterministic_data)
{
  buf.resize_uninitialized(0);
  x23::serialize_to(&buf, event);
  const size_t event_xdr_size = buf.size();
  x23::serialize_to(&buf, nondeterministic_data);
  return event_xdr_size;
}

IndexerPayloadStatus<IndexerPayloadRoots>
compute_indexer_payload_roots(const TxEventLogBatch &event_logs,
                              const ProposedTransactionBatch &tx_bodies)
{
  if (event_logs.size() != tx_bodies.size()) {
    return std::unexpected("event/body batch cardinalities differ");
  }

  MerkleTriePrefix event_trie(/*allocator_type=*/Allocator<Node>::Type::kBump);
  MerkleTriePrefix tx_trie(/*allocator_type=*/Allocator<Node>::Type::kBump);
  x23::Buf event_leaf;
  for (size_t i = 0; i < tx_bodies.size(); ++i) {
    const TransactionHash body_hash = sha256(tx_bodies[i].signed_tx.tx);
    if (body_hash != event_logs[i].tx_hash) {
      return std::unexpected(std::format(
          "transaction body hash differs from event log at index {}", i));
    }
    if (!tx_trie.insert(HexArray(body_hash), std::span<const std::byte>())) {
      return std::unexpected("event/body batch contains duplicate hashes");
    }
    serialize_event_commitment_leaf(
        event_leaf, event_logs[i], tx_bodies[i].nondeterministic_proposal_data);
    const std::span<const std::byte> bytes =
        std::as_bytes(std::span(event_leaf));
    if (!event_trie.insert(bytes.first<32>(), bytes.subspan(32))) {
      return std::unexpected("event/body batch contains duplicate hashes");
    }
  }
  event_trie.generate_all_hashes(/*num_threads=*/1);
  tx_trie.generate_all_hashes(/*num_threads=*/1);
  return IndexerPayloadRoots{.events_hash = event_trie.get_root_hash(),
                             .txs_hash = tx_trie.get_root_hash()};
}

EventsHash
compute_indexer_outbox_event_root(const TxEventLogBatch &event_logs,
                                  const ProposedTransactionBatch &tx_bodies)
{
  CHECK_EQ(event_logs.size(), tx_bodies.size());
  MerkleTriePrefix trie(/*allocator_type=*/Allocator<Node>::Type::kBump);
  x23::Buf event_leaf;
  for (size_t i = 0; i < event_logs.size(); ++i) {
    serialize_event_commitment_leaf(
        event_leaf, event_logs[i], tx_bodies[i].nondeterministic_proposal_data);
    const std::span<const std::byte> bytes =
        std::as_bytes(std::span(event_leaf));
    CHECK(trie.insert(bytes.first<32>(), bytes.subspan(32)));
  }
  trie.generate_all_hashes(/*num_threads=*/1);
  return trie.get_root_hash();
}

IndexerPayloadStatus<TxsHash>
compute_indexer_txs_root(const ProposedTransactionBatch &tx_bodies)
{
  MerkleTriePrefix trie(/*allocator_type=*/Allocator<Node>::Type::kBump);
  for (const ProposedTransaction &body : tx_bodies) {
    if (!trie.insert(HexArray(sha256(body.signed_tx.tx)),
                     std::span<const std::byte>())) {
      return std::unexpected("transaction batch has duplicate hashes");
    }
  }
  trie.generate_all_hashes(/*num_threads=*/1);
  return trie.get_root_hash();
}

IndexerPayloadStatus<OutboundHash>
compute_indexer_outbound_root(const OutboundMessageBatch &messages)
{
  OutboundTree tree;
  for (size_t i = 0; i < messages.size(); ++i) {
    if (i > 0 && !(messages[i - 1] < messages[i])) {
      return std::unexpected(
          std::format("outbound message {} is not above the one before it", i));
    }
    tree.insert(messages[i]);
  }
  return tree.root_hash(/*num_threads=*/1);
}

IndexerPayloadStatus<void>
validate_indexer_committed_payload(const IndexerCommittedBlockPayload &payload)
{
  if (payload.format_version != kIndexerOutboxFormatVersion) {
    return std::unexpected(
        std::format("unknown committed outbox format version {}",
                    payload.format_version));
  }
  if (payload.consensus_value.proposal_header.block_height < 0) {
    return std::unexpected("committed outbox height is negative");
  }
  auto roots =
      compute_indexer_payload_roots(payload.event_logs, payload.tx_bodies);
  if (!roots) {
    return std::unexpected(roots.error());
  }
  if (roots->events_hash !=
      payload.consensus_value.proposal_header.events_hash) {
    return std::unexpected("event root differs from ProposalHeader");
  }
  if (roots->txs_hash != payload.consensus_value.proposal_header.txs_hash) {
    return std::unexpected("transaction root differs from ProposalHeader");
  }
  auto outbound_root = compute_indexer_outbound_root(payload.outbound_messages);
  if (!outbound_root) {
    return std::unexpected(outbound_root.error());
  }
  if (*outbound_root != payload.consensus_value.proposal_header.outbound_hash) {
    return std::unexpected("outbound root differs from ProposalHeader");
  }
  return IndexerPayloadStatus<void>{};
}

IndexerPayloadStatus<IndexerCommittedBlock>
make_indexer_committed_block(const IndexerCommittedBlockPayload &payload)
{
  if (auto valid = validate_indexer_committed_payload(payload); !valid) {
    return std::unexpected(valid.error());
  }
  return IndexerCommittedBlock{
      .payload = payload,
      .identity =
          IndexerCommittedBlockIdentity{
              .consensus_hash = sha256(payload.consensus_value),
          },
  };
}

IndexerPayloadStatus<void>
validate_indexer_committed_block(const IndexerCommittedBlock &block)
{
  if (auto valid = validate_indexer_committed_payload(block.payload); !valid) {
    return valid;
  }
  if (block.identity.consensus_hash != sha256(block.payload.consensus_value)) {
    return std::unexpected(
        "committed block identity differs from canonical payload");
  }
  return IndexerPayloadStatus<void>{};
}

} // namespace hogd
