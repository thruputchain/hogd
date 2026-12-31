#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono> // IWYU pragma: keep
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "consensus.hh"
#include "db_conflict.hh"
#include "event.hh"
#include "event_outbox_internal.hh"
#include "event_rpc.hh"
#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/test.h"
#include "hogd/base/xdr_util.h"
#include "hogd/container/merkle/outbound_tree.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_event/indexer_outbox.h"
#include "hogd/hog_event/rpc_context.h"
#include "hogd/hog_event/rpc_from_exec.h"
#include "hogd/hog_event/rpc_from_indexer.h"
#include "hogd/hog_event/rpc_from_sched.h"
#include "hogd/hog_indexer/db.h"
#include "hogd/hog_indexer/pull_controller.h"
#include "hogd/hog_indexer/recent_tx_failure_cache.h"
#include "hogd/metrics/health.h"
#include "hogd/version.h"
#include "hogd/xdr/encoded_tx_event_test_util.h"
#include "hogd/xdr/indexer_payload_validation.h"
#include "hogd/xdr/protocol_token.h"
#include "indexer.hh"
#include "network.hh"
#include "operator.hh"
#include "proposal.hh"
#include "proposal_hash.h"
#include "rpc_types.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/corosync.h"
#include "x23/fileio.h"
#include "x23/serialize.h"
#include "x23/threadpool.h"
#include "x23/vec.h"

namespace hogd {
namespace {

template<typename T>
void
expect_xdr_equal(const T &lhs, const T &rhs)
{
  EXPECT_EQ(x23::serialize(lhs), x23::serialize(rhs));
}

ProposedTransaction
make_body(std::uint64_t nonce)
{
  ProposedTransaction body{};
  body.signed_tx.tx.uniquifier.block_expiry_height = 1000 + nonce;
  body.signed_tx.tx.uniquifier.nonce = nonce;
  body.signed_tx.tx.invocation.gas_limit = 1'000'000 + nonce;
  body.nondeterministic_proposal_data.nondeterministic_bits.push_back(
      static_cast<std::uint8_t>(nonce));
  body.nondeterministic_proposal_data.nondeterministic_bit_count = 8;
  return body;
}

TxEventLog
make_event(const ProposedTransaction &body, std::uint8_t marker)
{
  TxEventLog event{};
  event.tx_hash = sha256(body.signed_tx.tx);
  TxEmittedEvent emitted{};
  emitted.contract_address[0] = marker;
  emitted.serialized_event.push_back(marker);
  event.events.push_back(std::move(emitted));
  return event;
}

ProposalTxs
make_proposal_txs(const ProposedTransactionBatch &bodies)
{
  SignedTransactionHashBatch signed_hashes;
  x23::XdrVec<NondeterministicProposalData> nondeterministic_data;
  for (const ProposedTransaction &body : bodies) {
    signed_hashes.push_back(sha256(body.signed_tx));
    nondeterministic_data.push_back(body.nondeterministic_proposal_data);
  }
  ProposalTxs proposal_txs;
  CHECK(append_to_parallel_batch(x23::span<const SignedTransactionHash>(
                                     signed_hashes),
                                 proposal_txs.signed_hash)()
            .has_value());
  CHECK(append_to_parallel_batch(x23::span<const NondeterministicProposalData>(
                                     nondeterministic_data),
                                 proposal_txs.nondeterministic_data)()
            .has_value());
  return proposal_txs;
}

ConsensusValue
make_consensus_value(BlockHeight height, SHA256Hash event_root,
                     const ProposedTransactionBatch &proposal_bodies)
{
  ConsensusValue value{};
  value.proposal_header.block_height = height;
  value.proposal_header.events_hash = event_root;
  auto txs_root = compute_indexer_txs_root(proposal_bodies);
  CHECK(txs_root.has_value());
  value.proposal_header.txs_hash = *txs_root;
  value.proposal_header.outbound_hash = OutboundTree().root_hash(1);
  value.proposal_txs_hash =
      proposal_txs_compatibility_hash(make_proposal_txs(proposal_bodies));
  return value;
}

ConsensusValue
commit_block(EventRPCContext &ctx, BlockID block_id, BlockHeight height,
             ConsensusValueHash prev_hash,
             std::optional<ProposedTransaction> body = std::nullopt)
{
  EventExecRpc exec_rpc(ctx);
  EventMempoolRpc mempool_rpc(ctx);
  CHECK_EQ(mempool_rpc.eventsched_open_block(block_id)(), RPCError::kRPCNone);

  ProposedTransactionBatch bodies;
  if (body) {
    CHECK_EQ(exec_rpc.eventexecutor_open_block(block_id), RPCError::kRPCNone);
    CHECK_EQ(exec_rpc.eventexecutor_emit_event(
                 block_id, 1,
                 EventPairCodec::encode(make_event(*body, 0xA1), *body), {})(),
             RPCError::kRPCNone);
    CHECK_EQ(exec_rpc.eventexecutor_close_block(block_id), RPCError::kRPCNone);
    bodies.push_back(*body);
  }
  EventBlockResult closed =
      mempool_rpc.eventsched_close_block(block_id, height)();
  CHECK_EQ(closed.error(), RPCError::kRPCNone);
  ConsensusValue value =
      make_consensus_value(height, closed.roots().events_hash, bodies);
  value.prev_hash = std::move(prev_hash);
  CHECK_EQ(mempool_rpc.eventsched_commit_block(block_id, value)(),
           RPCError::kRPCNone);
  return value;
}

void
rewrite_outbox_protocol(std::string_view directory, BlockHeight height,
                        std::string_view protocol)
{
  const std::filesystem::path path =
      std::filesystem::path(directory) / "indexer-outbox" /
      IndexerOutboxStore::committed_filename(height);
  auto bytes = x23::readfile<x23::Buf>(path.string());
  ASSERT_TRUE(bytes.has_value());
  std::uint32_t header_size = 0;
  x23::deserialize(&header_size, x23::BufView(bytes->data(), std::size_t{4}));
  IndexerOutboxRecordHeader header;
  x23::deserialize(&header, x23::BufView(bytes->data() + 4, header_size));
  header.protocol = protocol_from_text(protocol);
  x23::Buf header_bytes = x23::serialize(header);
  x23::Buf rewritten =
      x23::serialize(static_cast<std::uint32_t>(header_bytes.size()));
  rewritten.append_range(header_bytes);
  rewritten.append_range(std::span(bytes->data() + 4 + header_size,
                                   bytes->size() - 4 - header_size));
  auto file = File::open(path.string(), O_TRUNC | O_WRONLY, 0600);
  ASSERT_TRUE(file.has_value());
  ASSERT_TRUE(
      write_full(*file, std::as_bytes(std::span(rewritten))).has_value());
  ASSERT_TRUE(file->close().has_value());
}

void
write_epoch_origin(std::string_view directory, std::string_view protocol,
                   BlockHeight first_height, ConsensusValueHash first_prev_hash,
                   std::uint64_t epoch_sequence)
{
  IndexerOutboxEpochOrigin origin{
      .format_version = kIndexerOutboxEnvelopeFormatVersion,
      .epoch_sequence = epoch_sequence,
      .origin =
          IndexerOutboxOrigin{
              .protocol = protocol_from_text(protocol),
              .epoch_sequence = epoch_sequence,
              .first_height = first_height,
              .first_prev_hash = first_prev_hash,
          },
  };
  x23::Buf payload = x23::serialize(origin);
  IndexerOutboxRecordHeader header{
      .format_version = kIndexerOutboxEnvelopeFormatVersion,
      .epoch_sequence = epoch_sequence,
      .block_height = first_height,
      .protocol = protocol_from_text(protocol),
      .payload_byte_length = payload.size(),
      .payload_digest = sha256(x23::BufView(payload)),
      .prev_hash = std::move(first_prev_hash),
  };
  header.record_identity.kind(
      IndexerOutboxRecordKind::IndexerOutboxEpochOrigin);
  x23::Buf header_bytes = x23::serialize(header);
  x23::Buf bytes =
      x23::serialize(static_cast<std::uint32_t>(header_bytes.size()));
  bytes.append_range(header_bytes);
  bytes.append_range(payload);
  const std::filesystem::path path =
      std::filesystem::path(directory) / "indexer-outbox" /
      IndexerOutboxStore::epoch_origin_filename(protocol_from_text(protocol));
  auto file = File::open(path.string(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
  ASSERT_TRUE(file.has_value());
  ASSERT_TRUE(write_full(*file, std::as_bytes(std::span(bytes))).has_value());
  ASSERT_TRUE(file->close().has_value());
}

// An outbox origin and its first, empty block.
std::pair<IndexerOutboxOrigin, IndexerCommittedBlock>
make_first_outbox_block()
{
  IndexerOutboxOrigin origin{};
  origin.protocol = version::kHogdProtocol();
  origin.first_height = IndexDB::kFirstOutboxBlockHeight;
  std::ranges::fill(origin.first_prev_hash, 0x42);
  ProposalTxs proposal{};
  ConsensusValue value{};
  value.prev_hash = origin.first_prev_hash;
  value.proposal_header.block_height = origin.first_height;
  value.proposal_header.block_timepoint = 1000;
  value.proposal_header.events_hash = compute_indexer_outbox_event_root({}, {});
  auto txs_root = compute_indexer_txs_root(/*tx_bodies=*/{});
  CHECK(txs_root.has_value());
  value.proposal_header.txs_hash = *txs_root;
  value.proposal_header.outbound_hash = OutboundTree().root_hash(1);
  value.proposal_txs_hash = proposal_txs_compatibility_hash(proposal);
  IndexerCommittedBlockPayload payload{
      .format_version = kIndexerOutboxFormatVersion,
      .consensus_value = std::move(value),
  };
  auto block = make_indexer_committed_block(payload);
  CHECK(block.has_value());
  return {std::move(origin), std::move(*block)};
}

class CaughtUpPullRpc {
public:
  using rpc_service = EventIndexer1;

  CaughtUpPullRpc()
  {
    auto [origin, block] = make_first_outbox_block();
    origin_ = std::move(origin);
    block_ = std::move(block);
    std::ranges::fill(notice_.tx_hash, 0x51);
    notice_.diagnostic.attempt_height = 0;
    notice_.diagnostic.cause.conflict().code = DbConflictCode::ValueMismatch;
  }

  x23::Async<EventIndexerPullResult>
  event_indexer_pull_next(EventIndexerPullRequest request)
  {
    {
      std::lock_guard lock(mutex_);
      requests_.push_back(std::move(request));
    }
    requests_wake_.notify_all();
    const std::size_t call = calls_.fetch_add(1, std::memory_order_relaxed);
    if (call == 0) {
      co_return EventIndexerPullResult(
          EventIndexerPullOutcome::EventIndexerPullNotReady);
    }
    if (call == 1) {
      EventIndexerPullResult result(
          EventIndexerPullOutcome::EventIndexerPullBlock);
      result.pulled_block().origin = origin_;
      result.pulled_block().block = block_;
      co_return result;
    }
    EventIndexerPullResult result(
        EventIndexerPullOutcome::EventIndexerPullCaughtUp);
    result.origin() = origin_;
    co_return result;
  }

  x23::Async<IndexerTxFailureNoticeBatch> event_indexer_pull_tx_failures()
  {
    IndexerTxFailureNoticeBatch notices;
    if (!notice_returned_.exchange(true, std::memory_order_relaxed)) {
      notices.push_back(notice_);
    }
    co_return notices;
  }

  std::vector<EventIndexerPullRequest> requests() const
  {
    std::lock_guard lock(mutex_);
    return requests_;
  }

  bool wait_for_requests(std::size_t count, std::chrono::milliseconds timeout)
  {
    std::unique_lock lock(mutex_);
    return requests_wake_.wait_for(lock, timeout,
                                   [&] { return requests_.size() >= count; });
  }

  const IndexerOutboxOrigin &origin() const { return origin_; }
  const TransactionHash &failure_hash() const { return notice_.tx_hash; }

private:
  IndexerOutboxOrigin origin_{};
  IndexerCommittedBlock block_{};
  IndexerTxFailureNotice notice_{};
  std::atomic<std::size_t> calls_ = 0;
  std::atomic<bool> notice_returned_ = false;
  mutable std::mutex mutex_;
  std::condition_variable requests_wake_;
  std::vector<EventIndexerPullRequest> requests_;
};

static_assert(is_EventIndexer1<CaughtUpPullRpc *, x23::MaybeAsync>);

class BlockingPullRpc {
public:
  using rpc_service = EventIndexer1;

  BlockingPullRpc()
  {
    origin_.protocol = version::kHogdProtocol();
    origin_.first_height = IndexDB::kFirstOutboxBlockHeight;
    std::ranges::fill(origin_.first_prev_hash, 0x42);
  }

  x23::Async<EventIndexerPullResult>
  event_indexer_pull_next(EventIndexerPullRequest /*unused*/)
  {
    {
      std::lock_guard lock(mutex_);
      ++calls_;
    }
    calls_wake_.notify_all();
    while (!released_.load()) {
      co_await released_.wait(false);
    }
    EventIndexerPullResult result(
        EventIndexerPullOutcome::EventIndexerPullCaughtUp);
    result.origin() = origin_;
    co_return result;
  }

  static IndexerTxFailureNoticeBatch event_indexer_pull_tx_failures()
  {
    return {};
  }

  bool wait_for_calls(std::size_t count, std::chrono::milliseconds timeout)
  {
    std::unique_lock lock(mutex_);
    return calls_wake_.wait_for(lock, timeout, [&] { return calls_ >= count; });
  }

  void release(x23::ThreadPool *pool)
  {
    released_.store(true);
    released_.broadcast(pool);
  }

private:
  IndexerOutboxOrigin origin_{};
  std::mutex mutex_;
  std::condition_variable calls_wake_;
  std::size_t calls_ = 0;
  x23::CoroFutex<bool> released_ = false;
};

static_assert(is_EventIndexer1<BlockingPullRpc *, x23::MaybeAsync>);

// Answers caught up until kNotReadyCall, then one block, then holds every
// later pull until released, so the test sees the indexer's state just after
// that block.
class RecoveringPullRpc {
public:
  using rpc_service = EventIndexer1;

  // Calls 0 and 1 answer caught up: the indexer initializes and catches up.
  static constexpr std::size_t kNotReadyCall = 2;
  static constexpr std::size_t kBlockCall = 3;
  static constexpr std::size_t kHeldCall = 4;

  RecoveringPullRpc()
  {
    auto [origin, block] = make_first_outbox_block();
    origin_ = std::move(origin);
    block_ = std::move(block);
  }

  x23::Async<EventIndexerPullResult>
  event_indexer_pull_next(EventIndexerPullRequest /*unused*/)
  {
    std::size_t call = 0;
    {
      std::lock_guard lock(mutex_);
      call = calls_++;
    }
    calls_wake_.notify_all();
    if (call == kNotReadyCall) {
      co_return EventIndexerPullResult(
          EventIndexerPullOutcome::EventIndexerPullNotReady);
    }
    if (call == kBlockCall) {
      EventIndexerPullResult result(
          EventIndexerPullOutcome::EventIndexerPullBlock);
      result.pulled_block().origin = origin_;
      result.pulled_block().block = block_;
      co_return result;
    }
    while (call >= kHeldCall && !released_.load()) {
      co_await released_.wait(false);
    }
    EventIndexerPullResult result(
        EventIndexerPullOutcome::EventIndexerPullCaughtUp);
    result.origin() = origin_;
    co_return result;
  }

  static IndexerTxFailureNoticeBatch event_indexer_pull_tx_failures()
  {
    return {};
  }

  bool wait_for_calls(std::size_t count, std::chrono::milliseconds timeout)
  {
    std::unique_lock lock(mutex_);
    return calls_wake_.wait_for(lock, timeout, [&] { return calls_ >= count; });
  }

  void release(x23::ThreadPool *pool)
  {
    released_.store(true);
    released_.broadcast(pool);
  }

private:
  IndexerOutboxOrigin origin_{};
  IndexerCommittedBlock block_{};
  std::mutex mutex_;
  std::condition_variable calls_wake_;
  std::size_t calls_ = 0;
  x23::CoroFutex<bool> released_ = false;
};

static_assert(is_EventIndexer1<RecoveringPullRpc *, x23::MaybeAsync>);

TEST(IndexerPullController, RetriesAppliesBlockAndConfirmsCurrentProgress)
{
  TmpDir indexer_dir;
  auto db = IndexDB::make_new(std::filesystem::path(indexer_dir.directory()) /
                              "indexer-db");
  ASSERT_TRUE(db.has_value()) << db.error();
  RecentTxFailureCache failures;
  RpcServer<CaughtUpPullRpc> event_server;
  const std::uint16_t event_port =
      event_server.start_server(x23::HostPort{"127.0.0.1", 0});
  IndexerPullControllerOptions options;
  options.retry_delay = std::chrono::milliseconds(1);
  options.caught_up_poll_delay = std::chrono::seconds(1);

  IndexerPullController controller(
      std::string(x23::HostPort{"127.0.0.1", event_port}.show()), *db, failures,
      options);
  controller.wait_until_caught_up();

  const std::vector<EventIndexerPullRequest> requests =
      event_server.impl()->requests();
  ASSERT_GE(requests.size(), 3UL);
  EXPECT_EQ(requests[0].protocol, version::kHogdProtocol());
  EXPECT_EQ(requests[0].progress.state(),
            IndexerProgressState::IndexerProgressUninitialized);
  EXPECT_EQ(requests[1].progress.state(),
            IndexerProgressState::IndexerProgressUninitialized);
  ASSERT_EQ(requests[2].progress.state(),
            IndexerProgressState::IndexerProgressInitialized);
  EXPECT_EQ(requests[2].progress.initialized().origin,
            event_server.impl()->origin());
  EXPECT_EQ(requests[2].progress.initialized().contiguous_height, 1);
  EXPECT_EQ(db->durable_progress(), requests[2].progress);

  // Once answered caught up on this connection, the next pull sends the same
  // cursor in the CaughtUp state, asking the server to hold it. The durable
  // cursor stays Initialized.
  ASSERT_TRUE(
      event_server.impl()->wait_for_requests(4, std::chrono::seconds(5)));
  const std::vector<EventIndexerPullRequest> after_caught_up =
      event_server.impl()->requests();
  ASSERT_EQ(after_caught_up[3].progress.state(),
            IndexerProgressState::IndexerProgressCaughtUp);
  EXPECT_EQ(after_caught_up[3].progress.initialized(),
            requests[2].progress.initialized());
  EXPECT_EQ(db->durable_progress(), requests[2].progress);

  auto diagnostic = failures.lookup(event_server.impl()->failure_hash());
  ASSERT_TRUE(diagnostic.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by ASSERT.
  EXPECT_EQ(diagnostic.value().cause.conflict().code,
            DbConflictCode::ValueMismatch);
}

TEST(IndexerPullController,
     RealEventServerReplaysArchivedAndCurrentEpochsAndResumesAfterRestart)
{
  TmpDir event_dir;
  TmpDir indexer_dir;
  const std::filesystem::path indexer_path =
      std::filesystem::path(indexer_dir.directory()) / "indexer-db";
  ConsensusValue genesis{};
  genesis.proposal_header.block_height = 0;
  const ProposedTransaction archival_body = make_body(7);

  ConsensusValue archival;
  {
    EventRPCContext event(event_dir.directory());
    ASSERT_TRUE(event.reconcile_outbox_tip(0, genesis)().has_value());
    archival = commit_block(event, 1, 1, sha256(genesis), archival_body);
  }
  rewrite_outbox_protocol(event_dir.directory(), 1, "hogp/archival");
  ASSERT_TRUE(std::filesystem::remove(
      std::filesystem::path(event_dir.directory()) / "indexer-outbox" /
      IndexerOutboxStore::current_epoch_origin_filename()));
  write_epoch_origin(event_dir.directory(), "hogp/archival", 1, sha256(genesis),
                     0);

  ConsensusValue current_two;
  {
    EventRPCContext event(event_dir.directory());
    ASSERT_TRUE(event.reconcile_outbox_tip(1, archival)().has_value());
    current_two = commit_block(event, 2, 2, sha256(archival));
  }

  EventRPCContext event(event_dir.directory());
  ASSERT_TRUE(event.reconcile_outbox_tip(2, current_two)().has_value());
  EventIndexerServer event_server(event);
  const std::uint16_t event_port =
      event_server.start_server(x23::HostPort{"127.0.0.1", 0});
  const std::string event_addr =
      std::string(x23::HostPort{"127.0.0.1", event_port}.show());
  IndexerPullControllerOptions options;
  options.retry_delay = std::chrono::milliseconds(1);
  options.caught_up_poll_delay = std::chrono::milliseconds(1);

  {
    auto db = IndexDB::make_new(indexer_path);
    ASSERT_TRUE(db.has_value()) << db.error();
    RecentTxFailureCache failures;
    IndexerPullController controller(event_addr, *db, failures, options);
    controller.wait_until_caught_up();

    const IndexerProgress progress = db->durable_progress();
    ASSERT_EQ(progress.state(),
              IndexerProgressState::IndexerProgressInitialized);
    EXPECT_EQ(progress.initialized().contiguous_height, 2);
    EXPECT_EQ(progress.initialized().origin.epoch_sequence, 1UL);
    EXPECT_EQ(progress.initialized().origin.protocol, version::kHogdProtocol());
    auto record = db->get_tx_record(sha256(archival_body.signed_tx.tx));
    ASSERT_TRUE(record.has_value()) << record.error();
    EXPECT_EQ(record->height, 1);
    expect_xdr_equal(record->tx, archival_body);
    EXPECT_EQ(record->events.tx_hash, sha256(archival_body.signed_tx.tx));
    ASSERT_EQ(record->events.events.size(), 1UL);
    expect_xdr_equal(record->events.events.front(),
                     make_event(archival_body, 0xA1).events.front());
  }

  ConsensusValue current_three = commit_block(event, 3, 3, sha256(current_two));
  auto db = IndexDB::open(indexer_path);
  ASSERT_TRUE(db.has_value()) << db.error();
  RecentTxFailureCache failures;
  IndexerPullController controller(event_addr, *db, failures, options);
  controller.wait_until_caught_up();
  const IndexerProgress progress = db->durable_progress();
  ASSERT_EQ(progress.state(), IndexerProgressState::IndexerProgressInitialized);
  EXPECT_EQ(progress.initialized().contiguous_height, 3);
  EXPECT_EQ(progress.initialized().last_consensus_hash, sha256(current_three));
  auto record = db->get_tx_record(sha256(archival_body.signed_tx.tx));
  ASSERT_TRUE(record.has_value()) << record.error();
  EXPECT_EQ(record->height, 1);
}

// The deployed topology in one process: the indexer connects to a freshly
// reconciled event server and catches up at the genesis epoch boundary before
// any block exists, and blocks then commit while it sits in its caught-up
// poll loop. Every other test here replays an outbox that was committed
// before the controller connected (or while it was disconnected), so a pull
// loop that catches up once and then never ingests anything would still pass
// them (metrics_history#1061).
TEST(IndexerPullController, IngestsLiveCommitsAfterCatchingUpAtGenesis)
{
  TmpDir event_dir;
  TmpDir indexer_dir;
  ConsensusValue genesis{};
  genesis.proposal_header.block_height = 0;
  EventRPCContext event(event_dir.directory());
  ASSERT_TRUE(event.reconcile_outbox_tip(0, genesis)().has_value());
  EventIndexerServer event_server(event);
  const std::uint16_t event_port =
      event_server.start_server(x23::HostPort{"127.0.0.1", 0});

  auto db = IndexDB::make_new(std::filesystem::path(indexer_dir.directory()) /
                              "indexer-db");
  ASSERT_TRUE(db.has_value()) << db.error();
  RecentTxFailureCache failures;
  IndexerPullControllerOptions options;
  options.retry_delay = std::chrono::milliseconds(1);
  options.caught_up_poll_delay = std::chrono::milliseconds(1);
  IndexerPullController controller(
      std::string(x23::HostPort{"127.0.0.1", event_port}.show()), *db, failures,
      options);
  controller.wait_until_caught_up();
  EXPECT_EQ(*db->latest_block(), 0);

  // The first commit is the regression case: the caught-up poll loop must
  // pick it up on its own, not just find it on a later startup replay.
  const ProposedTransaction first_body = make_body(101);
  ConsensusValue tip = commit_block(event, 1, 1, sha256(genesis), first_body);
  ASSERT_TRUE(
      wait_for_condition([&] { return *db->latest_block() == BlockHeight{1}; },
                         std::chrono::seconds(5)))
      << "indexer never ingested the first live commit";

  // Keep committing without waiting per block, as the running network does.
  std::vector<ProposedTransaction> bodies{first_body};
  constexpr BlockHeight kLastHeight = 4;
  for (BlockHeight height = 2; height <= kLastHeight; ++height) {
    bodies.push_back(make_body(100 + static_cast<std::uint64_t>(height)));
    tip = commit_block(event, height, height, sha256(tip), bodies.back());
  }
  ASSERT_TRUE(
      wait_for_condition([&] { return *db->latest_block() == kLastHeight; },
                         std::chrono::seconds(5)))
      << "indexer stalled at block " << *db->latest_block();
  EXPECT_TRUE(controller.wait_until_caught_up_for(std::chrono::seconds(5)));

  const IndexerProgress progress = db->durable_progress();
  ASSERT_EQ(progress.state(), IndexerProgressState::IndexerProgressInitialized);
  EXPECT_EQ(progress.initialized().contiguous_height, kLastHeight);
  EXPECT_EQ(progress.initialized().last_consensus_hash, sha256(tip));
  for (BlockHeight height = 1; height <= kLastHeight; ++height) {
    const ProposedTransaction &body =
        bodies[static_cast<std::size_t>(height - 1)];
    auto record = db->get_tx_record(sha256(body.signed_tx.tx));
    ASSERT_TRUE(record.has_value()) << record.error();
    EXPECT_EQ(record->height, height);
    expect_xdr_equal(record->tx, body);
  }
}

TEST(IndexerPullController, ReconnectsAfterEventServerTransportLoss)
{
  TmpDir event_dir;
  TmpDir indexer_dir;
  ConsensusValue genesis{};
  genesis.proposal_header.block_height = 0;
  EventRPCContext event(event_dir.directory());
  ASSERT_TRUE(event.reconcile_outbox_tip(0, genesis)().has_value());
  ConsensusValue block_one = commit_block(event, 1, 1, sha256(genesis));

  auto event_server = std::make_unique<EventIndexerServer>(event);
  auto [event_port, event_listener] =
      event_server->bind_server(x23::HostPort{"127.0.0.1", 0});
  x23::UniqueFd replacement_listener(
      ::fcntl(event_listener.get(), F_DUPFD_CLOEXEC, 0));
  ASSERT_TRUE(replacement_listener);
  event_server->start_accepting(std::move(event_listener));
  const std::string event_addr =
      std::string(x23::HostPort{"127.0.0.1", event_port}.show());
  auto db = IndexDB::make_new(std::filesystem::path(indexer_dir.directory()) /
                              "indexer-db");
  ASSERT_TRUE(db.has_value()) << db.error();
  RecentTxFailureCache failures;
  IndexerPullControllerOptions options;
  options.retry_delay = std::chrono::milliseconds(1);
  options.caught_up_poll_delay = std::chrono::milliseconds(1);
  IndexerPullController controller(event_addr, *db, failures, options);
  controller.wait_until_caught_up();
  controller.mark_serving();
  EXPECT_NE(Health::instance().dump_to_string()().find("\"status\":\"ok\""),
            std::string::npos);

  event_server.reset();
  ASSERT_TRUE(wait_for_condition(
      [&] {
        return !controller.wait_until_caught_up_for(
            std::chrono::milliseconds(0));
      },
      std::chrono::seconds(5)));
  // Readiness and its reason come from one snapshot.
  ASSERT_TRUE(wait_for_condition(
      [&] {
        const OperatorStatus status = Health::instance().operator_status()();
        return status.readiness == OperatorReadiness::OPERATOR_NOT_READY &&
               std::string_view(status.readiness_detail) ==
                   "lost the event server connection";
      },
      std::chrono::seconds(5)))
      << Health::instance().dump_to_string()();
  ConsensusValue block_two = commit_block(event, 2, 2, sha256(block_one));
  event_server = std::make_unique<EventIndexerServer>(event);
  event_server->start_accepting(std::move(replacement_listener));

  ASSERT_TRUE(
      wait_for_condition([&] { return *db->latest_block() == BlockHeight{2}; },
                         std::chrono::seconds(5)));
  const IndexerProgress progress = db->durable_progress();
  ASSERT_EQ(progress.state(), IndexerProgressState::IndexerProgressInitialized);
  EXPECT_EQ(progress.initialized().last_consensus_hash, sha256(block_two));
  EXPECT_TRUE(controller.wait_until_caught_up_for(std::chrono::seconds(5)));
  EXPECT_NE(Health::instance().dump_to_string()().find("\"status\":\"ok\""),
            std::string::npos);
}

// A following indexer pulls each new block before it is caught up again. It
// stays ready through that; only losing the event server makes it not ready.
TEST(IndexerPullController, StaysReadyWhileFollowing)
{
  TmpDir event_dir;
  TmpDir indexer_dir;
  ConsensusValue genesis{};
  genesis.proposal_header.block_height = 0;
  EventRPCContext event(event_dir.directory());
  ASSERT_TRUE(event.reconcile_outbox_tip(0, genesis)().has_value());
  ConsensusValue tip = commit_block(event, 1, 1, sha256(genesis));
  EventIndexerServer event_server(event);
  const std::uint16_t event_port =
      event_server.start_server(x23::HostPort{"127.0.0.1", 0});
  auto db = IndexDB::make_new(std::filesystem::path(indexer_dir.directory()) /
                              "indexer-db");
  ASSERT_TRUE(db.has_value()) << db.error();
  RecentTxFailureCache failures;
  IndexerPullControllerOptions options;
  options.caught_up_poll_delay = std::chrono::milliseconds(1);
  IndexerPullController controller(
      std::string(x23::HostPort{"127.0.0.1", event_port}.show()), *db, failures,
      options);
  controller.wait_until_caught_up();
  // Caught up but not serving queries: still starting.
  const OperatorStatus before_serving = Health::instance().operator_status()();
  EXPECT_EQ(before_serving.readiness, OperatorReadiness::OPERATOR_STARTING);
  EXPECT_EQ(std::string_view(before_serving.readiness_detail),
            "not serving queries yet");
  controller.mark_serving();
  ASSERT_EQ(Health::instance().status()(), Health::Status::kOk);

  std::atomic<bool> left_ready = false;
  // No sleep between checks: the old per-block flip lasted microseconds.
  std::jthread watcher([&](const std::stop_token &stop) {
    while (!stop.stop_requested()) {
      if (Health::instance().status()() != Health::Status::kOk) {
        left_ready = true;
      }
    }
  });
  for (BlockHeight height = 2; height <= 5; ++height) {
    tip = commit_block(event, height, height, sha256(tip));
    ASSERT_TRUE(
        wait_for_condition([&] { return *db->latest_block() == height; },
                           std::chrono::seconds(5)));
  }
  watcher.request_stop();
  watcher.join();
  EXPECT_FALSE(left_ready);
}

// See mark_behind().
TEST(IndexerPullController, ReadyAgainOnFirstBlockAfterRecovery)
{
  TmpDir indexer_dir;
  auto db = IndexDB::make_new(std::filesystem::path(indexer_dir.directory()) /
                              "indexer-db");
  ASSERT_TRUE(db.has_value()) << db.error();
  RecentTxFailureCache failures;
  RpcServer<RecoveringPullRpc> event_server;
  const std::uint16_t event_port =
      event_server.start_server(x23::HostPort{"127.0.0.1", 0});
  x23::Defer release_server_calls(
      [&] { event_server.impl()->release(&event_server.cp_.pool_); });
  IndexerPullControllerOptions options;
  options.retry_delay = std::chrono::milliseconds(1);
  options.caught_up_poll_delay = std::chrono::milliseconds(1);
  IndexerPullController controller(
      std::string(x23::HostPort{"127.0.0.1", event_port}.show()), *db, failures,
      options);
  controller.mark_serving();

  // The held pull has started, so the indexer has applied the block and
  // nothing has changed its status since.
  ASSERT_TRUE(
      event_server.impl()->wait_for_calls(RecoveringPullRpc::kHeldCall + 1,
                                          std::chrono::seconds(5)));
  EXPECT_EQ(*db->latest_block(), IndexDB::kFirstOutboxBlockHeight);
  EXPECT_FALSE(
      controller.wait_until_caught_up_for(std::chrono::milliseconds(0)));
  const OperatorStatus status = Health::instance().operator_status()();
  EXPECT_EQ(status.readiness, OperatorReadiness::OPERATOR_READY);
  EXPECT_EQ(std::string_view(status.readiness_detail), "");
}

TEST(IndexerPullController, DestructionCancelsBlockedPull)
{
  TmpDir indexer_dir;
  auto db = IndexDB::make_new(std::filesystem::path(indexer_dir.directory()) /
                              "indexer-db");
  ASSERT_TRUE(db.has_value()) << db.error();
  RecentTxFailureCache failures;
  RpcServer<BlockingPullRpc> event_server;
  const std::uint16_t event_port =
      event_server.start_server(x23::HostPort{"127.0.0.1", 0});
  x23::Defer release_server_calls(
      [&] { event_server.impl()->release(&event_server.cp_.pool_); });
  IndexerPullControllerOptions options;
  auto controller = std::make_unique<IndexerPullController>(
      std::string(x23::HostPort{"127.0.0.1", event_port}.show()), *db, failures,
      options);
  ASSERT_TRUE(event_server.impl()->wait_for_calls(1, std::chrono::seconds(5)));
  EXPECT_FALSE(
      controller->wait_until_caught_up_for(std::chrono::milliseconds(20)));

  auto destroy = std::async(std::launch::async,
                            [controller = std::move(controller)]() mutable {
                              controller.reset();
                            });
  const bool cancelled =
      destroy.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
  event_server.impl()->release(&event_server.cp_.pool_);
  destroy.get();
  EXPECT_TRUE(cancelled);
}

} // namespace
} // namespace hogd
