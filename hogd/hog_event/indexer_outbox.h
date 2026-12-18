#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "event_outbox_internal.hh"
#include "hogd/base/cleanup.h"
#include "hogd/crypto/crypto.h"
#include "hogd/xdr/indexer_payload_validation.h"
#include "hogd/xdr/protocol_token.h"
#include "indexer.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/corosync.h"

namespace hogd {

inline constexpr uint32_t kIndexerOutboxEnvelopeFormatVersion = 1;
inline constexpr size_t kIndexerRpcRecordMarkerBytes = sizeof(uint32_t);
inline constexpr size_t kMaxIndexerEventPullRpcRecordBytes =
    kIndexerRpcMaxMessageSize + kIndexerRpcRecordMarkerBytes;
// A durable payload can never be larger than the RPC body that must replay it.
// The actual committed limit is lower because the call header, origin, block
// identity, and record marker are also counted exactly before publication.
inline constexpr size_t kMaxIndexerOutboxPayloadBytes =
    kIndexerRpcMaxMessageSize;
// The bounded XDR header precedes raw payload bytes. Keep slack explicit so
// header reads remain fixed-size even if another fixed identity is added.
inline constexpr size_t kMaxIndexerOutboxHeaderBytes = 512;
inline constexpr size_t kMaxIndexerOutboxWrapperOverhead =
    kMaxIndexerOutboxHeaderBytes;
static_assert(kMaxIndexerOutboxPayloadBytes <=
              SIZE_MAX - kMaxIndexerOutboxWrapperOverhead);
inline constexpr size_t kMaxIndexerOutboxFileBytes =
    kMaxIndexerOutboxPayloadBytes + kMaxIndexerOutboxWrapperOverhead;

template<typename T> using IndexerOutboxStatus = std::expected<T, std::string>;

struct IndexerOutboxCommittedRecordInfo {
  BlockHeight block_height;
  ProtocolCommit protocol;
  uint64_t payload_byte_length;
  ConsensusValueHash consensus_hash;
  ConsensusValueHash prev_hash;
  // Names the <event_root>.events file the record's pairs live in.
  EventsHash event_root;

  bool operator==(const IndexerOutboxCommittedRecordInfo &) const = default;
};

struct IndexerOutboxCandidateRecordInfo {
  BlockID block_id;
  BlockHeight block_height;
  ProtocolCommit protocol;
  uint64_t payload_byte_length;
  SHA256Hash payload_digest;
  EventsHash event_root;
};

struct IndexerOutboxEpochOriginInfo {
  ProtocolCommit protocol;
  uint64_t epoch_sequence;
  BlockHeight first_height;
  ConsensusValueHash first_prev_hash;
  uint64_t payload_byte_length;
  SHA256Hash payload_digest;
};

struct IndexerOutboxCanonicalBoundary {
  BlockHeight height;
  ConsensusValueHash consensus_hash;
};

struct IndexerOutboxLoadedCommittedRecord {
  IndexerOutboxCommittedRecordInfo info;
  IndexerOutboxCommittedPayload payload;
};

// Generated XDR members confuse clang-tidy's exception propagation.
// NOLINTBEGIN(bugprone-exception-escape)
struct IndexerOutboxValidatedHistory {
  std::vector<IndexerOutboxCommittedRecordInfo> records;
  // The outbound root of each current-protocol record, naming the
  // <outbound root>.outbound file it references.
  std::vector<OutboundHash> outbound_roots;
  std::vector<IndexerOutboxEpochOriginInfo> origins;
  std::optional<IndexerOutboxEpochOrigin> current_origin;
  std::optional<IndexerOutboxCommittedRecordInfo> latest;
  std::optional<IndexerOutboxCanonicalBoundary> canonical_boundary;
};
// NOLINTEND(bugprone-exception-escape)

enum class IndexerOutboxFaultPoint {
  kVerifyPublishedInode,
  kClosePublishedTemp,
  kUnlinkPublishedTemp,
  kFsyncPublishedDirectory,
  kFsyncParentDirectory,
  kSyncDeferredCommitted,
};

// Process-global, one-shot syscall fault injection for durability tests.
void fail_next_indexer_outbox_operation_for_test(IndexerOutboxFaultPoint point);

// These preflight helpers do not allocate, allowing boundary tests at the bulk
// RPC limit without constructing enormous buffers.
IndexerOutboxStatus<size_t>
indexer_outbox_file_size_for_payload(size_t payload_size);
IndexerOutboxStatus<void> validate_indexer_outbox_file_size(size_t file_size);
IndexerOutboxStatus<size_t> indexer_event_pull_rpc_record_size_for_parts(
    size_t consensus_value_xdr_size, size_t event_logs_xdr_size,
    size_t tx_bodies_xdr_size, size_t outbound_messages_xdr_size);

// The outbox directory is private, operator-owned state. open() requires an
// existing 0700 directory. open_or_create_in() creates indexer-outbox beneath
// its parent and syncs the parent on first creation. Both take a nonblocking
// exclusive flock on the stable directory fd before cleanup, so one process
// owns a store at a time. All later operations remain relative to this fd.
class IndexerOutboxStore {
public:
  static IndexerOutboxStatus<IndexerOutboxStore>
  open(std::string_view directory);
  static IndexerOutboxStatus<IndexerOutboxStore>
  open_or_create_in(std::string_view parent_directory);

  // Generated XDR members confuse clang-tidy's exception propagation.
  // NOLINTBEGIN(bugprone-exception-escape)
  IndexerOutboxStore(IndexerOutboxStore &&) noexcept = default;
  IndexerOutboxStore &operator=(IndexerOutboxStore &&) noexcept = default;
  // NOLINTEND(bugprone-exception-escape)
  IndexerOutboxStore(const IndexerOutboxStore &) = delete;
  IndexerOutboxStore &operator=(const IndexerOutboxStore &) = delete;

  static std::string candidate_filename(BlockID block_id);
  static std::string committed_filename(BlockHeight block_height);
  // The token is the file's identity, so it has exactly one spelling here:
  // the full fixed-width array, padding included. Taking text instead would
  // let a caller name a file from an unpadded token and then fail to match it
  // against the padded one its own header round-trips back.
  static std::string epoch_origin_filename(const ProtocolCommit &protocol);
  static std::string current_epoch_origin_filename();
  // The name, in the events directory, of the outbound file for [root].
  static std::string outbound_filename(const OutboundHash &root);
  IndexerOutboxStatus<void>
  publish_candidate(const IndexerOutboxCandidatePayload &payload) const;
  // publish_candidate() for a payload whose two vectors are already encoded,
  // as they are on the event ingest path. Writes the identical record without
  // re-serializing or concatenating the element bytes. event_bufs and body_bufs
  // must be index-aligned when each list is concatenated, and both vectors are
  // emitted with pair_count entries.
  IndexerOutboxStatus<void>
  publish_candidate_encoded(BlockID block_id, BlockHeight block_height,
                            SHA256Hash event_root, uint32_t pair_count,
                            std::span<const x23::Buf> event_bufs,
                            std::span<const x23::Buf> body_bufs) const;
  IndexerOutboxStatus<IndexerOutboxCandidatePayload>
  load_candidate(BlockID block_id) const;
  IndexerOutboxStatus<bool> has_candidate(BlockID block_id) const;
  IndexerOutboxStatus<void> remove_candidate(BlockID block_id) const;
  IndexerOutboxStatus<std::vector<IndexerOutboxCandidateRecordInfo>>
  enumerate_candidate_records_raw() const;

  x23::Async<IndexerOutboxStatus<void>>
  publish_committed(const IndexerOutboxCommittedPayload &payload) const;
  // Publishes a committed record for an events file this process already
  // streamed and made durable: the record is written by reference, without
  // reading the file back or recomputing the consensus roots. The caller
  // vouches for the root (the live block context computed it over the pairs it
  // streamed), so this is only for the live commit path; restart promotion and
  // synthetic publishers go through publish_committed, which validates the
  // full payload. The referenced file must exist -- publication fails closed
  // if it does not -- and its size is checked against the pull RPC replay
  // bound so an unservable record is rejected at commit, not at first pull.
  //
  // Not durable on return: call sync_committed() for this height before
  // publishing the next.
  x23::Async<IndexerOutboxStatus<void>> publish_committed_reference(
      const IndexerOutboxCommittedStoredPayload &stored) const;
  // Makes a publish_committed_reference() record durable: fsyncs the record,
  // then the directory. Blocking, and safe to call off the publication lock
  // from any thread -- it touches only the record's own file and the directory
  // fd.
  IndexerOutboxStatus<void> sync_committed(BlockHeight block_height) const;
  // Writes [messages], the leaves of the outbound tree whose root is [root],
  // as <root>.outbound beside the events files, durably. A file already under
  // that name holds the same messages, so it is kept.
  IndexerOutboxStatus<void>
  publish_outbound_file(const OutboundHash &root,
                        const OutboundMessageBatch &messages) const;
  // Unlinks <root>.outbound, which nothing claims any longer.
  IndexerOutboxStatus<void>
  remove_outbound_file(const OutboundHash &root) const;
  // The messages <root>.outbound holds. Their root is not recomputed.
  IndexerOutboxStatus<OutboundMessageBatch>
  load_outbound_file(const OutboundHash &root) const;
  x23::Async<IndexerOutboxStatus<IndexerOutboxCommittedPayload>>
  load_committed(BlockHeight block_height) const;
  x23::Async<IndexerOutboxStatus<IndexerOutboxLoadedCommittedRecord>>
  load_committed_record(BlockHeight block_height,
                        const ProtocolCommit &expected_protocol) const;
  // Reconciliation validates the whole immutable namespace before enabling
  // this lookup. Thereafter the singleton flock and no-clobber publication let
  // the latest identity come from the append cache and older identities from
  // one bounded header read without re-hashing payload bytes. Previously
  // acknowledged records are not continuously scrubbed for external mutation.
  x23::Async<
      IndexerOutboxStatus<std::optional<IndexerOutboxCommittedRecordInfo>>>
  lookup_validated_committed_record(BlockHeight block_height) const;
  IndexerOutboxStatus<bool> has_committed(BlockHeight block_height) const;
  IndexerOutboxStatus<std::optional<IndexerOutboxCommittedRecordInfo>>
  latest_committed_record_raw() const;
  IndexerOutboxStatus<IndexerOutboxCommittedRecordInfo>
  load_committed_record_info_raw(BlockHeight block_height) const;

  // Raw filename enumeration only. It sorts recognized committed identities
  // but intentionally does not assert contiguity or canonical-chain semantics;
  // callers load at most one payload at once.
  IndexerOutboxStatus<std::vector<BlockHeight>>
  enumerate_committed_heights_raw() const;
  IndexerOutboxStatus<std::vector<IndexerOutboxCommittedRecordInfo>>
  enumerate_committed_records_raw() const;
  IndexerOutboxStatus<std::vector<IndexerOutboxEpochOriginInfo>>
  enumerate_epoch_origins_raw() const;
  // Under the publication lock, validates immutable file/digest identities,
  // epoch ordering and origins, canonical continuity, and current-protocol
  // payload semantics, then installs the matching append cache.
  x23::Async<IndexerOutboxStatus<IndexerOutboxValidatedHistory>>
  validate_and_cache_committed_history_snapshot(
      std::optional<BlockHeight> max_height = std::nullopt) const;
  IndexerOutboxStatus<std::optional<IndexerOutboxEpochOrigin>>
  load_current_epoch_origin() const;
  x23::Async<IndexerOutboxStatus<void>>
  initialize_current_epoch_origin(BlockHeight first_height,
                                  ConsensusValueHash first_prev_hash) const;
  // False if any recognized final record exists or a recognized temporary
  // record was observed and cleaned while opening this store.
  IndexerOutboxStatus<bool> recognized_namespace_empty() const;
  bool recognized_temporary_residue_on_open() const
  {
    return recognized_residue_on_open_;
  }

  // Recheck the expected append tip and absence of its successor after
  // reconciliation mutations, then update the cache under the publication
  // lock.
  x23::Async<IndexerOutboxStatus<void>> cache_validated_committed_append_tip(
      std::optional<IndexerOutboxCommittedRecordInfo> latest,
      std::optional<IndexerOutboxEpochOrigin> current_origin,
      std::optional<IndexerOutboxCanonicalBoundary> canonical_boundary) const;
  x23::Async<size_t> committed_history_scan_count_for_test() const;

private:
  IndexerOutboxStore(UniqueFd directory_fd, UniqueFd events_directory_fd)
    : directory_fd_(std::move(directory_fd)),
      events_directory_fd_(std::move(events_directory_fd))
  {}

  static IndexerOutboxStatus<IndexerOutboxStore>
  finish_opening(UniqueFd directory_fd);
  IndexerOutboxStatus<void> cleanup_stale_temp_files();
  // Leaves the newest committed record either durable or gone, since a
  // reference publication may have crashed before its sync_committed(). A
  // record that reads back complete is synced; one that does not is removed.
  // Older records are left for validation to reject.
  IndexerOutboxStatus<void> settle_committed_tail();
  // Whether [filename] holds a complete committed record for [block_height]:
  // a well-formed header and, for the current protocol, a stored payload that
  // decodes and matches it. Does not look at the events file.
  IndexerOutboxStatus<void>
  check_committed_record_intact(std::string_view filename,
                                BlockHeight block_height) const;
  IndexerOutboxStatus<void> initialize_current_epoch_origin_unlocked(
      BlockHeight first_height, ConsensusValueHash first_prev_hash) const;
  IndexerOutboxStatus<void> initialize_committed_append_cache_unlocked() const;
  IndexerOutboxStatus<void>
  fail_committed_publication_unlocked(std::string error) const;
  IndexerOutboxStatus<IndexerOutboxValidatedHistory>
  validate_committed_history_unlocked(
      std::optional<BlockHeight> max_height = std::nullopt) const;
  IndexerOutboxStatus<std::vector<std::string>> list_names() const;
  // kSynced is the crash-safe sequence: the bytes are fsynced before the final
  // name is linked, and the directory is fsynced after. kDeferred links the
  // name with neither fsync.
  enum class Durability { kSynced, kDeferred };
  IndexerOutboxStatus<void> publish_bytes(std::string_view filename,
                                          std::span<const std::byte> bytes,
                                          Durability durability) const;
  IndexerOutboxStatus<void>
  publish_bytes(std::string_view filename,
                std::span<const std::span<const std::byte>> pieces,
                Durability durability) const;
  IndexerOutboxStatus<std::vector<uint8_t>>
  load_bytes(std::string_view filename) const;
  IndexerOutboxStatus<IndexerOutboxRecordHeader>
  load_header(std::string_view filename) const;
  IndexerOutboxStatus<IndexerOutboxCommittedRecordInfo>
  load_committed_record_info_header(BlockHeight block_height) const;
  IndexerOutboxStatus<std::vector<uint8_t>>
  load_payload(std::string_view filename,
               const IndexerOutboxRecordHeader &header) const;
  IndexerOutboxStatus<void>
  validate_payload_digest(std::string_view filename,
                          const IndexerOutboxRecordHeader &header) const;
  IndexerOutboxStatus<bool> has_regular_file(std::string_view filename) const;
  // The whole of [name] in the events directory, bounded by the replay limit.
  IndexerOutboxStatus<std::vector<uint8_t>>
  read_payload_file(const std::string &name) const;
  // Writes [bytes] durably as [name] in the events directory unless a file
  // already has that name.
  IndexerOutboxStatus<void>
  publish_payload_file(const std::string &name,
                       std::span<const uint8_t> bytes) const;
  // Reads <event_root>.events and <outbound root>.outbound from the events
  // directory and reassembles the full committed payload the stored record
  // references.
  IndexerOutboxStatus<IndexerOutboxCommittedPayload>
  assemble_committed_payload(const IndexerOutboxRecordHeader &header,
                             std::span<const uint8_t> stored_bytes) const;
  // Publishes the payload's pairs as <event_root>.events if that file does not
  // already exist, first writer wins. The production commit path streamed the
  // file at close, so this is a stat; synthetic publishers get the file
  // written for them from the payload in hand.
  IndexerOutboxStatus<void>
  ensure_events_file(const IndexerOutboxCommittedPayload &payload) const;
  // Size of the events file for [event_root], or a fail-closed error when it
  // is missing or not a regular file.
  IndexerOutboxStatus<uint64_t>
  probe_events_file_size(const EventsHash &event_root) const;
  IndexerOutboxStatus<uint64_t>
  probe_outbound_file_size(const OutboundHash &root) const;
  // Reconciliation-time validation of one current-protocol committed record:
  // decodes the record's own stored payload (a few hundred bytes) against its
  // header, and probes that the referenced events file exists and fits the
  // pull replay record. Deliberately does NOT read the events file: its pairs
  // are validated fail-closed wherever they are loaded, so restart-to-ready
  // stays proportional to record count rather than retained transaction
  // bytes.
  // Returns the record's outbound root.
  IndexerOutboxStatus<OutboundHash> validate_committed_record_reference(
      const IndexerOutboxCommittedRecordInfo &record) const;
  // Common tail of committed publication. [payload_for_ensure] non-null means
  // the caller holds the full payload, a missing events file is written from
  // it, and the record is published synced (publish_committed); null means
  // the file must already exist and the record's sync is deferred
  // (publish_committed_reference).
  x23::Async<IndexerOutboxStatus<void>> publish_committed_stored(
      const IndexerOutboxCommittedStoredPayload &stored,
      const IndexerOutboxCommittedPayload *payload_for_ensure) const;

  UniqueFd directory_fd_;
  // The parent directory, where <event_root>.events files live. A committed
  // record stores only {format_version, consensus_value} and its event logs
  // and transaction bodies are read back from the events file its header's
  // event_root names -- the same file close_block streamed, written once.
  UniqueFd events_directory_fd_;
  bool recognized_residue_on_open_ = false;
  // The generated XDR members are movable without allocation, but clang-tidy
  // follows an infeasible copying path through their implicit move functions.
  struct CommittedAppendCache { // NOLINT(bugprone-exception-escape)
    std::optional<IndexerOutboxCommittedRecordInfo> latest;
    std::optional<IndexerOutboxEpochOrigin> current_origin;
    std::optional<IndexerOutboxCanonicalBoundary> canonical_boundary;
  };
  // There is intentionally no durable latest sidecar: publication of a record
  // and sidecar could not be atomic. Reconciliation/open validation seeds this
  // cache, or direct-store callers rebuild it once lazily. The directory flock
  // guarantees this process is the singleton writer; the coroutine lock
  // serializes its threads without blocking one worker on another. The cache
  // advances only after durable no-clobber publication.
  mutable std::unique_ptr<x23::CoroLock> committed_publication_lock_ =
      std::make_unique<x23::CoroLock>();
  mutable std::optional<CommittedAppendCache> committed_append_cache_;
  // Event roots whose files this process has established: streamed by one of
  // its own blocks, validated in full at promotion, or recomputed once on
  // first load. A load of an established file is a parse and nothing more;
  // a file first seen after a restart gets the full root recomputation once.
  // Guarded by committed_publication_lock_.
  mutable std::unordered_set<SHA256Hash, SipHash24Hasher>
      established_event_roots_;
  // The same for <outbound root>.outbound files.
  mutable std::unordered_set<SHA256Hash, SipHash24Hasher>
      established_outbound_roots_;
  // Serializes outbound file publication. Blocks that share a root close
  // concurrently, and two writers of one temp name would break each other's
  // link.
  mutable std::unique_ptr<std::mutex> outbound_publication_mutex_ =
      std::make_unique<std::mutex>();
  mutable size_t committed_history_scan_count_ = 0;
};

} // namespace hogd
