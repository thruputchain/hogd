#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "consensus.hh"
#include "event_rpc.hh"
#include "hogd/base/daemon_process_test.h"
#include "hogd/base/json.h"
#include "hogd/base/log.h"
#include "hogd/base/rpc_client.h"
#include "hogd/base/test.h"
#include "hogd/base/xdr_util.h"
#include "hogd/container/merkle/outbound_tree.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_event/rpc_context.h"
#include "hogd/hog_event/rpc_from_indexer.h"
#include "hogd/hog_event/rpc_from_sched.h"
#include "hogd/hog_indexer/db.h"
#include "hogd/hog_indexer/status.h"
#include "hogd/http/http_test.h"
#include "hogd/xdr/indexer_payload_validation.h"
#include "indexer.hh"
#include "operator.hh"
#include "pagination.hh"
#include "proposal.hh"
#include "proposal_hash.h"
#include "rpc_types.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/rpc_msg.hh"
#include "x23/serialize.h"
#include "x23/vec.h"

#ifndef HOG_INDEXER_BINARY
#error "HOG_INDEXER_BINARY must be defined by CMake"
#endif

namespace hogd {
namespace {

ProposalTxs
empty_proposal_txs()
{
  SignedTransactionHashBatch signed_hashes;
  x23::XdrVec<NondeterministicProposalData> nondeterministic_data;
  ProposalTxs proposal_txs;
  CHECK(append_to_parallel_batch(signed_hashes, proposal_txs.signed_hash)()
            .has_value());
  CHECK(append_to_parallel_batch(nondeterministic_data,
                                 proposal_txs.nondeterministic_data)()
            .has_value());
  return proposal_txs;
}

ConsensusValue
make_consensus_value(BlockHeight height, SHA256Hash event_root)
{
  ProposalTxs proposal_txs = empty_proposal_txs();
  ConsensusValue value{};
  value.proposal_header.block_height = height;
  value.proposal_header.events_hash = event_root;
  auto txs_root = compute_indexer_txs_root(/*tx_bodies=*/{});
  CHECK(txs_root.has_value());
  value.proposal_header.txs_hash = *txs_root;
  value.proposal_header.outbound_hash = OutboundTree().root_hash(1);
  value.proposal_txs_hash = proposal_txs_compatibility_hash(proposal_txs);
  return value;
}

ConsensusValue
commit_empty_block(EventRPCContext &ctx, BlockID block_id, BlockHeight height,
                   ConsensusValueHash prev_hash)
{
  EventMempoolRpc rpc(ctx);
  CHECK_EQ(rpc.eventsched_open_block(block_id)(), RPCError::kRPCNone);
  EventBlockResult closed = rpc.eventsched_close_block(block_id, height)();
  CHECK_EQ(closed.error(), RPCError::kRPCNone);
  ConsensusValue value =
      make_consensus_value(height, closed.roots().events_hash);
  value.prev_hash = std::move(prev_hash);
  CHECK_EQ(rpc.eventsched_commit_block(block_id, value)(), RPCError::kRPCNone);
  return value;
}

std::expected<BlockHeight, std::string>
query_latest_block(std::uint16_t port)
{
  auto client =
      make_rpc_client<IndexerBlockExplorer1>(x23::HostPort{"127.0.0.1", port},
                                             /*retry=*/true)();
  if (!client.has_value()) {
    return std::unexpected(
        std::format("indexer block-explorer connect failed: {}",
                    client.error().error_code().message()));
  }
  AddressTransactionQuery query{};
  query.order = IterationOrder::IterationOrderAscending;
  query.anchor.kind(BlockAnchorKind::AnchorAtBeginning);
  TransactionRefPageResult result =
      client->get_transactions_by_address(query)();
  if (result.outcome() != IndexerQueryOutcome::IndexerQueryOk) {
    return std::unexpected(std::format("indexer page query failed: outcome {}",
                                       static_cast<int>(result.outcome())));
  }
  return result.page().latest_block;
}

std::expected<OperatorStatus, std::string>
query_operator_status(std::uint16_t port)
{
  // No retry: the listener is bound before its port is logged.
  auto client = make_rpc_client<Operator1>(x23::HostPort{"127.0.0.1", port})();
  if (!client.has_value()) {
    return std::unexpected(std::format("indexer operator connect failed: {}",
                                       client.error().error_code().message()));
  }
  return client->operator_status()();
}

// Returns the whole HTTP response: status line, headers, and body.
std::string
http_get(std::uint16_t port, std::string_view path)
{
  return request(port, std::format("GET {} HTTP/1.1\r\nHost: localhost\r\n\r\n",
                                   path));
}

json::Value
health_json(std::uint16_t port)
{
  const std::string response = http_get(port, "/health");
  const std::size_t body = response.find("\r\n\r\n");
  CHECK(body != std::string::npos);
  auto parsed = json::parse(response.substr(body + 4));
  CHECK(parsed.has_value());
  return std::move(*parsed);
}

TEST(HogIndexerProcess, BlockLookupNotReadyIsATransportError)
{
  TmpDir event_dir;
  TmpDir indexer_dir;
  ConsensusValue genesis{};
  EventRPCContext event(event_dir.directory());
  ASSERT_TRUE(event.reconcile_outbox_tip(0, genesis)().has_value());
  EventIndexerServer event_server(event);
  const auto port = event_server.start_server(x23::HostPort{"127.0.0.1", 0});
  const std::string address =
      std::string(x23::HostPort{"127.0.0.1", port}.show());
  auto indexer = DaemonProcess::start(
      HOG_INDEXER_BINARY,
      {"--event-addr", address, "--db-path",
       (std::filesystem::path(indexer_dir.directory()) / "indexer-db").string(),
       "--bind-ip", "127.0.0.1", "--block-explorer-port", "0", "--metrics-port",
       "0"});
  ASSERT_TRUE(indexer) << indexer.error();
  ASSERT_TRUE(
      indexer->wait_until_log_contains("indexer initialization complete."));
  const auto explorer_port = indexer->require_port("indexer.block_explorer");
  ASSERT_TRUE(explorer_port) << explorer_port.error();
  auto client = make_rpc_client<IndexerBlockExplorer1>(
      x23::HostPort{"127.0.0.1", *explorer_port}, /*retry=*/true)();
  ASSERT_TRUE(client);
  x23::rpc_msg reply;
  IndexerBlockExplorer1::try_client<decltype(client->__send_call),
                                    x23::rpc_msg *>
      checked_client{client->__send_call};
  const auto lookup =
      checked_client.get_block_by_height(BlockHeight{1}, &reply)();
  ASSERT_FALSE(lookup) << "not-ready lookup returned a successful RPC reply";
  ASSERT_EQ(lookup.error(), x23::XdrErrorCode::kRpcFailed);
  ASSERT_EQ(reply.body.rbody().stat(), x23::reply_stat::MSG_ACCEPTED);
  EXPECT_EQ(reply.body.rbody().areply().reply_data.stat(),
            x23::accept_stat::SYSTEM_ERR);
  BlockTransactionQuery query{};
  query.height = 1;
  EXPECT_EQ(client->get_transactions_by_block(query)().outcome(),
            IndexerQueryOutcome::IndexerQueryNotReady);
}

TEST(HogIndexerProcess, RecoversAfterUncleanKillAndResumesPull)
{
  TmpDir event_dir;
  TmpDir indexer_dir;
  const std::filesystem::path indexer_path =
      std::filesystem::path(indexer_dir.directory()) / "indexer-db";

  ConsensusValue genesis{};
  genesis.proposal_header.block_height = 0;
  EventRPCContext event(event_dir.directory());
  ASSERT_TRUE(event.reconcile_outbox_tip(0, genesis)().has_value());
  EventIndexerServer event_server(event);
  const std::uint16_t event_port =
      event_server.start_server(x23::HostPort{"127.0.0.1", 0});
  const std::string event_addr =
      std::string(x23::HostPort{"127.0.0.1", event_port}.show());
  ConsensusValue block_one = commit_empty_block(event, 1, 1, sha256(genesis));

  {
    auto indexer =
        DaemonProcess::start(HOG_INDEXER_BINARY,
                             {"--event-addr", event_addr, "--db-path",
                              indexer_path.string(), "--bind-ip", "127.0.0.1",
                              "--block-explorer-port", "0", "--metrics-port",
                              "0"});
    ASSERT_TRUE(indexer) << indexer.error();
    ASSERT_TRUE(
        indexer->wait_until_log_contains("indexer initialization complete."));
    const auto explorer_port = indexer->require_port("indexer.block_explorer");
    ASSERT_TRUE(explorer_port) << explorer_port.error();
    const auto latest = query_latest_block(*explorer_port);
    ASSERT_TRUE(latest) << latest.error();
    EXPECT_EQ(*latest, 1);

    auto client = make_rpc_client<IndexerBlockExplorer1>(
        x23::HostPort{"127.0.0.1", *explorer_port}, /*retry=*/true)();
    ASSERT_TRUE(client);
    auto found = client->get_block_by_height(1)();
    ASSERT_EQ(found.outcome(), BlockLookupOutcome::BlockFound);
    EXPECT_EQ(sha256(found.block().value), sha256(block_one));

    ASSERT_TRUE(indexer->kill_unclean());
  }

  {
    auto db = IndexDB::open(indexer_path);
    ASSERT_TRUE(db.has_value()) << db.error();
    const IndexerStatus<BlockHeight> height = db->latest_block();
    ASSERT_TRUE(height.has_value()) << height.error();
    EXPECT_EQ(*height, 1);
    const IndexerProgress progress = db->durable_progress();
    ASSERT_EQ(progress.state(),
              IndexerProgressState::IndexerProgressInitialized);
    EXPECT_EQ(progress.initialized().contiguous_height, 1);
    EXPECT_EQ(progress.initialized().last_consensus_hash, sha256(block_one));
  }

  std::ignore = commit_empty_block(event, 2, 2, sha256(block_one));

  auto restarted =
      DaemonProcess::start(HOG_INDEXER_BINARY,
                           {"--event-addr", event_addr, "--db-path",
                            indexer_path.string(), "--bind-ip", "127.0.0.1",
                            "--block-explorer-port", "0", "--metrics-port",
                            "0"});
  ASSERT_TRUE(restarted) << restarted.error();
  ASSERT_TRUE(
      restarted->wait_until_log_contains("indexer initialization complete."));
  const auto explorer_port = restarted->require_port("indexer.block_explorer");
  ASSERT_TRUE(explorer_port) << explorer_port.error();
  const auto latest = query_latest_block(*explorer_port);
  ASSERT_TRUE(latest) << latest.error();
  EXPECT_EQ(*latest, 2);

  auto client = make_rpc_client<IndexerBlockExplorer1>(
      x23::HostPort{"127.0.0.1", *explorer_port}, /*retry=*/true)();
  ASSERT_TRUE(client);
  auto found = client->get_block_by_height(1)();
  ASSERT_EQ(found.outcome(), BlockLookupOutcome::BlockFound);
  EXPECT_EQ(sha256(found.block().value), sha256(block_one));
  EXPECT_EQ(client->get_block_by_height(0)().outcome(),
            BlockLookupOutcome::BlockNotFound);
  BlockTransactionQuery query{};
  query.height = 1;
  query.order = IterationOrder::IterationOrderAscending;
  auto refs = client->get_transactions_by_block(query)();
  ASSERT_EQ(refs.outcome(), IndexerQueryOutcome::IndexerQueryOk);
  EXPECT_TRUE(refs.page().refs.empty());
  EXPECT_TRUE(refs.page().cursor.empty());
  EXPECT_EQ(refs.page().oldest_block, 1);
  EXPECT_EQ(refs.page().latest_block, 2);

  ASSERT_TRUE(restarted->kill_unclean());
}

// The operator listener opens before startup replay, so a replay that cannot
// finish reads as STARTING, not as a refused connection.
TEST(HogIndexerProcess, OperatorStatusIsStartingBeforeCatchUp)
{
  TmpDir indexer_dir;
  // Nothing listens on port 1, so the indexer never finishes replay.
  auto indexer = DaemonProcess::start(
      HOG_INDEXER_BINARY,
      {"--event-addr", "127.0.0.1:1", "--db-path",
       (std::filesystem::path(indexer_dir.directory()) / "indexer-db").string(),
       "--bind-ip", "127.0.0.1", "--block-explorer-port", "0", "--metrics-port",
       "0", "--operator-port", "0"});
  ASSERT_TRUE(indexer) << indexer.error();
  ASSERT_TRUE(indexer->wait_until_log_contains("PORT indexer.operator="));
  const auto operator_port = indexer->require_port("indexer.operator");
  ASSERT_TRUE(operator_port) << operator_port.error();
  const auto metrics_port = indexer->require_port("indexer.metrics");
  ASSERT_TRUE(metrics_port) << metrics_port.error();

  // The listener opens before the DB and the pull controller, so wait for the
  // controller to set its reason.
  std::expected<OperatorStatus, std::string> status;
  ASSERT_TRUE(wait_for_condition(
      [&] {
        status = query_operator_status(*operator_port);
        return !status || !status->readiness_detail.empty();
      },
      std::chrono::seconds(10)));
  ASSERT_TRUE(status) << status.error();
  EXPECT_EQ(std::string_view(status->role), "indexer");
  EXPECT_EQ(status->readiness, OperatorReadiness::OPERATOR_STARTING);
  EXPECT_EQ(std::string_view(status->readiness_detail),
            "connecting to the event server");

  const json::Value health = health_json(*metrics_port);
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  EXPECT_EQ(*health.find("readiness")->as_string(), "starting");
  EXPECT_EQ(*health.find("role")->as_string(), "indexer");
  // NOLINTEND(bugprone-unchecked-optional-access)
  EXPECT_NE(http_get(*metrics_port, "/readyz")
                .find("HTTP/1.1 503 Service Unavailable\r\n"),
            std::string::npos);
  const auto explorer_port = indexer->require_port("indexer.block_explorer");
  ASSERT_FALSE(explorer_port);
  EXPECT_TRUE(explorer_port.error().starts_with("missing"))
      << explorer_port.error();
}

// The x23 reply, /health, and the metrics gauge report one height.
TEST(HogIndexerProcess, OperatorStatusHealthAndMetricsAgree)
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
  ConsensusValue block_one = commit_empty_block(event, 1, 1, sha256(genesis));
  std::ignore = commit_empty_block(event, 2, 2, sha256(block_one));

  auto indexer = DaemonProcess::start(
      HOG_INDEXER_BINARY,
      {"--event-addr",
       std::string(x23::HostPort{"127.0.0.1", event_port}.show()), "--db-path",
       (std::filesystem::path(indexer_dir.directory()) / "indexer-db").string(),
       "--bind-ip", "127.0.0.1", "--block-explorer-port", "0", "--metrics-port",
       "0", "--operator-port", "0"});
  ASSERT_TRUE(indexer) << indexer.error();
  ASSERT_TRUE(
      indexer->wait_until_log_contains("indexer initialization complete."));
  const auto operator_port = indexer->require_port("indexer.operator");
  ASSERT_TRUE(operator_port) << operator_port.error();
  const auto metrics_port = indexer->require_port("indexer.metrics");
  ASSERT_TRUE(metrics_port) << metrics_port.error();

  const auto status = query_operator_status(*operator_port);
  ASSERT_TRUE(status) << status.error();
  EXPECT_EQ(status->readiness, OperatorReadiness::OPERATOR_READY);
  EXPECT_TRUE(status->readiness_detail.empty());
  ASSERT_EQ(status->positions.size(), 1U);
  EXPECT_EQ(std::string_view(status->positions[0].name), "indexed");
  EXPECT_EQ(status->positions[0].height, 2);

  const json::Value health = health_json(*metrics_port);
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  EXPECT_EQ(*health.find("readiness")->as_string(), "ready");
  EXPECT_EQ(*health.find("current_block_height")->as_integer(), 2);
  const json::Value &position = health.find("positions")->as_array()[0];
  EXPECT_EQ(*position.find("name")->as_string(), "indexed");
  EXPECT_EQ(*position.find("height")->as_integer(), 2);
  // NOLINTEND(bugprone-unchecked-optional-access)

  EXPECT_NE(http_get(*metrics_port, "/metrics")
                .find("\nindexer_contiguous_height 2\n"),
            std::string::npos);
  EXPECT_NE(http_get(*metrics_port, "/readyz").find("HTTP/1.1 200 OK\r\n"),
            std::string::npos);
}

} // namespace
} // namespace hogd
