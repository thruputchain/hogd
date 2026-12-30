#include "hogd/hog_event/indexer_outbox.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <expected>
#include <fcntl.h>
#include <format>
#include <limits>
#include <optional>
#include <set>
#include <span>
// NOLINTNEXTLINE(modernize-deprecated-headers)
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "consensus.hh"
#include "event_outbox_internal.hh"
#include "hogd/base/cleanup.h"
#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_event/event_block_context.h"
#include "hogd/hog_event/metrics.h"
#include "hogd/version.h"
#include "hogd/xdr/event_pair_codec.h"
#include "hogd/xdr/protocol_token.h"
#include "indexer.hh"
#include "indexer_payload_validation.h"
#include "outbound_queue.hh"
#include "rpc_types.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/corosync.h"
#include "x23/rpc_common.h"
#include "x23/rpc_msg.hh"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {
namespace {

constexpr std::string_view kCandidatePrefix = "candidate-";
constexpr std::string_view kCommittedPrefix = "committed-";
constexpr std::string_view kEpochOriginPrefix = "epoch-origin-";
constexpr std::string_view kOutboxSuffix = ".outbox";
constexpr std::string_view kTempMarker = ".tmp.";
constexpr std::string_view kOutboxDirectory = "indexer-outbox";
constexpr size_t kIdentityDigits = 20;
static_assert(x23::detail::xdr_size_bounds<ConsensusValue>().max_ <
              kIndexerRpcMaxMessageSize);

std::atomic<int> injected_fault{-1};

bool
consume_fault(IndexerOutboxFaultPoint point)
{
  int expected = static_cast<int>(point);
  return injected_fault.compare_exchange_strong(expected, -1);
}

std::string
system_error(std::string_view operation, int error)
{
  return std::format("{}: {}", operation, std::strerror(error));
}

std::optional<size_t>
checked_add(size_t lhs, size_t rhs)
{
  if (lhs > std::numeric_limits<size_t>::max() - rhs) {
    return std::nullopt;
  }
  return lhs + rhs;
}

template<typename Integer>
std::optional<Integer>
parse_filename_identity(std::string_view filename, std::string_view prefix)
{
  const size_t expected_size =
      prefix.size() + kIdentityDigits + kOutboxSuffix.size();
  if (filename.size() != expected_size || !filename.starts_with(prefix) ||
      !filename.ends_with(kOutboxSuffix)) {
    return std::nullopt;
  }

  std::string_view digits = filename.substr(prefix.size(), kIdentityDigits);
  Integer identity;
  auto [end, error] =
      std::from_chars(digits.data(), digits.data() + digits.size(), identity);
  if (error != std::errc{} || end != digits.data() + digits.size()) {
    return std::nullopt;
  }
  return identity;
}

bool
is_decimal(std::string_view value)
{
  return !value.empty() && std::ranges::all_of(value, [](char c) {
    return c >= '0' && c <= '9';
  });
}

bool
is_epoch_origin_filename(std::string_view filename)
{
  if (!filename.starts_with(kEpochOriginPrefix) ||
      !filename.ends_with(kOutboxSuffix)) {
    return false;
  }
  std::string_view identity =
      filename.substr(kEpochOriginPrefix.size(), filename.size() -
                                                     kEpochOriginPrefix.size() -
                                                     kOutboxSuffix.size());
  return !identity.empty() && std::ranges::all_of(identity, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
  });
}

bool
is_recognized_final_filename(std::string_view filename)
{
  return parse_filename_identity<BlockID>(filename, kCandidatePrefix)
             .has_value() ||
         parse_filename_identity<BlockHeight>(filename, kCommittedPrefix)
             .has_value() ||
         is_epoch_origin_filename(filename);
}

bool
is_recognized_temp_filename(std::string_view filename)
{
  const size_t marker = filename.find(kTempMarker);
  if (marker == std::string_view::npos ||
      !is_recognized_final_filename(filename.substr(0, marker))) {
    return false;
  }
  std::string_view identity = filename.substr(marker + kTempMarker.size());
  const size_t separator = identity.find('.');
  return separator != std::string_view::npos &&
         is_decimal(identity.substr(0, separator)) &&
         is_decimal(identity.substr(separator + 1));
}

// A block's outbound messages, beside its <event_root>.events file.
std::string
outbound_file_basename(const EventsHash &event_root)
{
  return encode_hex(std::as_bytes(std::span(event_root))) + ".outbound";
}

bool
same_inode(const struct stat &lhs, const struct stat &rhs)
{
  return lhs.st_dev == rhs.st_dev && lhs.st_ino == rhs.st_ino;
}

template<typename Payload>
IndexerOutboxStatus<void>
validate_payload_sizes(const Payload &payload)
{
  size_t consensus_value_size = 0;
  if constexpr (std::same_as<Payload, IndexerOutboxCommittedPayload>) {
    consensus_value_size = x23::xdr_size(payload.consensus_value);
  }
  else {
    consensus_value_size = x23::detail::xdr_size_bounds<ConsensusValue>().max_;
  }
  size_t outbound_messages_size = sizeof(uint32_t);
  if constexpr (std::same_as<Payload, IndexerOutboxCommittedPayload>) {
    outbound_messages_size = x23::xdr_size(payload.outbound_messages);
  }
  auto response_size = indexer_event_pull_rpc_record_size_for_parts(
      consensus_value_size,
      EventPairCodec::encoded_size(payload.event_logs, payload.tx_bodies),
      outbound_messages_size);
  if (!response_size) {
    return std::unexpected(response_size.error());
  }
  auto file_size = indexer_outbox_file_size_for_payload(x23::xdr_size(payload));
  if (!file_size) {
    return std::unexpected(file_size.error());
  }
  return {};
}

IndexerOutboxStatus<void>
validate_candidate(const IndexerOutboxCandidatePayload &payload)
{
  if (payload.format_version != kIndexerOutboxFormatVersion) {
    return std::unexpected(
        std::format("unknown candidate outbox format version {}",
                    payload.format_version));
  }
  if (payload.block_height < 0) {
    return std::unexpected("candidate outbox height is negative");
  }
  if (auto sizes = validate_payload_sizes(payload); !sizes) {
    return sizes;
  }
  if (payload.event_logs.size() != payload.tx_bodies.size()) {
    return std::unexpected("event/body batch cardinalities differ");
  }
  return IndexerOutboxStatus<void>{};
}

IndexerOutboxStatus<void>
validate_committed_height(const ConsensusValue &value,
                          BlockHeight expected_height)
{
  const BlockHeight height = value.proposal_header.block_height;
  if (height < 0) {
    return std::unexpected("committed outbox height is negative");
  }
  if (height != expected_height) {
    return std::unexpected(
        "committed filename height differs from ConsensusValue");
  }
  return {};
}

// The full check, roots recomputed over the pairs included. This is what
// promotion runs before it publishes a record for a file no live block
// vouches for, and what a load runs once for a file first seen after a
// restart.
IndexerOutboxStatus<void>
validate_committed(const IndexerOutboxCommittedPayload &payload,
                   BlockHeight expected_height)
{
  if (auto height =
          validate_committed_height(payload.consensus_value, expected_height);
      !height) {
    return height;
  }
  if (auto sizes = validate_payload_sizes(payload); !sizes) {
    return sizes;
  }
  return validate_indexer_committed_payload(payload);
}

IndexerOutboxRecordHeader
make_header(const IndexerOutboxCandidatePayload &payload, size_t payload_size,
            SHA256Hash digest)
{
  IndexerOutboxRecordHeader header{
      .format_version = kIndexerOutboxEnvelopeFormatVersion,
      .block_height = payload.block_height,
      .protocol = version::kHogdProtocol(),
      .payload_byte_length = payload_size,
      .payload_digest = digest,
      .event_root = payload.event_root,
  };
  header.record_identity.kind(IndexerOutboxRecordKind::IndexerOutboxCandidate);
  header.record_identity.candidate_block_id() = payload.block_id;
  return header;
}

IndexerOutboxRecordHeader
make_header(const IndexerOutboxCommittedStoredPayload &payload,
            size_t payload_size, SHA256Hash digest)
{
  IndexerOutboxRecordHeader header{
      .format_version = kIndexerOutboxEnvelopeFormatVersion,
      .block_height = payload.consensus_value.proposal_header.block_height,
      .protocol = version::kHogdProtocol(),
      .payload_byte_length = payload_size,
      .payload_digest = digest,
      .consensus_hash = sha256(payload.consensus_value),
      .prev_hash = payload.consensus_value.prev_hash,
      .event_root = payload.consensus_value.proposal_header.events_hash,
  };
  header.record_identity.kind(IndexerOutboxRecordKind::IndexerOutboxCommitted);
  return header;
}

IndexerOutboxCommittedRecordInfo
committed_record_info_from_header(const IndexerOutboxRecordHeader &header)
{
  return {
      .block_height = header.block_height,
      .protocol = header.protocol,
      .payload_byte_length = header.payload_byte_length,
      .consensus_hash = header.consensus_hash,
      .prev_hash = header.prev_hash,
      .event_root = header.event_root,
  };
}

IndexerOutboxRecordHeader
make_header(const IndexerOutboxEpochOrigin &payload, size_t payload_size,
            SHA256Hash digest)
{
  IndexerOutboxRecordHeader header{
      .format_version = kIndexerOutboxEnvelopeFormatVersion,
      .epoch_sequence = payload.epoch_sequence,
      .block_height = payload.origin.first_height,
      .protocol = version::kHogdProtocol(),
      .payload_byte_length = payload_size,
      .payload_digest = digest,
      .prev_hash = payload.origin.first_prev_hash,
  };
  header.record_identity.kind(
      IndexerOutboxRecordKind::IndexerOutboxEpochOrigin);
  return header;
}

// The protocol commit is a fixed-width token, so every IndexerOutboxEpochOrigin
// field is fixed-width and its encoded payload size is a constant, independent
// of field values. Recovery uses this to reject any epoch origin whose declared
// payload is not exactly this size before hashing or materializing it.
uint64_t
epoch_origin_payload_byte_length()
{
  return x23::xdr_size(IndexerOutboxEpochOrigin{});
}

template<typename Payload>
IndexerOutboxStatus<x23::Buf>
encode_file(const Payload &payload)
{
  const size_t payload_size = x23::xdr_size(payload);
  if (auto size = indexer_outbox_file_size_for_payload(payload_size); !size) {
    return std::unexpected(size.error());
  }

  // Encode the payload straight into its final offset in the file buffer
  // rather than serializing it standalone and then appending it. A full
  // block's candidate payload carries every event log and every transaction
  // body, which runs to hundreds of megabytes; the append cost a second copy
  // of all of it and doubled peak memory, both on the close_block() critical
  // path.
  //
  // This works because the encoded header size does not depend on the payload:
  // payload_byte_length is a fixed-width hyper, payload_digest and the other
  // identity fields are fixed-width, and protocol is fixed for a given binary.
  // So we can lay the header down with a placeholder digest, append the
  // payload, and then rewrite the header in place once we can hash it. The
  // CHECK_EQ below pins that size invariance -- if a future header field makes
  // the encoding content-dependent this fails loudly instead of silently
  // writing a corrupt record.
  IndexerOutboxRecordHeader header =
      make_header(payload, payload_size, SHA256Hash{});
  x23::Buf header_bytes;
  auto status = x23::try_serialize_to(&header_bytes, header);
  CHECK(status.has_value());
  if (header_bytes.size() > kMaxIndexerOutboxHeaderBytes) {
    return std::unexpected("indexer outbox header exceeds bounded limit");
  }
  x23::Buf file_bytes;
  status = x23::try_serialize_to(&file_bytes,
                                 static_cast<uint32_t>(header_bytes.size()));
  CHECK(status.has_value());
  const size_t header_offset = file_bytes.size();
  file_bytes.append_range(header_bytes);
  const size_t payload_offset = file_bytes.size();
  file_bytes.reserve(payload_offset + payload_size);
  status = x23::try_serialize_to(&file_bytes, payload);
  CHECK(status.has_value());
  CHECK_EQ(file_bytes.size() - payload_offset, payload_size);

  // Only epoch-origin records carry a payload digest; candidate and committed
  // headers keep the zero digest laid down above.
  //
  // A committed record's integrity does not rest on a digest: its stored
  // payload is only {format_version, consensus_value}, checked against the
  // header's consensus_hash on load, and the event logs and transaction bodies
  // it references are reassembled from the content-addressed events file and
  // revalidated against both consensus roots. What a digest would uniquely
  // cover is the SignedTransaction signature wrapper -- deliberately outside
  // both roots, and any wrapper satisfying the auth claim is equally valid.
  if constexpr (std::same_as<Payload, IndexerOutboxEpochOrigin>) {
    header.payload_digest =
        sha256(x23::BufView(file_bytes.data() + payload_offset, payload_size));
    x23::Buf final_header_bytes;
    status = x23::try_serialize_to(&final_header_bytes, header);
    CHECK(status.has_value());
    CHECK_EQ(final_header_bytes.size(), header_bytes.size());
    std::ranges::copy(final_header_bytes, file_bytes.begin() + header_offset);
  }

  if (auto valid = validate_indexer_outbox_file_size(file_bytes.size());
      !valid) {
    return std::unexpected(valid.error());
  }
  return file_bytes;
}

template<typename Payload>
IndexerOutboxStatus<Payload>
decode_payload(std::span<const uint8_t> bytes, std::string_view kind)
{
  Payload payload;
  if (auto status = x23::try_deserialize(&payload, x23::BufView(bytes));
      !status) [[unlikely]] {
    return std::unexpected(std::format("malformed {} outbox payload XDR: {}",
                                       kind, status.error()));
  }
  if (x23::xdr_size(payload) != bytes.size()) {
    return std::unexpected(
        std::format("{} outbox payload has trailing bytes", kind));
  }
  return payload;
}

} // namespace

void
fail_next_indexer_outbox_operation_for_test(IndexerOutboxFaultPoint point)
{
  int expected = -1;
  CHECK(injected_fault.compare_exchange_strong(expected,
                                               static_cast<int>(point)));
}

IndexerOutboxStatus<size_t>
indexer_outbox_file_size_for_payload(size_t payload_size)
{
  if (payload_size > kMaxIndexerOutboxPayloadBytes) {
    return std::unexpected("indexer outbox payload exceeds durable limit");
  }
  IndexerOutboxRecordHeader header{};
  header.protocol = version::kHogdProtocol();
  const size_t header_size = x23::xdr_size(header);
  if (header_size > kMaxIndexerOutboxHeaderBytes) {
    return std::unexpected("indexer outbox header exceeds bounded limit");
  }
  auto size = checked_add(4, header_size);
  size = size.and_then(
      [&](size_t value) { return checked_add(value, payload_size); });
  if (!size || *size > kMaxIndexerOutboxFileBytes) {
    return std::unexpected("indexer outbox file exceeds size limit");
  }
  return *size;
}

IndexerOutboxStatus<void>
validate_indexer_outbox_file_size(size_t file_size)
{
  if (file_size > kMaxIndexerOutboxFileBytes) {
    return std::unexpected("indexer outbox file exceeds size limit");
  }
  return {};
}

IndexerOutboxStatus<size_t>
indexer_event_pull_rpc_record_size_for_parts(size_t consensus_value_xdr_size,
                                             size_t events_file_size,
                                             size_t outbound_messages_xdr_size)
{
  x23::rpc_msg reply{};
  x23::msg_set_reply_stat(&reply, x23::accept_stat::SUCCESS);
  IndexerOutboxOrigin origin{.protocol = version::kHogdProtocol()};
  // Record marker + successful RPC reply + pull-result discriminant + origin.
  // The events file is an opaque, so its length precedes it.
  auto size = checked_add(kIndexerRpcRecordMarkerBytes, x23::xdr_size(reply));
  size = size.and_then([&](size_t value) { return checked_add(value, 4); });
  size = size.and_then(
      [&](size_t value) { return checked_add(value, x23::xdr_size(origin)); });
  size = size.and_then([&](size_t value) { return checked_add(value, 4); });
  size = size.and_then([&](size_t value) {
    return checked_add(value, consensus_value_xdr_size);
  });
  size = size.and_then([&](size_t value) { return checked_add(value, 4); });
  size = size.and_then(
      [&](size_t value) { return checked_add(value, events_file_size); });
  size = size.and_then([&](size_t value) {
    return checked_add(value, outbound_messages_xdr_size);
  });
  size = size.and_then([&](size_t value) {
    return checked_add(value, x23::xdr_size(IndexerCommittedBlockIdentity{}));
  });
  if (!size || *size > kMaxIndexerEventPullRpcRecordBytes) {
    return std::unexpected(
        "EventIndexer1 pull reply record exceeds x23 31-bit limit");
  }
  return *size;
}

IndexerOutboxStatus<IndexerOutboxStore>
IndexerOutboxStore::open(std::string_view directory)
{
  const std::string path(directory);
  const int fd =
      ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    return std::unexpected(
        system_error("open existing indexer outbox directory", errno));
  }
  UniqueFd directory_fd(fd);
  return finish_opening(std::move(directory_fd));
}

IndexerOutboxStatus<IndexerOutboxStore>
IndexerOutboxStore::open_or_create_in(std::string_view parent_directory)
{
  const std::string parent_path(parent_directory);
  const int parent_fd = ::open(parent_path.c_str(),
                               O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (parent_fd < 0) {
    return std::unexpected(
        system_error("open indexer outbox parent directory", errno));
  }
  UniqueFd parent(parent_fd);

  const std::string directory_name(kOutboxDirectory);
  if (mkdirat(parent.get(), directory_name.c_str(), 0700) != 0 &&
      errno != EEXIST) {
    return std::unexpected(
        system_error("create indexer outbox directory", errno));
  }
  if (consume_fault(IndexerOutboxFaultPoint::kFsyncParentDirectory)) {
    return std::unexpected("injected fsync indexer outbox parent directory");
  }
  if (fsync(parent.get()) != 0) {
    return std::unexpected(
        system_error("fsync indexer outbox parent directory", errno));
  }

  const int directory_fd =
      openat(parent.get(), directory_name.c_str(),
             O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (directory_fd < 0) {
    return std::unexpected(
        system_error("open indexer outbox directory", errno));
  }
  return finish_opening(UniqueFd(directory_fd));
}

IndexerOutboxStatus<IndexerOutboxStore>
IndexerOutboxStore::finish_opening(UniqueFd directory_fd)
{
  struct stat stat_buf{};
  if (fstat(directory_fd.get(), &stat_buf) != 0) {
    return std::unexpected(
        system_error("stat indexer outbox directory", errno));
  }
  if (!S_ISDIR(stat_buf.st_mode)) {
    return std::unexpected("indexer outbox path is not a directory");
  }
  if ((stat_buf.st_mode & 07777) == 02700) {
    if (fchmod(directory_fd.get(), 0700) != 0) {
      return std::unexpected(
          system_error("clear inherited setgid on indexer outbox directory",
                       errno));
    }
    stat_buf.st_mode &= ~S_ISGID;
  }
  if ((stat_buf.st_mode & 07777) != 0700) {
    return std::unexpected("indexer outbox directory permissions are not 0700");
  }
  if (flock(directory_fd.get(), LOCK_EX | LOCK_NB) != 0) {
    const int error = errno;
    if (error == EWOULDBLOCK || error == EAGAIN) {
      return std::unexpected("indexer outbox directory is already locked");
    }
    return std::unexpected(
        system_error("lock indexer outbox directory", error));
  }

  // The store lives at <events directory>/indexer-outbox, and committed
  // records reference <event_root>.events files in that parent directory.
  const int events_fd =
      openat(directory_fd.get(), "..", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  if (events_fd < 0) {
    return std::unexpected(
        system_error("open events directory above indexer outbox", errno));
  }

  IndexerOutboxStore store(std::move(directory_fd), UniqueFd(events_fd));
  if (auto cleaned = store.cleanup_stale_temp_files(); !cleaned) {
    return std::unexpected(cleaned.error());
  }
  if (auto settled = store.settle_committed_tail(); !settled) {
    return std::unexpected(settled.error());
  }
  return store;
}

std::string
IndexerOutboxStore::candidate_filename(BlockID block_id)
{
  return std::format("{}{:020}{}", kCandidatePrefix, block_id, kOutboxSuffix);
}

std::string
IndexerOutboxStore::committed_filename(BlockHeight block_height)
{
  return std::format("{}{:020}{}", kCommittedPrefix, block_height,
                     kOutboxSuffix);
}

std::string
IndexerOutboxStore::epoch_origin_filename(const ProtocolCommit &protocol)
{
  std::string identity(protocol_text(protocol));
  for (char &c : identity) {
    const bool alphanumeric = (c >= 'a' && c <= 'z') ||
                              (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    if (!alphanumeric) {
      c = '_';
    }
  }
  return std::format("{}{}{}", kEpochOriginPrefix, identity, kOutboxSuffix);
}

std::string
IndexerOutboxStore::current_epoch_origin_filename()
{
  return epoch_origin_filename(version::kHogdProtocol());
}

IndexerOutboxStatus<void>
IndexerOutboxStore::publish_candidate(
    const IndexerOutboxCandidatePayload &payload) const
{
  if (auto valid = validate_candidate(payload); !valid) {
    return valid;
  }
  auto bytes = encode_file(payload);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  return publish_bytes(candidate_filename(payload.block_id),
                       std::as_bytes(std::span(*bytes)), Durability::kSynced);
}

IndexerOutboxStatus<void>
IndexerOutboxStore::publish_candidate_encoded(
    BlockID block_id, BlockHeight block_height, SHA256Hash event_root,
    uint32_t pair_count, std::span<const x23::Buf> event_bufs,
    std::span<const x23::Buf> body_bufs) const
{
  // Publishes byte-for-byte the record publish_candidate() would write for the
  // equivalent structured payload. The difference is only in how it gets there:
  // the element bytes were already encoded on the ingest path, so nothing here
  // re-serializes them, and the scatter-list publish means nothing concatenates
  // them either. For a full block that is the difference between touching every
  // event log and transaction body again at close and not touching them at all.
  //
  // The payload's fixed prefix comes from encoding the same struct with empty
  // vectors. XDR lays a variable-length vector down as a u32 count followed by
  // its elements, and event_logs/tx_bodies are the struct's last two fields, so
  // that encoding is exactly [prefix][0u32][0u32]. Dropping those two counts
  // and emitting the real ones keeps this tied to the generated XDR rather than
  // to a hand-rolled field layout.
  IndexerOutboxCandidatePayload shape{
      .format_version = kIndexerOutboxFormatVersion,
      .block_id = block_id,
      .block_height = block_height,
      .event_root = event_root,
  };
  x23::Buf head;
  auto status = x23::try_serialize_to(&head, shape);
  CHECK(status.has_value());
  CHECK_GE(head.size(), 2 * sizeof(uint32_t));
  head.resize(head.size() - (2 * sizeof(uint32_t)));

  size_t event_bytes = 0;
  for (const x23::Buf &buf : event_bufs) {
    event_bytes += buf.size();
  }
  size_t body_bytes = 0;
  for (const x23::Buf &buf : body_bufs) {
    body_bytes += buf.size();
  }

  // The checks validate_candidate() would have run. Batch cardinalities cannot
  // differ here: both vectors are emitted with the same count by construction.
  if (block_height < 0) {
    return std::unexpected("candidate outbox height is negative");
  }
  auto response_size = indexer_event_pull_rpc_record_size_for_parts(
      x23::detail::xdr_size_bounds<ConsensusValue>().max_,
      event_bytes + body_bytes, sizeof(uint32_t));
  if (!response_size) {
    return std::unexpected(response_size.error());
  }

  // [prefix][event count][event elements][body count][body elements]
  status = x23::try_serialize_to(&head, pair_count);
  CHECK(status.has_value());
  x23::Buf body_count;
  status = x23::try_serialize_to(&body_count, pair_count);
  CHECK(status.has_value());
  const size_t payload_size =
      head.size() + event_bytes + body_count.size() + body_bytes;
  if (auto size = indexer_outbox_file_size_for_payload(payload_size); !size) {
    return std::unexpected(size.error());
  }

  std::vector<std::span<const std::byte>> payload_pieces;
  payload_pieces.reserve(2 + event_bufs.size() + body_bufs.size());
  payload_pieces.push_back(std::as_bytes(std::span(head)));
  for (const x23::Buf &buf : event_bufs) {
    payload_pieces.push_back(std::as_bytes(std::span(buf)));
  }
  payload_pieces.push_back(std::as_bytes(std::span(body_count)));
  for (const x23::Buf &buf : body_bufs) {
    payload_pieces.push_back(std::as_bytes(std::span(buf)));
  }

  // No payload digest for candidates -- see encode_file. This is what keeps
  // close off a full memory-bandwidth pass over the block.
  //
  // make_header reads only the scalar identity fields, so the empty-vector
  // shape yields the same header the structured path would produce.
  IndexerOutboxRecordHeader header =
      make_header(shape, payload_size, SHA256Hash{});
  x23::Buf header_bytes;
  status = x23::try_serialize_to(&header_bytes, header);
  CHECK(status.has_value());
  if (header_bytes.size() > kMaxIndexerOutboxHeaderBytes) {
    return std::unexpected("indexer outbox header exceeds bounded limit");
  }
  x23::Buf length_prefix;
  status = x23::try_serialize_to(&length_prefix,
                                 static_cast<uint32_t>(header_bytes.size()));
  CHECK(status.has_value());

  std::vector<std::span<const std::byte>> file_pieces;
  file_pieces.reserve(2 + payload_pieces.size());
  file_pieces.push_back(std::as_bytes(std::span(length_prefix)));
  file_pieces.push_back(std::as_bytes(std::span(header_bytes)));
  file_pieces.insert(file_pieces.end(), payload_pieces.begin(),
                     payload_pieces.end());

  return publish_bytes(candidate_filename(block_id), file_pieces,
                       Durability::kSynced);
}

IndexerOutboxStatus<IndexerOutboxCandidatePayload>
IndexerOutboxStore::load_candidate(BlockID block_id) const
{
  const std::string filename = candidate_filename(block_id);
  auto header = load_header(filename);
  if (!header) {
    return std::unexpected(header.error());
  }
  if (header->record_identity.kind() !=
          IndexerOutboxRecordKind::IndexerOutboxCandidate ||
      header->record_identity.candidate_block_id() != block_id) {
    return std::unexpected("candidate outbox header identity mismatch");
  }
  if (header->protocol != version::kHogdProtocol()) {
    return std::unexpected("outbox protocol does not match this binary");
  }
  auto bytes = load_payload(filename, *header);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  auto payload =
      decode_payload<IndexerOutboxCandidatePayload>(*bytes, "candidate");
  if (!payload) {
    return payload;
  }
  if (payload->block_id != header->record_identity.candidate_block_id() ||
      payload->block_height != header->block_height ||
      payload->event_root != header->event_root) {
    return std::unexpected("candidate outbox header/payload metadata mismatch");
  }
  if (auto valid = validate_candidate(*payload); !valid) {
    return std::unexpected(valid.error());
  }
  return payload;
}

IndexerOutboxStatus<bool>
IndexerOutboxStore::has_candidate(BlockID block_id) const
{
  return has_regular_file(candidate_filename(block_id));
}

IndexerOutboxStatus<std::vector<IndexerOutboxCandidateRecordInfo>>
IndexerOutboxStore::enumerate_candidate_records_raw() const
{
  auto names = list_names(directory_fd_);
  if (!names) {
    return std::unexpected(names.error());
  }
  std::vector<IndexerOutboxCandidateRecordInfo> records;
  for (const auto &name : *names) {
    auto block_id = parse_filename_identity<BlockID>(name, kCandidatePrefix);
    if (!block_id) {
      continue;
    }
    auto header = load_header(name);
    if (!header) {
      return std::unexpected(header.error());
    }
    if (header->record_identity.kind() !=
            IndexerOutboxRecordKind::IndexerOutboxCandidate ||
        header->record_identity.candidate_block_id() != *block_id) {
      return std::unexpected("candidate outbox filename/header mismatch");
    }
    // Candidates carry no digest, so enumeration no longer streams and hashes
    // every candidate file. This ran from find_canonical_candidate() and
    // remove_resolved_candidates(), putting a full-payload hash per retained
    // candidate on the commit path.
    records.push_back({.block_id = header->record_identity.candidate_block_id(),
                       .block_height = header->block_height,
                       .protocol = header->protocol,
                       .payload_byte_length = header->payload_byte_length,
                       .payload_digest = header->payload_digest,
                       .event_root = header->event_root});
  }
  std::ranges::sort(records, [](const auto &lhs, const auto &rhs) {
    return lhs.block_id < rhs.block_id;
  });
  return records;
}

IndexerOutboxStatus<void>
IndexerOutboxStore::remove_candidate(BlockID block_id) const
{
  const std::string filename = candidate_filename(block_id);
  if (unlinkat(directory_fd_.get(), filename.c_str(), 0) != 0) {
    if (errno == ENOENT) {
      return {};
    }
    return std::unexpected(
        system_error("remove candidate indexer outbox file", errno));
  }
  if (fsync(directory_fd_.get()) != 0) {
    return std::unexpected(
        system_error("fsync indexer outbox directory after candidate removal",
                     errno));
  }
  return {};
}

x23::Async<IndexerOutboxStatus<void>>
IndexerOutboxStore::publish_committed(
    const IndexerOutboxCommittedPayload &payload) const
{
  const BlockHeight height =
      payload.consensus_value.proposal_header.block_height;
  if (auto valid = validate_committed(payload, height); !valid) {
    co_return valid;
  }
  const IndexerOutboxCommittedStoredPayload stored{
      .format_version = payload.format_version,
      .consensus_value = payload.consensus_value,
  };
  co_return co_await publish_committed_stored(stored, &payload);
}

x23::Async<IndexerOutboxStatus<void>>
IndexerOutboxStore::publish_committed_reference(
    const IndexerOutboxCommittedStoredPayload &stored) const
{
  if (stored.consensus_value.proposal_header.block_height < 0) {
    co_return std::unexpected("committed outbox height is negative");
  }
  co_return co_await publish_committed_stored(stored, nullptr);
}

x23::Async<IndexerOutboxStatus<void>>
IndexerOutboxStore::publish_committed_stored(
    const IndexerOutboxCommittedStoredPayload &stored,
    const IndexerOutboxCommittedPayload *payload_for_ensure) const
{
  const BlockHeight height =
      stored.consensus_value.proposal_header.block_height;
  // Pull-RPC record size for the histogram. The full-payload path can compute
  // it before the publication lock. The reference path learns the events-file
  // size under that lock and fills this in there.
  std::optional<size_t> pull_record_bytes;
  if (payload_for_ensure) {
    auto response_size = indexer_event_pull_rpc_record_size_for_parts(
        x23::xdr_size(stored.consensus_value),
        EventPairCodec::encoded_size(payload_for_ensure->event_logs,
                                     payload_for_ensure->tx_bodies),
        x23::xdr_size(payload_for_ensure->outbound_messages));
    if (!response_size) {
      co_return std::unexpected(response_size.error());
    }
    pull_record_bytes = *response_size;
  }
  auto bytes = encode_file(stored);
  if (!bytes) {
    co_return std::unexpected(bytes.error());
  }

  x23::CoroGuard publication_guard;
  co_await publication_guard(*committed_publication_lock_);
  // The record stores only {format_version, consensus_value}; the event logs
  // and transaction bodies live once, in the content-addressed events file the
  // header's event_root names. It is durable before the record that references
  // it is published, and under the publication lock so concurrent publishes of
  // one root cannot interleave writes to its temp file.
  if (payload_for_ensure != nullptr) {
    // The caller holds the full payload (restart promotion, synthetic
    // publishers): a missing file is written from it, first writer wins.
    if (auto ensured = ensure_events_file(*payload_for_ensure); !ensured) {
      co_return ensured;
    }
    x23::Buf outbound_bytes;
    auto status = x23::try_serialize_to(&outbound_bytes,
                                        payload_for_ensure->outbound_messages);
    CHECK(status.has_value());
    if (auto ensured =
            publish_payload_file(outbound_file_basename(
                                     payload_for_ensure->consensus_value
                                         .proposal_header.events_hash),
                                 outbound_bytes);
        !ensured) {
      co_return ensured;
    }
  }
  else {
    // Reference publication: the live commit path, whose block streamed and
    // fsynced the file at close. It must exist -- a record must never
    // reference a payload that is not durable -- and it must fit the pull
    // RPC's replay record, so an unservable block fails at commit rather than
    // at first pull.
    auto file_size = probe_events_file_size(
        stored.consensus_value.proposal_header.events_hash);
    if (!file_size) {
      co_return std::unexpected(file_size.error());
    }
    // The outbound file is the whole encoded batch, its count included.
    auto outbound_size = probe_outbound_file_size(
        stored.consensus_value.proposal_header.events_hash);
    if (!outbound_size) {
      co_return std::unexpected(outbound_size.error());
    }
    auto rpc_size = indexer_event_pull_rpc_record_size_for_parts(
        x23::xdr_size(stored.consensus_value), static_cast<size_t>(*file_size),
        static_cast<size_t>(*outbound_size));
    if (!rpc_size) {
      co_return std::unexpected(rpc_size.error());
    }
    pull_record_bytes = *rpc_size;
  }
  // Either way the file's roots are established: the live block computed
  // the event root over the pairs it streamed, and promotion validated the
  // full payload before calling here. Loads of this file skip the
  // recomputation for the life of this process.
  established_event_roots_.insert(
      stored.consensus_value.proposal_header.events_hash);
  auto exists = has_committed(height);
  if (!exists) {
    co_return std::unexpected(exists.error());
  }
  if (*exists) {
    // publish_bytes accepts only a byte-identical existing file. This check
    // intentionally precedes latest-height validation so an exact retry of an
    // older committed height remains idempotent.
    auto published =
        publish_bytes(committed_filename(height),
                      std::as_bytes(std::span(*bytes)), Durability::kSynced);
    if (!published) {
      co_return fail_committed_publication_unlocked(
          std::move(published.error()));
    }
    // A prior attempt may have linked this exact record and then failed a
    // close/unlink/directory-fsync step. Rebuild once so this retry repairs the
    // append tip; an older duplicate is observed but cannot regress it.
    if (auto initialized = initialize_committed_append_cache_unlocked();
        !initialized) {
      committed_append_cache_.reset();
      co_return initialized;
    }
    co_return IndexerOutboxStatus<void>{};
  }

  if (auto initialized = initialize_committed_append_cache_unlocked();
      !initialized) {
    co_return initialized;
  }
  if (!committed_append_cache_) {
    co_return std::unexpected("committed append cache was not initialized");
  }
  CommittedAppendCache &cache = committed_append_cache_.value();
  const ProtocolCommit current_protocol = version::kHogdProtocol();
  const bool current_epoch_started =
      cache.latest && cache.latest->protocol == current_protocol;
  if (!current_epoch_started) {
    if (cache.current_origin) {
      if (height != cache.current_origin->origin.first_height ||
          stored.consensus_value.prev_hash !=
              cache.current_origin->origin.first_prev_hash) {
        co_return std::unexpected(
            "first committed record does not match current outbox epoch "
            "origin");
      }
      if (cache.latest && (cache.latest->block_height == INT64_MAX ||
                           cache.current_origin->origin.first_height !=
                               cache.latest->block_height + 1 ||
                           cache.current_origin->origin.first_prev_hash !=
                               cache.latest->consensus_hash)) {
        co_return std::unexpected(
            "current outbox epoch origin does not continue archival records");
      }
      if (!cache.latest && cache.canonical_boundary &&
          (cache.current_origin->origin.first_height !=
               cache.canonical_boundary->height ||
           cache.current_origin->origin.first_prev_hash !=
               cache.canonical_boundary->consensus_hash)) {
        co_return std::unexpected(
            "current outbox epoch origin does not continue canonical boundary");
      }
    }
    else {
      co_return std::unexpected(
          "current outbox epoch origin must be established before committed "
          "publication");
    }
  }
  else {
    if (!cache.current_origin) {
      co_return std::unexpected(
          "committed current outbox records have no epoch origin");
    }
    if (cache.latest->block_height == INT64_MAX ||
        height != cache.latest->block_height + 1) {
      co_return std::unexpected(
          "new committed outbox height is not the next canonical height");
    }
    if (stored.consensus_value.prev_hash != cache.latest->consensus_hash) {
      co_return std::unexpected(
          "new committed outbox record does not link to previous consensus "
          "value");
    }
  }

  // The one publication that is deferred: a new record at the append tip from
  // the live commit path, whose caller owes the sync. The idempotent-retry
  // publication above stays synced.
  auto published =
      publish_bytes(committed_filename(height),
                    std::as_bytes(std::span(*bytes)),
                    payload_for_ensure != nullptr ? Durability::kSynced
                                                  : Durability::kDeferred);
  if (!published) {
    co_return fail_committed_publication_unlocked(std::move(published.error()));
  }
  auto header = load_header(committed_filename(height));
  if (!header) {
    co_return fail_committed_publication_unlocked(std::format(
        "committed record published but append cache update failed: {}",
        header.error()));
  }
  cache.latest = committed_record_info_from_header(*header);
  if (header->block_height == INT64_MAX) {
    cache.canonical_boundary.reset();
  }
  else {
    cache.canonical_boundary = IndexerOutboxCanonicalBoundary{
        .height = header->block_height + 1,
        .consensus_hash = header->consensus_hash,
    };
  }
  // INT64_MAX is the canonical-boundary sentinel, not a block the firehose
  // serves. Idempotent retries return above and do not reach here.
  if (pull_record_bytes && height != std::numeric_limits<BlockHeight>::max()) {
    record_new_event_block(height, *pull_record_bytes);
  }
  co_return IndexerOutboxStatus<void>{};
}

x23::Async<IndexerOutboxStatus<IndexerOutboxCommittedPayload>>
IndexerOutboxStore::load_committed(BlockHeight block_height) const
{
  auto record =
      co_await load_committed_record(block_height, version::kHogdProtocol());
  if (!record) {
    co_return std::unexpected(record.error());
  }
  co_return decode_committed_payload(*record);
}

x23::Async<IndexerOutboxStatus<IndexerOutboxLoadedCommittedRecord>>
IndexerOutboxStore::load_committed_record(
    BlockHeight block_height, const ProtocolCommit &expected_protocol) const
{
  if (block_height < 0) {
    co_return std::unexpected("committed outbox height is negative");
  }
  const std::string filename = committed_filename(block_height);
  auto header = load_header(filename);
  if (!header) {
    co_return std::unexpected(header.error());
  }
  if (header->protocol != expected_protocol) {
    co_return std::unexpected("outbox protocol does not match expected epoch");
  }
  if (header->record_identity.kind() !=
          IndexerOutboxRecordKind::IndexerOutboxCommitted ||
      header->block_height != block_height) {
    co_return std::unexpected("committed outbox header identity mismatch");
  }
  auto bytes = load_payload(filename, *header);
  if (!bytes) {
    co_return std::unexpected(bytes.error());
  }
  auto record = read_committed_record_files(*header, *bytes);
  if (!record) {
    co_return std::unexpected(record.error());
  }
  const ConsensusValue &consensus_value = record->stored.consensus_value;
  if (auto height = validate_committed_height(consensus_value, block_height);
      !height) {
    co_return std::unexpected(height.error());
  }
  if (auto rpc_size = indexer_event_pull_rpc_record_size_for_parts(
          x23::xdr_size(consensus_value), record->events_file.size(),
          x23::xdr_size(record->outbound_messages));
      !rpc_size) {
    co_return std::unexpected(rpc_size.error());
  }
  // The roots are recomputed over the pairs only for a file this process has
  // not established: one it neither streamed nor promoted, seen for the first
  // time since it started. That is the restart case, where damage at rest is
  // caught fail-closed, once. No other load decodes the pairs.
  const SHA256Hash event_root = consensus_value.proposal_header.events_hash;
  bool established = false;
  {
    x23::CoroGuard publication_guard;
    co_await publication_guard(*committed_publication_lock_);
    established = established_event_roots_.contains(event_root);
  }
  if (!established) {
    auto payload = decode_committed_payload(*record);
    if (!payload) {
      co_return std::unexpected(payload.error());
    }
    if (auto valid = validate_indexer_committed_payload(*payload); !valid) {
      co_return std::unexpected(valid.error());
    }
    x23::CoroGuard publication_guard;
    co_await publication_guard(*committed_publication_lock_);
    established_event_roots_.insert(event_root);
  }
  if (sha256(consensus_value) != header->consensus_hash ||
      consensus_value.prev_hash != header->prev_hash ||
      consensus_value.proposal_header.events_hash != header->event_root) {
    co_return std::unexpected(
        "committed outbox header/payload metadata mismatch");
  }
  co_return std::move(*record);
}

x23::Async<IndexerOutboxStatus<std::optional<IndexerOutboxCommittedRecordInfo>>>
IndexerOutboxStore::lookup_validated_committed_record(
    BlockHeight block_height) const
{
  if (block_height < 0) {
    co_return std::unexpected("committed outbox height is negative");
  }

  std::optional<IndexerOutboxCommittedRecordInfo> latest;
  {
    x23::CoroGuard publication_guard;
    co_await publication_guard(*committed_publication_lock_);
    if (!committed_append_cache_) {
      co_return std::unexpected(
          "committed outbox history has not been validated");
    }
    latest = committed_append_cache_->latest;
  }
  if (!latest || block_height > latest->block_height) {
    co_return std::optional<IndexerOutboxCommittedRecordInfo>{};
  }
  if (block_height == latest->block_height) {
    co_return latest;
  }

  auto exists = has_committed(block_height);
  if (!exists) {
    co_return std::unexpected(exists.error());
  }
  if (!*exists) {
    co_return std::optional<IndexerOutboxCommittedRecordInfo>{};
  }
  auto record = load_committed_record_info_header(block_height);
  if (!record) {
    co_return std::unexpected(record.error());
  }
  co_return std::optional<IndexerOutboxCommittedRecordInfo>(std::move(*record));
}

IndexerOutboxStatus<std::optional<IndexerOutboxEpochOrigin>>
IndexerOutboxStore::load_current_epoch_origin() const
{
  auto exists = has_regular_file(current_epoch_origin_filename());
  if (!exists) {
    return std::unexpected(exists.error());
  }
  if (!*exists) {
    return std::optional<IndexerOutboxEpochOrigin>{};
  }
  const std::string filename = current_epoch_origin_filename();
  auto header = load_header(filename);
  if (!header) {
    return std::unexpected(header.error());
  }
  if (header->record_identity.kind() !=
          IndexerOutboxRecordKind::IndexerOutboxEpochOrigin ||
      header->protocol != version::kHogdProtocol()) {
    return std::unexpected("invalid current indexer outbox epoch header");
  }
  auto bytes = load_payload(filename, *header);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  auto origin =
      decode_payload<IndexerOutboxEpochOrigin>(*bytes, "epoch origin");
  if (!origin) {
    return std::unexpected(origin.error());
  }
  if (origin->format_version != kIndexerOutboxEnvelopeFormatVersion ||
      origin->epoch_sequence != header->epoch_sequence ||
      origin->origin.epoch_sequence != header->epoch_sequence ||
      origin->origin.protocol != version::kHogdProtocol() ||
      origin->origin.first_height < 0) {
    return std::unexpected("invalid current indexer outbox epoch origin");
  }
  if (origin->origin.first_height != header->block_height ||
      origin->origin.first_prev_hash != header->prev_hash) {
    return std::unexpected("epoch origin header/payload metadata mismatch");
  }
  return std::optional<IndexerOutboxEpochOrigin>(std::move(*origin));
}

x23::Async<IndexerOutboxStatus<void>>
IndexerOutboxStore::initialize_current_epoch_origin(
    BlockHeight first_height, ConsensusValueHash first_prev_hash) const
{
  x23::CoroGuard publication_guard;
  co_await publication_guard(*committed_publication_lock_);
  co_return initialize_current_epoch_origin_unlocked(first_height,
                                                     std::move(
                                                         first_prev_hash));
}

IndexerOutboxStatus<void>
IndexerOutboxStore::initialize_current_epoch_origin_unlocked(
    BlockHeight first_height, ConsensusValueHash first_prev_hash) const
{
  if (first_height < 0) {
    return std::unexpected("indexer outbox epoch origin height is negative");
  }
  auto existing = load_current_epoch_origin();
  if (!existing) {
    return std::unexpected(existing.error());
  }
  if (*existing) {
    if ((*existing)->origin.first_height != first_height ||
        (*existing)->origin.first_prev_hash != first_prev_hash) {
      return std::unexpected("conflicting current indexer outbox epoch origin");
    }
    if (consume_fault(IndexerOutboxFaultPoint::kFsyncPublishedDirectory)) {
      return std::unexpected("injected fsync indexer outbox directory");
    }
    if (fsync(directory_fd_.get()) != 0) {
      return std::unexpected(
          system_error("fsync indexer outbox directory", errno));
    }
    return IndexerOutboxStatus<void>{};
  }
  if (auto initialized = initialize_committed_append_cache_unlocked();
      !initialized) {
    return initialized;
  }
  auto origins = enumerate_epoch_origins_raw();
  if (!origins) {
    return std::unexpected(origins.error());
  }
  if (!committed_append_cache_) {
    return std::unexpected("committed append cache was not initialized");
  }
  const CommittedAppendCache &cache = committed_append_cache_.value();
  if (cache.canonical_boundary &&
      (first_height != cache.canonical_boundary->height ||
       first_prev_hash != cache.canonical_boundary->consensus_hash)) {
    return std::unexpected(
        "current indexer outbox epoch origin does not match canonical "
        "boundary");
  }
  if (!cache.canonical_boundary && (cache.latest || !origins->empty())) {
    return std::unexpected("indexer outbox canonical boundary is exhausted");
  }
  uint64_t epoch_sequence = 0;
  if (!origins->empty()) {
    if (origins->back().epoch_sequence == UINT64_MAX) {
      return std::unexpected("indexer outbox epoch sequence is exhausted");
    }
    epoch_sequence = origins->back().epoch_sequence + 1;
  }
  IndexerOutboxEpochOrigin origin{
      .format_version = kIndexerOutboxEnvelopeFormatVersion,
      .epoch_sequence = epoch_sequence,
      .origin =
          IndexerOutboxOrigin{
              .protocol = version::kHogdProtocol(),
              .epoch_sequence = epoch_sequence,
              .first_height = first_height,
              .first_prev_hash = std::move(first_prev_hash),
          },
  };
  auto bytes = encode_file(origin);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  auto published =
      publish_bytes(current_epoch_origin_filename(),
                    std::as_bytes(std::span(*bytes)), Durability::kSynced);
  if (!published) {
    committed_append_cache_.reset();
  }
  if (published && committed_append_cache_) {
    committed_append_cache_->current_origin = origin;
  }
  return published;
}

x23::Async<IndexerOutboxStatus<IndexerOutboxValidatedHistory>>
IndexerOutboxStore::validate_and_cache_committed_history_snapshot(
    std::optional<BlockHeight> max_height) const
{
  x23::CoroGuard publication_guard;
  co_await publication_guard(*committed_publication_lock_);
  auto history = validate_committed_history_unlocked(max_height);
  if (!history) {
    co_return std::unexpected(history.error());
  }
  committed_append_cache_ = CommittedAppendCache{
      .latest = history->latest,
      .current_origin = history->current_origin,
      .canonical_boundary = history->canonical_boundary,
  };
  co_return std::move(history);
}

IndexerOutboxStatus<IndexerOutboxValidatedHistory>
IndexerOutboxStore::validate_committed_history_unlocked(
    std::optional<BlockHeight> max_height) const
{
  ++committed_history_scan_count_;
  auto records = enumerate_committed_records_raw();
  if (!records) {
    return std::unexpected(records.error());
  }
  auto origins = enumerate_epoch_origins_raw();
  if (!origins) {
    return std::unexpected(origins.error());
  }
  auto current_origin = load_current_epoch_origin();
  if (!current_origin) {
    return std::unexpected(current_origin.error());
  }

  const ProtocolCommit current_protocol = version::kHogdProtocol();
  std::set<ProtocolCommit> seen_protocols;
  std::optional<size_t> current_origin_index;
  for (size_t i = 0; i < origins->size(); ++i) {
    const auto &origin = (*origins)[i];
    if (origin.epoch_sequence != i) {
      return std::unexpected("indexer outbox epoch sequence is discontinuous");
    }
    if (!seen_protocols.insert(origin.protocol).second) {
      return std::unexpected("duplicate indexer outbox epoch origin");
    }
    if (origin.protocol == current_protocol) {
      current_origin_index = i;
    }
  }
  if (current_origin_index && *current_origin_index + 1 != origins->size()) {
    return std::unexpected("archival outbox epoch appears after current epoch");
  }
  if (current_origin->has_value() != current_origin_index.has_value()) {
    return std::unexpected(
        "current indexer outbox epoch origin metadata is inconsistent");
  }
  if (*current_origin) {
    const auto &info = (*origins)[*current_origin_index];
    if ((*current_origin)->epoch_sequence != info.epoch_sequence ||
        (*current_origin)->origin.first_height != info.first_height ||
        (*current_origin)->origin.first_prev_hash != info.first_prev_hash) {
      return std::unexpected(
          "current indexer outbox epoch origin payload does not match header");
    }
  }

  size_t record_index = 0;
  std::optional<IndexerOutboxCommittedRecordInfo> previous;
  std::optional<IndexerOutboxCanonicalBoundary> canonical_boundary;
  bool boundary_exhausted = false;
  for (const auto &origin : *origins) {
    if (boundary_exhausted) {
      return std::unexpected(
          "indexer outbox epoch origin follows exhausted canonical tail");
    }
    if (canonical_boundary &&
        (origin.first_height != canonical_boundary->height ||
         origin.first_prev_hash != canonical_boundary->consensus_hash)) {
      return std::unexpected(
          "indexer outbox epoch origin does not continue canonical tail");
    }
    if (!canonical_boundary) {
      canonical_boundary = IndexerOutboxCanonicalBoundary{
          .height = origin.first_height,
          .consensus_hash = origin.first_prev_hash,
      };
    }

    bool first_record = true;
    while (record_index < records->size() &&
           (*records)[record_index].protocol == origin.protocol) {
      const auto &record = (*records)[record_index];
      if (max_height && record.block_height > *max_height) {
        return std::unexpected(std::format(
            "committed indexer outbox record at height {} exceeds canonical "
            "height {}",
            record.block_height, *max_height));
      }
      if ((first_record && (record.block_height != origin.first_height ||
                            record.prev_hash != origin.first_prev_hash)) ||
          (!first_record &&
           (previous->block_height == INT64_MAX ||
            record.block_height != previous->block_height + 1 ||
            record.prev_hash != previous->consensus_hash))) {
        return std::unexpected("committed outbox chain is discontinuous");
      }
      if (record.protocol == current_protocol) {
        // Continuity was established from the headers above. The record's own
        // stored payload is decoded and cross-checked (it is a few hundred
        // bytes), and the referenced events file is probed for existence and
        // replay size -- but its pairs are not read back here. They are
        // validated fail-closed wherever they are loaded, so restart-to-ready
        // scales with record count, not retained transaction bytes.
        if (auto valid = validate_committed_record_reference(record); !valid) {
          return std::unexpected(
              std::format("invalid current committed outbox record at {}: {}",
                          record.block_height, valid.error()));
        }
      }
      previous = record;
      if (record.block_height == INT64_MAX) {
        canonical_boundary.reset();
        boundary_exhausted = true;
      }
      else {
        canonical_boundary = IndexerOutboxCanonicalBoundary{
            .height = record.block_height + 1,
            .consensus_hash = record.consensus_hash,
        };
      }
      first_record = false;
      ++record_index;
    }
  }
  if (record_index != records->size()) {
    return std::unexpected(
        "committed outbox records do not follow epoch origin order");
  }

  return IndexerOutboxValidatedHistory{
      .records = std::move(*records),
      .origins = std::move(*origins),
      .current_origin = std::move(*current_origin),
      .latest = std::move(previous),
      .canonical_boundary = std::move(canonical_boundary),
  };
}

IndexerOutboxStatus<void>
IndexerOutboxStore::initialize_committed_append_cache_unlocked() const
{
  if (committed_append_cache_) {
    return IndexerOutboxStatus<void>{};
  }
  auto history = validate_committed_history_unlocked();
  if (!history) {
    return std::unexpected(history.error());
  }
  committed_append_cache_ = CommittedAppendCache{
      .latest = std::move(history->latest),
      .current_origin = std::move(history->current_origin),
      .canonical_boundary = std::move(history->canonical_boundary),
  };
  return IndexerOutboxStatus<void>{};
}

IndexerOutboxStatus<void>
IndexerOutboxStore::fail_committed_publication_unlocked(std::string error) const
{
  committed_append_cache_.reset();
  auto restored = initialize_committed_append_cache_unlocked();
  if (!restored) {
    return std::unexpected(
        std::format("{}; failed to revalidate committed outbox after ambiguous "
                    "publication: {}",
                    error, restored.error()));
  }
  return std::unexpected(std::move(error));
}

x23::Async<IndexerOutboxStatus<void>>
IndexerOutboxStore::cache_validated_committed_append_tip(
    std::optional<IndexerOutboxCommittedRecordInfo> latest,
    std::optional<IndexerOutboxEpochOrigin> current_origin,
    std::optional<IndexerOutboxCanonicalBoundary> canonical_boundary) const
{
  x23::CoroGuard publication_guard;
  co_await publication_guard(*committed_publication_lock_);

  if (latest) {
    auto durable = load_committed_record_info_header(latest->block_height);
    if (!durable) {
      co_return std::unexpected(durable.error());
    }
    if (*durable != *latest) {
      co_return std::unexpected(
          "validated committed outbox tip identity changed");
    }
  }

  std::optional<BlockHeight> next_height;
  if (latest) {
    if (latest->block_height != INT64_MAX) {
      next_height = latest->block_height + 1;
    }
  }
  else if (current_origin) {
    next_height = current_origin->origin.first_height;
  }
  else if (canonical_boundary) {
    next_height = canonical_boundary->height;
  }
  if (next_height) {
    auto next_exists = has_committed(*next_height);
    if (!next_exists) {
      co_return std::unexpected(next_exists.error());
    }
    if (*next_exists) {
      co_return std::unexpected(
          "committed indexer outbox advanced after validation");
    }
  }

  committed_append_cache_ = CommittedAppendCache{
      .latest = std::move(latest),
      .current_origin = std::move(current_origin),
      .canonical_boundary = std::move(canonical_boundary),
  };
  co_return IndexerOutboxStatus<void>{};
}

x23::Async<size_t>
IndexerOutboxStore::committed_history_scan_count_for_test() const
{
  x23::CoroGuard publication_guard;
  co_await publication_guard(*committed_publication_lock_);
  co_return committed_history_scan_count_;
}

IndexerOutboxStatus<bool>
IndexerOutboxStore::has_committed(BlockHeight block_height) const
{
  if (block_height < 0) {
    return false;
  }
  return has_regular_file(committed_filename(block_height));
}

IndexerOutboxStatus<std::vector<BlockHeight>>
IndexerOutboxStore::enumerate_committed_heights_raw() const
{
  auto records = enumerate_committed_records_raw();
  if (!records) {
    return std::unexpected(records.error());
  }
  std::vector<BlockHeight> heights;
  heights.reserve(records->size());
  for (const auto &record : *records) {
    heights.push_back(record.block_height);
  }
  return heights;
}

IndexerOutboxStatus<std::optional<IndexerOutboxCommittedRecordInfo>>
IndexerOutboxStore::latest_committed_record_raw() const
{
  auto records = enumerate_committed_records_raw();
  if (!records) {
    return std::unexpected(records.error());
  }
  if (records->empty()) {
    return std::optional<IndexerOutboxCommittedRecordInfo>{};
  }
  return std::optional<IndexerOutboxCommittedRecordInfo>(
      std::move(records->back()));
}

IndexerOutboxStatus<IndexerOutboxCommittedRecordInfo>
IndexerOutboxStore::load_committed_record_info_raw(
    BlockHeight block_height) const
{
  if (block_height < 0) {
    return std::unexpected("committed outbox height is negative");
  }
  const std::string filename = committed_filename(block_height);
  auto header = load_header(filename);
  if (!header) {
    return std::unexpected(header.error());
  }
  if (header->record_identity.kind() !=
          IndexerOutboxRecordKind::IndexerOutboxCommitted ||
      header->block_height != block_height) {
    return std::unexpected("committed outbox filename/header mismatch");
  }
  return committed_record_info_from_header(*header);
}

IndexerOutboxStatus<std::vector<IndexerOutboxCommittedRecordInfo>>
IndexerOutboxStore::enumerate_committed_records_raw() const
{
  auto names = list_names(directory_fd_);
  if (!names) {
    return std::unexpected(names.error());
  }

  std::vector<IndexerOutboxCommittedRecordInfo> records;
  for (const std::string &name : *names) {
    auto height = parse_filename_identity<BlockHeight>(name, kCommittedPrefix);
    if (!height) {
      continue;
    }
    auto header = load_header(name);
    if (!header) {
      return std::unexpected(header.error());
    }
    if (header->record_identity.kind() !=
            IndexerOutboxRecordKind::IndexerOutboxCommitted ||
        header->block_height != *height) {
      return std::unexpected("committed outbox filename/header mismatch");
    }
    records.push_back(committed_record_info_from_header(*header));
  }
  std::ranges::sort(records, [](const auto &lhs, const auto &rhs) {
    return lhs.block_height < rhs.block_height;
  });
  return records;
}

IndexerOutboxStatus<std::vector<IndexerOutboxEpochOriginInfo>>
IndexerOutboxStore::enumerate_epoch_origins_raw() const
{
  auto names = list_names(directory_fd_);
  if (!names) {
    return std::unexpected(names.error());
  }

  std::vector<IndexerOutboxEpochOriginInfo> origins;
  for (const std::string &name : *names) {
    if (!is_epoch_origin_filename(name)) {
      continue;
    }
    auto header = load_header(name);
    if (!header) {
      return std::unexpected(header.error());
    }
    if (header->record_identity.kind() !=
            IndexerOutboxRecordKind::IndexerOutboxEpochOrigin ||
        name != epoch_origin_filename(header->protocol)) {
      return std::unexpected("epoch origin filename/header mismatch");
    }
    if (auto valid = validate_payload_digest(name, *header); !valid) {
      return std::unexpected(valid.error());
    }
    origins.push_back({.protocol = header->protocol,
                       .epoch_sequence = header->epoch_sequence,
                       .first_height = header->block_height,
                       .first_prev_hash = header->prev_hash,
                       .payload_byte_length = header->payload_byte_length,
                       .payload_digest = header->payload_digest});
  }
  std::ranges::sort(origins, [](const auto &lhs, const auto &rhs) {
    return std::tie(lhs.epoch_sequence, lhs.protocol) <
           std::tie(rhs.epoch_sequence, rhs.protocol);
  });
  return origins;
}

IndexerOutboxStatus<void>
IndexerOutboxStore::cleanup_stale_temp_files()
{
  auto names = list_names(directory_fd_);
  if (!names) {
    return std::unexpected(names.error());
  }

  bool removed_any = false;
  for (const std::string &name : *names) {
    if (!is_recognized_temp_filename(name)) {
      continue;
    }
    recognized_residue_on_open_ = true;
    struct stat stat_buf{};
    if (fstatat(directory_fd_.get(), name.c_str(), &stat_buf,
                AT_SYMLINK_NOFOLLOW) != 0) {
      if (errno == ENOENT) {
        continue;
      }
      return std::unexpected(
          system_error("stat stale outbox temp file", errno));
    }
    if (!S_ISREG(stat_buf.st_mode)) {
      continue;
    }
    if (unlinkat(directory_fd_.get(), name.c_str(), 0) != 0) {
      return std::unexpected(
          system_error("remove stale outbox temp file", errno));
    }
    removed_any = true;
  }
  if (removed_any && fsync(directory_fd_.get()) != 0) {
    return std::unexpected(
        system_error("fsync indexer outbox directory after cleanup", errno));
  }
  return {};
}

IndexerOutboxStatus<bool>
IndexerOutboxStore::recognized_namespace_empty() const
{
  if (recognized_residue_on_open_) {
    return false;
  }
  auto names = list_names(directory_fd_);
  if (!names) {
    return std::unexpected(names.error());
  }
  return std::ranges::none_of(*names, [](const std::string &name) {
    return is_recognized_final_filename(name) ||
           is_recognized_temp_filename(name);
  });
}

IndexerOutboxStatus<std::vector<std::string>>
IndexerOutboxStore::list_names(const UniqueFd &directory_fd)
{
  const int scan_fd = openat(directory_fd.get(), ".",
                             O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (scan_fd < 0) {
    return std::unexpected(system_error("open directory scan fd", errno));
  }
  DIR *dir = fdopendir(scan_fd);
  if (dir == nullptr) {
    const int error = errno;
    std::ignore = close(scan_fd);
    return std::unexpected(system_error("open directory stream", error));
  }
  Defer close_dir([&] { std::ignore = closedir(dir); });

  std::vector<std::string> names;
  errno = 0;
  while (struct dirent *entry = readdir(dir)) {
    std::string_view name(entry->d_name);
    if (name != "." && name != "..") {
      names.emplace_back(name);
    }
    errno = 0;
  }
  if (errno != 0) {
    return std::unexpected(system_error("read directory", errno));
  }
  return names;
}

IndexerOutboxStatus<void>
IndexerOutboxStore::publish_bytes(std::string_view filename,
                                  std::span<const std::byte> bytes,
                                  Durability durability) const
{
  const std::array<std::span<const std::byte>, 1> pieces{bytes};
  return publish_bytes(filename, pieces, durability);
}

// Scatter-list form. Callers whose record is already laid out across several
// buffers publish it without first concatenating them, which for a candidate
// record means not copying a whole block's event logs and transaction bodies
// just to hand them to write().
IndexerOutboxStatus<void>
IndexerOutboxStore::publish_bytes(
    std::string_view filename,
    std::span<const std::span<const std::byte>> pieces,
    Durability durability) const
{
  const bool synced = durability == Durability::kSynced;
  size_t total_bytes = 0;
  for (const auto &piece : pieces) {
    total_bytes += piece.size();
  }
  if (auto valid = validate_indexer_outbox_file_size(total_bytes); !valid) {
    return valid;
  }

  static std::atomic<uint64_t> sequence = 0;
  std::string temp_filename;
  UniqueFd temp_fd;
  for (size_t attempt = 0; attempt < 100; ++attempt) {
    temp_filename = std::format("{}{}.{}.{}", filename, kTempMarker, getpid(),
                                sequence.fetch_add(1));
    const int fd =
        openat(directory_fd_.get(), temp_filename.c_str(),
               O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) {
      temp_fd.reset(fd);
      break;
    }
    if (errno != EEXIST) {
      return std::unexpected(
          system_error("create indexer outbox temp file", errno));
    }
  }
  if (!temp_fd) {
    return std::unexpected("could not create unique indexer outbox temp file");
  }
  Defer cleanup([&] {
    std::ignore = unlinkat(directory_fd_.get(), temp_filename.c_str(), 0);
  });

  File temp_file(temp_fd.release());
  for (const auto &piece : pieces) {
    if (auto written = write_full(temp_file, piece); !written) {
      return std::unexpected(
          std::format("write indexer outbox temp file: {}", written.error()));
    }
  }
  // A deferred publication links the name before the bytes are durable;
  // sync_committed() fsyncs them through the final name afterwards.
  if (synced) {
    if (auto result = temp_file.sync(); !result) {
      return std::unexpected(
          std::format("fsync indexer outbox temp file: {}", result.error()));
    }
  }

  const std::string final_filename(filename);
  bool linked = false;
  if (linkat(directory_fd_.get(), temp_filename.c_str(), directory_fd_.get(),
             final_filename.c_str(), 0) == 0) {
    linked = true;
    if (consume_fault(IndexerOutboxFaultPoint::kVerifyPublishedInode)) {
      return std::unexpected("injected verify published indexer outbox inode");
    }
    struct stat temp_stat{};
    struct stat final_stat{};
    if (fstat(temp_file.get_fd(), &temp_stat) != 0 ||
        fstatat(directory_fd_.get(), final_filename.c_str(), &final_stat,
                AT_SYMLINK_NOFOLLOW) != 0) {
      return std::unexpected(
          system_error("verify published indexer outbox inode", errno));
    }
    if (!S_ISREG(final_stat.st_mode) || !same_inode(temp_stat, final_stat)) {
      return std::unexpected("published indexer outbox inode changed");
    }
  }
  else if (errno == EEXIST) {
    auto existing = load_bytes(filename);
    if (!existing) {
      return std::unexpected(existing.error());
    }
    std::span<const std::byte> remaining = std::as_bytes(std::span(*existing));
    bool identical = remaining.size() == total_bytes;
    for (const auto &piece : pieces) {
      if (!identical) {
        break;
      }
      identical = std::ranges::equal(remaining.first(piece.size()), piece);
      remaining = remaining.subspan(piece.size());
    }
    if (!identical) {
      return std::unexpected(
          "refusing to replace mismatched indexer outbox file");
    }
  }
  else {
    return std::unexpected(system_error("publish indexer outbox file", errno));
  }

  if (linked && consume_fault(IndexerOutboxFaultPoint::kClosePublishedTemp)) {
    return std::unexpected("injected close indexer outbox temp file");
  }
  if (auto closed = temp_file.close(); !closed) {
    return std::unexpected(
        std::format("close indexer outbox temp file: {}", closed.error()));
  }
  if (linked && consume_fault(IndexerOutboxFaultPoint::kUnlinkPublishedTemp)) {
    return std::unexpected("injected remove indexer outbox temp file");
  }
  if (unlinkat(directory_fd_.get(), temp_filename.c_str(), 0) != 0) {
    return std::unexpected(
        system_error("remove indexer outbox temp file", errno));
  }
  std::ignore = cleanup.release();
  if (!synced) {
    return {};
  }
  if (consume_fault(IndexerOutboxFaultPoint::kFsyncPublishedDirectory)) {
    return std::unexpected("injected fsync indexer outbox directory");
  }
  if (fsync(directory_fd_.get()) != 0) {
    return std::unexpected(
        system_error("fsync indexer outbox directory", errno));
  }
  return {};
}

IndexerOutboxStatus<void>
IndexerOutboxStore::sync_committed(BlockHeight block_height) const
{
  if (block_height < 0) {
    return std::unexpected("committed outbox height is negative");
  }
  if (consume_fault(IndexerOutboxFaultPoint::kSyncDeferredCommitted)) {
    return std::unexpected("injected sync deferred committed outbox record");
  }
  const std::string filename = committed_filename(block_height);
  const int fd = openat(directory_fd_.get(), filename.c_str(),
                        O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    return std::unexpected(
        system_error("open committed outbox record to sync", errno));
  }
  const UniqueFd file(fd);
  if (fsync(file.get()) != 0) {
    return std::unexpected(
        system_error("fsync committed outbox record", errno));
  }
  // Covers the record's link and the unlink of its temp name.
  if (fsync(directory_fd_.get()) != 0) {
    return std::unexpected(
        system_error("fsync indexer outbox directory", errno));
  }
  return {};
}

IndexerOutboxStatus<void>
IndexerOutboxStore::check_committed_record_intact(
    std::string_view filename, BlockHeight block_height) const
{
  auto header = load_header(filename);
  if (!header) {
    return std::unexpected(header.error());
  }
  if (header->record_identity.kind() !=
          IndexerOutboxRecordKind::IndexerOutboxCommitted ||
      header->block_height != block_height) {
    return std::unexpected("committed outbox filename/header mismatch");
  }
  // Only this binary's protocol has a payload it can decode. An archival
  // record cannot be a deferred publication of this process anyway.
  if (header->protocol != version::kHogdProtocol()) {
    return {};
  }
  auto bytes = load_payload(filename, *header);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  auto stored =
      decode_payload<IndexerOutboxCommittedStoredPayload>(*bytes, "committed");
  if (!stored) {
    return std::unexpected(stored.error());
  }
  if (sha256(stored->consensus_value) != header->consensus_hash ||
      stored->consensus_value.prev_hash != header->prev_hash ||
      stored->consensus_value.proposal_header.events_hash !=
          header->event_root ||
      stored->consensus_value.proposal_header.block_height !=
          header->block_height) {
    return std::unexpected("committed outbox header/payload metadata mismatch");
  }
  return {};
}

IndexerOutboxStatus<void>
IndexerOutboxStore::settle_committed_tail()
{
  auto names = list_names(directory_fd_);
  if (!names) {
    return std::unexpected(names.error());
  }
  std::optional<BlockHeight> tail;
  std::string tail_name;
  for (const std::string &name : *names) {
    auto height = parse_filename_identity<BlockHeight>(name, kCommittedPrefix);
    if (height && (!tail || *height > *tail)) {
      tail = height;
      tail_name = name;
    }
  }
  if (!tail) {
    return {};
  }
  struct stat stat_buf{};
  if (fstatat(directory_fd_.get(), tail_name.c_str(), &stat_buf,
              AT_SYMLINK_NOFOLLOW) != 0) {
    return std::unexpected(
        system_error("stat committed outbox tail record", errno));
  }
  // Anything but a regular file is not publication residue; leave it for
  // validation to reject.
  if (!S_ISREG(stat_buf.st_mode)) {
    return {};
  }
  auto intact = check_committed_record_intact(tail_name, *tail);
  if (intact) {
    // Reading back complete is not durable: the sync may never have run.
    return sync_committed(*tail);
  }
  // Only the tail can be unsynced, and reconciliation can rebuild the tail,
  // so dropping it is safe. See docs/component-failure-model.md.
  warn("discarding incomplete committed indexer outbox record at height {}: {}",
       *tail, intact.error());
  if (unlinkat(directory_fd_.get(), tail_name.c_str(), 0) != 0) {
    return std::unexpected(
        system_error("remove incomplete committed outbox record", errno));
  }
  if (fsync(directory_fd_.get()) != 0) {
    return std::unexpected(
        system_error("fsync indexer outbox directory after discarding tail",
                     errno));
  }
  return {};
}

IndexerOutboxStatus<std::vector<uint8_t>>
IndexerOutboxStore::load_bytes(std::string_view filename) const
{
  const std::string name(filename);
  const int fd = openat(directory_fd_.get(), name.c_str(),
                        O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    return std::unexpected(system_error("open indexer outbox file", errno));
  }
  File file(fd);

  struct stat file_stat{};
  struct stat path_stat{};
  if (fstat(file.get_fd(), &file_stat) != 0 ||
      fstatat(directory_fd_.get(), name.c_str(), &path_stat,
              AT_SYMLINK_NOFOLLOW) != 0) {
    return std::unexpected(system_error("stat indexer outbox file", errno));
  }
  if (!S_ISREG(file_stat.st_mode) || !S_ISREG(path_stat.st_mode) ||
      !same_inode(file_stat, path_stat)) {
    return std::unexpected("indexer outbox path is not a stable regular file");
  }
  if (file_stat.st_size < 0) {
    return std::unexpected("indexer outbox file has negative size");
  }
  const auto file_size = static_cast<uint64_t>(file_stat.st_size);
  if (file_size > std::numeric_limits<size_t>::max()) {
    return std::unexpected("indexer outbox file size does not fit size_t");
  }
  if (auto valid =
          validate_indexer_outbox_file_size(static_cast<size_t>(file_size));
      !valid) {
    return std::unexpected(valid.error());
  }

  std::vector<uint8_t> bytes(static_cast<size_t>(file_size));
  if (auto read = read_full(file, std::as_writable_bytes(std::span(bytes)));
      !read) {
    return std::unexpected(
        std::format("read indexer outbox file: {}", read.error()));
  }
  std::byte extra;
  auto extra_read = file.read(std::span(&extra, 1));
  if (!extra_read) {
    return std::unexpected(std::format("finish reading indexer outbox file: {}",
                                       extra_read.error()));
  }
  if (*extra_read != 0) {
    return std::unexpected("indexer outbox file changed while being read");
  }
  return bytes;
}

IndexerOutboxStatus<IndexerOutboxRecordHeader>
IndexerOutboxStore::load_header(std::string_view filename) const
{
  const std::string name(filename);
  const int fd = openat(directory_fd_.get(), name.c_str(),
                        O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    return std::unexpected(system_error("open indexer outbox header", errno));
  }
  UniqueFd file(fd);
  struct stat file_stat{};
  struct stat path_stat{};
  if (fstat(file.get(), &file_stat) != 0 ||
      fstatat(directory_fd_.get(), name.c_str(), &path_stat,
              AT_SYMLINK_NOFOLLOW) != 0) {
    return std::unexpected(system_error("stat indexer outbox header", errno));
  }
  if (!S_ISREG(file_stat.st_mode) || !S_ISREG(path_stat.st_mode) ||
      !same_inode(file_stat, path_stat) || file_stat.st_size < 0) {
    return std::unexpected("indexer outbox header path is not stable");
  }
  const auto file_size = static_cast<uint64_t>(file_stat.st_size);
  if (file_size < 4) {
    return std::unexpected("truncated indexer outbox header length");
  }
  std::array<uint8_t, 4> length_bytes{};
  if (pread(file.get(), length_bytes.data(), length_bytes.size(), 0) != 4) {
    return std::unexpected("failed to read indexer outbox header length");
  }
  uint32_t encoded_header_size = 0;
  if (auto status = x23::try_deserialize(&encoded_header_size,
                                         x23::BufView(length_bytes));
      !status) [[unlikely]] {
    return std::unexpected(
        std::format("malformed indexer outbox header length: {}",
                    status.error()));
  }
  if (encoded_header_size > kMaxIndexerOutboxHeaderBytes ||
      file_size < 4 + encoded_header_size) {
    return std::unexpected("invalid bounded indexer outbox header size");
  }
  std::vector<uint8_t> prefix(encoded_header_size);
  size_t offset = 0;
  // NOLINTNEXTLINE(misc-include-cleaner)
  off_t file_offset = 4;
  while (offset < prefix.size()) {
    const ssize_t read_size = pread(file.get(), prefix.data() + offset,
                                    prefix.size() - offset, file_offset);
    if (read_size < 0) {
      if (errno == EINTR) {
        continue;
      }
      return std::unexpected(system_error("read indexer outbox header", errno));
    }
    if (read_size == 0) {
      return std::unexpected("truncated indexer outbox header");
    }
    offset += static_cast<size_t>(read_size);
    file_offset += read_size;
  }

  IndexerOutboxRecordHeader header;
  if (auto status = x23::try_deserialize(&header, x23::BufView(prefix));
      !status) [[unlikely]] {
    return std::unexpected(
        std::format("malformed indexer outbox header XDR: {}", status.error()));
  }
  const size_t header_size = x23::xdr_size(header);
  if (header_size != encoded_header_size) {
    return std::unexpected("invalid bounded indexer outbox header size");
  }
  if (header.format_version != kIndexerOutboxEnvelopeFormatVersion) {
    return std::unexpected("unknown indexer outbox header version");
  }
  if (header.block_height < 0 ||
      header.payload_byte_length > kMaxIndexerOutboxPayloadBytes ||
      header.payload_byte_length != file_size - 4 - header_size) {
    return std::unexpected("indexer outbox header/file size mismatch");
  }
  // An epoch-origin payload is the fixed-size IndexerOutboxEpochOrigin struct
  // for every protocol, so require its declared size to match exactly here --
  // before enumeration hashes the declared payload or load materializes it --
  // rather than letting the generic outbox payload cap apply. See #3691.
  if (header.record_identity.kind() ==
          IndexerOutboxRecordKind::IndexerOutboxEpochOrigin &&
      header.payload_byte_length != epoch_origin_payload_byte_length()) {
    return std::unexpected("epoch origin payload size mismatch");
  }
  return header;
}

IndexerOutboxStatus<IndexerOutboxCommittedRecordInfo>
IndexerOutboxStore::load_committed_record_info_header(
    BlockHeight block_height) const
{
  if (block_height < 0) {
    return std::unexpected("committed outbox height is negative");
  }
  auto header = load_header(committed_filename(block_height));
  if (!header) {
    return std::unexpected(header.error());
  }
  if (header->record_identity.kind() !=
          IndexerOutboxRecordKind::IndexerOutboxCommitted ||
      header->block_height != block_height) {
    return std::unexpected("committed outbox filename/header mismatch");
  }
  return committed_record_info_from_header(*header);
}

IndexerOutboxStatus<std::vector<uint8_t>>
IndexerOutboxStore::load_payload(std::string_view filename,
                                 const IndexerOutboxRecordHeader &header) const
{
  const std::string name(filename);
  const int fd = openat(directory_fd_.get(), name.c_str(),
                        O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    return std::unexpected(system_error("open indexer outbox payload", errno));
  }
  UniqueFd file(fd);
  struct stat file_stat{};
  if (fstat(file.get(), &file_stat) != 0 || !S_ISREG(file_stat.st_mode) ||
      file_stat.st_size < 0) {
    return std::unexpected(system_error("stat indexer outbox payload", errno));
  }
  const size_t header_size = x23::xdr_size(header);
  const uint64_t expected_size = 4 + header_size + header.payload_byte_length;
  if (std::cmp_not_equal(file_stat.st_size, expected_size)) {
    return std::unexpected("indexer outbox file changed after header read");
  }
  std::vector<uint8_t> payload(static_cast<size_t>(header.payload_byte_length));
  size_t offset = 0;
  // NOLINTNEXTLINE(misc-include-cleaner)
  off_t file_offset = 4;
  file_offset += static_cast<off_t>(header_size);
  while (offset < payload.size()) {
    const ssize_t read_size = pread(file.get(), payload.data() + offset,
                                    payload.size() - offset, file_offset);
    if (read_size < 0) {
      if (errno == EINTR) {
        continue;
      }
      return std::unexpected(
          system_error("read indexer outbox payload", errno));
    }
    if (read_size == 0) {
      return std::unexpected("truncated indexer outbox payload");
    }
    offset += static_cast<size_t>(read_size);
    file_offset += read_size;
  }
  // Only epoch origins carry a digest (see encode_file). Candidate and
  // committed payloads are validated structurally: the size check above,
  // bounds-checked decode, and -- for committed records -- the consensus_hash
  // comparison plus root revalidation of the reassembled events-file pairs.
  if (header.record_identity.kind() ==
          IndexerOutboxRecordKind::IndexerOutboxEpochOrigin &&
      sha256(x23::BufView(payload)) != header.payload_digest) {
    return std::unexpected("indexer outbox payload digest mismatch");
  }
  return payload;
}

namespace {

std::string
events_file_basename(const EventsHash &event_root)
{
  return encode_hex(std::as_bytes(std::span(event_root))) + ".events";
}

} // namespace

IndexerOutboxStatus<x23::Buf>
IndexerOutboxStore::read_payload_file(const std::string &name) const
{
  const int fd = openat(events_directory_fd_.get(), name.c_str(),
                        O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    return std::unexpected(system_error(std::format("open {}", name), errno));
  }
  UniqueFd file(fd);
  struct stat file_stat{};
  if (fstat(file.get(), &file_stat) != 0 || !S_ISREG(file_stat.st_mode) ||
      file_stat.st_size < 0) {
    return std::unexpected(system_error(std::format("stat {}", name), errno));
  }
  // A record's batches were bounded to the pull RPC's replay limit at
  // publication, so anything larger is not this record's file.
  if (std::cmp_greater(file_stat.st_size, kMaxIndexerOutboxPayloadBytes)) {
    return std::unexpected(
        std::format("{} exceeds replayable payload size", name));
  }
  x23::Buf bytes;
  bytes.resize_uninitialized(static_cast<size_t>(file_stat.st_size));
  size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t read_size =
        pread(file.get(), bytes.data() + offset, bytes.size() - offset,
              static_cast<off_t>(offset));
    if (read_size < 0) {
      if (errno == EINTR) {
        continue;
      }
      return std::unexpected(system_error(std::format("read {}", name), errno));
    }
    if (read_size == 0) {
      return std::unexpected(std::format("truncated {}", name));
    }
    offset += static_cast<size_t>(read_size);
  }
  return bytes;
}

IndexerOutboxStatus<void>
IndexerOutboxStore::publish_payload_file(const std::string &name,
                                         std::span<const uint8_t> bytes) const
{
  const std::string temp_name = std::string(name).append(kPayloadTempSuffix);
  const int temp_fd =
      openat(events_directory_fd_.get(), temp_name.c_str(),
             O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0666);
  if (temp_fd < 0) {
    return std::unexpected(
        system_error(std::format("create {}", temp_name), errno));
  }
  UniqueFd temp(temp_fd);
  size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t written =
        write(temp.get(), bytes.data() + offset, bytes.size() - offset);
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      return std::unexpected(
          system_error(std::format("write {}", temp_name), errno));
    }
    offset += static_cast<size_t>(written);
  }
  if (fsync(temp.get()) != 0) {
    return std::unexpected(
        system_error(std::format("fsync {}", temp_name), errno));
  }
  // First writer wins, exactly as close_block publishes: the name is shared by
  // every block with this root, so an existing file must not be replaced.
  if (linkat(events_directory_fd_.get(), temp_name.c_str(),
             events_directory_fd_.get(), name.c_str(), 0) != 0 &&
      errno != EEXIST) {
    return std::unexpected(system_error(std::format("link {}", name), errno));
  }
  if (unlinkat(events_directory_fd_.get(), temp_name.c_str(), 0) != 0) {
    return std::unexpected(
        system_error(std::format("unlink {}", temp_name), errno));
  }
  if (fsync(events_directory_fd_.get()) != 0) {
    return std::unexpected(system_error("fsync events directory", errno));
  }
  return {};
}

IndexerOutboxStatus<void>
IndexerOutboxStore::remove_unclaimed_events_files(
    const std::unordered_map<SHA256Hash, size_t, SipHash24Hasher> &claims,
    const std::unordered_set<BlockID> &live_blocks) const
{
  auto names = list_names(events_directory_fd_);
  if (!names) {
    return std::unexpected(names.error());
  }
  bool removed_any = false;
  for (const std::string &name : *names) {
    // The files this removes are named by an event root in hex or a block id,
    // up to the first '.'.
    const std::string_view stem =
        std::string_view(name).substr(0, name.find('.'));
    bool unneeded = false;
    SHA256Hash root{};
    BlockID block_id = 0;
    if (stem.size() == root.size() * 2 && std::ranges::all_of(stem, [](char c) {
          return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        })) {
      std::ranges::copy(decode_hex(stem),
                        std::as_writable_bytes(std::span(root)).begin());
      const std::string events = events_file_basename(root);
      const std::string outbound = outbound_file_basename(root);
      unneeded = !claims.contains(root) &&
                 (name == events || name == outbound ||
                  name == events + std::string(kPayloadTempSuffix) ||
                  name == outbound + std::string(kPayloadTempSuffix));
    }
    else if (std::from_chars(stem.data(), stem.data() + stem.size(), block_id)
                     .ptr == stem.data() + stem.size() &&
             std::to_string(block_id) == stem) {
      const std::string path = "./" + name;
      unneeded =
          !live_blocks.contains(block_id) &&
          (path == EventBlockContext::temp_events_filename(".", block_id) ||
           path == EventBlockContext::temp_outbound_filename(".", block_id));
    }
    if (!unneeded) {
      continue;
    }
    struct stat stat_buf{};
    if (fstatat(events_directory_fd_.get(), name.c_str(), &stat_buf,
                AT_SYMLINK_NOFOLLOW) != 0) {
      return std::unexpected(system_error(std::format("stat {}", name), errno));
    }
    if (!S_ISREG(stat_buf.st_mode)) {
      continue;
    }
    if (unlinkat(events_directory_fd_.get(), name.c_str(), 0) != 0) {
      return std::unexpected(
          system_error(std::format("remove {}", name), errno));
    }
    removed_any = true;
  }
  if (removed_any && fsync(events_directory_fd_.get()) != 0) {
    return std::unexpected(system_error("fsync events directory", errno));
  }
  return {};
}

IndexerOutboxStatus<OutboundMessageBatch>
IndexerOutboxStore::load_outbound_file(const EventsHash &event_root) const
{
  const std::string name = outbound_file_basename(event_root);
  auto bytes = read_payload_file(name);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  return decode_payload<OutboundMessageBatch>(*bytes, "outbound");
}

IndexerOutboxStatus<uint64_t>
IndexerOutboxStore::probe_outbound_file_size(const EventsHash &event_root) const
{
  const std::string name = outbound_file_basename(event_root);
  struct stat file_stat{};
  if (fstatat(events_directory_fd_.get(), name.c_str(), &file_stat,
              AT_SYMLINK_NOFOLLOW) != 0) {
    return std::unexpected(
        system_error(std::format("probe outbound file {}", name), errno));
  }
  if (!S_ISREG(file_stat.st_mode) || file_stat.st_size < 0) {
    return std::unexpected(
        std::format("outbound file {} is not a regular file", name));
  }
  return static_cast<uint64_t>(file_stat.st_size);
}

IndexerOutboxStatus<IndexerOutboxLoadedCommittedRecord>
IndexerOutboxStore::read_committed_record_files(
    const IndexerOutboxRecordHeader &header,
    std::span<const uint8_t> stored_bytes) const
{
  auto stored =
      decode_payload<IndexerOutboxCommittedStoredPayload>(stored_bytes,
                                                          "committed");
  if (!stored) {
    return std::unexpected(stored.error());
  }
  auto events_file = read_payload_file(events_file_basename(header.event_root));
  if (!events_file) {
    return std::unexpected(events_file.error());
  }
  auto outbound_messages = load_outbound_file(header.event_root);
  if (!outbound_messages) {
    return std::unexpected(outbound_messages.error());
  }
  return IndexerOutboxLoadedCommittedRecord{
      .info = committed_record_info_from_header(header),
      .stored = std::move(*stored),
      .events_file = std::move(*events_file),
      .outbound_messages = std::move(*outbound_messages),
  };
}

IndexerOutboxStatus<IndexerOutboxCommittedPayload>
IndexerOutboxStore::decode_committed_payload(
    const IndexerOutboxLoadedCommittedRecord &record)
{
  auto pairs =
      EventPairCodec::decode(record.events_file,
                             events_file_basename(record.info.event_root));
  if (!pairs) {
    return std::unexpected(pairs.error());
  }
  return IndexerOutboxCommittedPayload{
      .format_version = record.stored.format_version,
      .consensus_value = record.stored.consensus_value,
      .event_logs = std::move(pairs->event_logs),
      .tx_bodies = std::move(pairs->tx_bodies),
      .outbound_messages = record.outbound_messages,
  };
}

IndexerOutboxStatus<uint64_t>
IndexerOutboxStore::probe_events_file_size(const EventsHash &event_root) const
{
  const std::string name = events_file_basename(event_root);
  struct stat file_stat{};
  if (fstatat(events_directory_fd_.get(), name.c_str(), &file_stat,
              AT_SYMLINK_NOFOLLOW) != 0) {
    return std::unexpected(
        system_error(std::format("probe events file {}", name), errno));
  }
  if (!S_ISREG(file_stat.st_mode) || file_stat.st_size < 0) {
    return std::unexpected(
        std::format("events file {} is not a regular file", name));
  }
  return static_cast<uint64_t>(file_stat.st_size);
}

IndexerOutboxStatus<void>
IndexerOutboxStore::validate_committed_record_reference(
    const IndexerOutboxCommittedRecordInfo &record) const
{
  const std::string filename = committed_filename(record.block_height);
  auto header = load_header(filename);
  if (!header) {
    return std::unexpected(header.error());
  }
  auto bytes = load_payload(filename, *header);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  auto stored =
      decode_payload<IndexerOutboxCommittedStoredPayload>(*bytes, "committed");
  if (!stored) {
    return std::unexpected(stored.error());
  }
  if (sha256(stored->consensus_value) != header->consensus_hash ||
      stored->consensus_value.prev_hash != header->prev_hash ||
      stored->consensus_value.proposal_header.events_hash !=
          header->event_root ||
      stored->consensus_value.proposal_header.block_height !=
          header->block_height) {
    return std::unexpected("committed outbox header/payload metadata mismatch");
  }
  if (committed_record_info_from_header(*header) != record) {
    return std::unexpected(
        "committed outbox header does not match enumerated record");
  }
  auto file_size = probe_events_file_size(header->event_root);
  if (!file_size) {
    return std::unexpected(file_size.error());
  }
  auto outbound_size = probe_outbound_file_size(header->event_root);
  if (!outbound_size) {
    return std::unexpected(outbound_size.error());
  }
  if (auto rpc_size = indexer_event_pull_rpc_record_size_for_parts(
          x23::xdr_size(stored->consensus_value),
          static_cast<size_t>(*file_size), static_cast<size_t>(*outbound_size));
      !rpc_size) {
    return std::unexpected(rpc_size.error());
  }
  return {};
}

IndexerOutboxStatus<void>
IndexerOutboxStore::ensure_events_file(
    const IndexerOutboxCommittedPayload &payload) const
{
  const std::string name =
      events_file_basename(payload.consensus_value.proposal_header.events_hash);
  if (faccessat(events_directory_fd_.get(), name.c_str(), F_OK,
                AT_SYMLINK_NOFOLLOW) == 0) {
    // The common case: close_block streamed and fsynced this file before the
    // block could commit. An existing file under this event root carries pairs
    // that validate against the same roots, so it is kept, first writer wins.
    return {};
  }
  if (errno != ENOENT) {
    return std::unexpected(system_error("probe events file", errno));
  }

  x23::Buf bytes;
  CHECK_EQ(payload.event_logs.size(), payload.tx_bodies.size());
  for (size_t i = 0; i < payload.event_logs.size(); ++i) {
    auto status = x23::try_serialize_to(&bytes, payload.event_logs[i]);
    CHECK(status.has_value());
    status = x23::try_serialize_to(&bytes, payload.tx_bodies[i]);
    CHECK(status.has_value());
  }

  return publish_payload_file(name, bytes);
}

IndexerOutboxStatus<void>
IndexerOutboxStore::validate_payload_digest(
    std::string_view filename, const IndexerOutboxRecordHeader &header) const
{
  const std::string name(filename);
  const int fd = openat(directory_fd_.get(), name.c_str(),
                        O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    return std::unexpected(system_error("open indexer outbox payload", errno));
  }
  UniqueFd file(fd);
  struct stat file_stat{};
  struct stat path_stat{};
  if (fstat(file.get(), &file_stat) != 0 ||
      fstatat(directory_fd_.get(), name.c_str(), &path_stat,
              AT_SYMLINK_NOFOLLOW) != 0) {
    return std::unexpected(system_error("stat indexer outbox payload", errno));
  }
  const size_t header_size = x23::xdr_size(header);
  const uint64_t expected_size = 4 + header_size + header.payload_byte_length;
  if (!S_ISREG(file_stat.st_mode) || !S_ISREG(path_stat.st_mode) ||
      !same_inode(file_stat, path_stat) || file_stat.st_size < 0 ||
      std::cmp_not_equal(file_stat.st_size, expected_size)) {
    return std::unexpected("indexer outbox payload path is not stable");
  }

  SHA256Hasher hasher;
  std::array<uint8_t, 64 * 1024> buffer{};
  uint64_t offset = 0;
  while (offset < header.payload_byte_length) {
    const size_t chunk_size = static_cast<size_t>(
        std::min<uint64_t>(buffer.size(), header.payload_byte_length - offset));
    const ssize_t read_size =
        pread(file.get(), buffer.data(), chunk_size,
              static_cast<off_t>(4 + header_size + offset));
    if (read_size < 0) {
      if (errno == EINTR) {
        continue;
      }
      return std::unexpected(
          system_error("read indexer outbox payload", errno));
    }
    if (read_size == 0) {
      return std::unexpected("truncated indexer outbox payload");
    }
    hasher.update(std::as_bytes(
        std::span(buffer.data(), static_cast<size_t>(read_size))));
    offset += static_cast<size_t>(read_size);
  }
  if (hasher.finalize() != header.payload_digest) {
    return std::unexpected("indexer outbox payload digest mismatch");
  }
  return {};
}

IndexerOutboxStatus<bool>
IndexerOutboxStore::has_regular_file(std::string_view filename) const
{
  const std::string name(filename);
  struct stat stat_buf{};
  if (fstatat(directory_fd_.get(), name.c_str(), &stat_buf,
              AT_SYMLINK_NOFOLLOW) != 0) {
    if (errno == ENOENT) {
      return false;
    }
    return std::unexpected(system_error("stat indexer outbox file", errno));
  }
  if (!S_ISREG(stat_buf.st_mode)) {
    return std::unexpected("indexer outbox path is not a regular file");
  }
  return true;
}

} // namespace hogd
