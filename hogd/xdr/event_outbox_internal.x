// clang-format off

%#include "consensus.hh"
%#include "indexer.hh"
%#include "network.hh"
%#include "rpc_types.hh"
%#include "transaction.hh"
%#include "types.hh"

namespace hogd
{
// clang-format on

// Private durable event-to-indexer outbox schema. This is intentionally not a
// wire protocol: only hogd reads these files. The stable envelope is decoded
// first. Its protocol field gates decoding of payload structs that contain
// current protocol types. Old-protocol files therefore require a matching
// binary or an explicit migration; they must not be decoded after shape drift.
enum IndexerOutboxRecordKind {
  IndexerOutboxCandidate = 0,
  IndexerOutboxCommitted = 1,
  IndexerOutboxEpochOrigin = 2
};

struct IndexerOutboxEpochOrigin {
  unsigned int format_version;
  unsigned hyper epoch_sequence;
  IndexerOutboxOrigin origin;
};

union IndexerOutboxRecordIdentity switch (IndexerOutboxRecordKind kind) {
case IndexerOutboxCandidate:
  BlockID candidate_block_id;
default:
  void;
};

// This bounded header is followed directly by payload_byte_length raw bytes.
// Enumeration decodes only this header; payload XDR is protocol-gated. The
// discriminated identity encodes BlockID only for candidate records.
struct IndexerOutboxRecordHeader {
  unsigned int format_version;
  IndexerOutboxRecordIdentity record_identity;
  unsigned hyper epoch_sequence;
  BlockHeight block_height;
  ProtocolCommit protocol;
  unsigned hyper payload_byte_length;
  // Epoch-origin records only. Candidate and committed records write zeros:
  // a committed record's integrity is the consensus roots recomputed on load,
  // and the slot is retained to keep the stable envelope's wire shape.
  SHA256Hash payload_digest;
  ConsensusValueHash consensus_hash;
  ConsensusValueHash prev_hash;
  EventsHash event_root;
  // Reserved to preserve the stable envelope's wire shape. Older format-1
  // files stored ProposalTxsHash here; current readers ignore this slot.
  SHA256Hash reserved_hash;
};

struct IndexerOutboxCandidatePayload {
  unsigned int format_version;
  BlockID block_id;
  BlockHeight block_height;
  EventsHash event_root;
  TxEventLogBatch event_logs;
  ProposedTransactionBatch tx_bodies;
};

typedef IndexerCommittedBlockPayload IndexerOutboxCommittedPayload;

// What a committed record actually stores. The event logs and transaction
// bodies live once, in the block's content-addressed events file named by
// consensus_value.proposal_header.events_hash (the header's event_root), and
// the outbound messages in the outbound file beside it, under the same root;
// loading a committed record reassembles the full IndexerOutboxCommittedPayload
// from those files and revalidates the consensus roots against the header.
struct IndexerOutboxCommittedStoredPayload {
  unsigned int format_version;
  ConsensusValue consensus_value;
};

} // namespace hogd
