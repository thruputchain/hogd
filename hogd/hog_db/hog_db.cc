// hog_db.cc - handles initialization for hog_db

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <utility>

// XDR headers
#include "rpc_types.hh"
#include "sched_db.hh"
#include "types.hh"

#include "hogd/base/cli.h"
#include "hogd/base/coropoll.h"
#include "hogd/base/log.h"
#include "hogd/base/network.h"
#include "hogd/base/rpc_client.h"
#include "hogd/base/rpc_message_size.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h" // IWYU pragma: keep
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/native_token_age_reconciliation.h"
#include "hogd/hog_db/recover_to_height.h"
#include "hogd/hog_db/rpc_context.h"
#include "hogd/hog_db/rpc_from_auth.h"
#include "hogd/hog_db/rpc_from_exec.h"
#include "hogd/hog_db/rpc_from_gateway.h"
#include "hogd/hog_db/rpc_from_sched.h"
#include "hogd/hog_db/rust_ramdb.h"
#include "hogd/hog_db/startup_validation.h"
#include "hogd/hog_db/status.h"
#include "hogd/http/http.h"
#include "hogd/init.h"
#include "hogd/metrics/shared.h"
#include "hogd/ramdb/constants.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "hogd/version.h"
#include "x23/event.h"
#include "x23/rpc.h"
#include "x23/sockio.h"

namespace hogd {

namespace {

auto
create_sched_db_client(x23::CoroPoll &cp, const std::string &coordinator_addr)
{
  x23::HostPort host_port;
  if (!host_port.parse(coordinator_addr)) {
    panic("Invalid coordinator address: {}", coordinator_addr);
  }

  // Use the bulk message cap, matching the other bulk DB links (rpc_from_db,
  // rpc_from_coord, auth subscriptions) and the mempool server on this link.
  // A block's balance deltas go out as NativeTokensTransferredChunk records
  // that stay far below it (BackgroundCommitWorker::kMaxDeltasPerChunk).
  auto client = make_rpc_client<SchedDb1>(host_port, cp, /*retry=*/true,
                                          kBulkRpcMaxMessageSize)();
  if (!client) {
    panic("hog_db connect to coordinator failed: {}",
          client.error().error_code().message());
  }
  return std::make_unique<
      SchedDb1::client<x23::RpcStream<x23::RpcLogger>::ClientRef>>(
      std::move(*client));
}

int
hog_db_init(std::string_view path, size_t ram_bytes,
            const std::string *coordinator_addr, std::string_view bind_ip,
            uint16_t exec_port, uint16_t mempool_port, uint16_t auth_port,
            uint16_t gateway_port, uint16_t metrics_port,
            RamdbBackend storage_engine)
{
  Health::instance().set_role("db")();
  HttpServer metrics_server;
  add_health_metrics_routes(metrics_server);
  const uint16_t actual_metrics_port =
      metrics_server.start_server(make_bind_host_port(bind_ip, metrics_port));
  info("PORT hog_db.metrics={}", actual_metrics_port);

  info("hog_db storage engine: {}", ramdb_backend_name(storage_engine));

  // check the database's integrity and find the highest valid LSN.
  uint64_t torn_tail_bytes = 0;
  HogDbStatus<uint64_t> lsn =
      RAMDB::verify_recoverable(path, ram_bytes, &torn_tail_bytes,
                                storage_engine);
  if (!lsn) {
    critical("Database check failed: path '{}', {}", path, lsn.error());
    return EXIT_FAILURE;
  }
  if (torn_tail_bytes > 0) {
    warn(
        "database '{}' has {} bytes of torn WAL tail that open() will truncate",
        path, torn_tail_bytes);
  }
  info("database '{}' passed integrity check; current LSN is {}", path, *lsn);

  // create the database, loading up to the highest valid LSN.
  // TODO(abelay): When sharding is supported, this will become a separate step.
  HogDbStatus<RAMDB> ramdb =
      RAMDB::open_writable_at_verified_lsn(path, *lsn, ram_bytes, 0,
                                           kDiskLogFileThreshold,
                                           storage_engine);
  if (!ramdb) {
    critical("Could not create database: path '{}', {}", path, ramdb.error());
    return EXIT_FAILURE;
  }
  ramdb->register_metrics();

  // create the RPC context.
  HogDbDAO db_tmp(std::move(*ramdb));
  StorageLongHash db_hash = db_tmp.compute_full_db_hash();

  std::unique_ptr<SchedDb1::client<x23::RpcStream<x23::RpcLogger>::ClientRef>>
      sched_db_client;

  if (coordinator_addr) {
    sched_db_client =
        create_sched_db_client(default_coropoll(), *coordinator_addr);
  }
  else {
    warn("no coordinator address provided, skipping coordinator connection");
  }

  RPCContext ctx(std::move(db_tmp), std::move(sched_db_client));

  // load the tip metadata from the database (won't exist in a new database).
  HogDbStatus<DbTip> tip = ctx.get_db().read_dbtip();
  if (tip) {
    if (db_hash != tip->storage_long_hash) {
      critical("Root hash doesn't match DbTip");
      return EXIT_FAILURE;
    }
    HogDbStatus<StorageCostModel> cost_model = ctx.get_db().read_cost_model();
    if (!cost_model) {
      critical("Failed to read cost model: {}", cost_model.error());
      return EXIT_FAILURE;
    }
    // The state hash above covers no part of the chain configuration.
    if (!StartupValidation::tip_is_servable(ctx.get_db(), *tip, *cost_model)) {
      return EXIT_FAILURE;
    }
    ctx.set_tip(*tip);
    Health::instance().set_current_block_height(
        tip->value.proposal_header.block_height)();
    ctx.initialize_cost_model(*cost_model);
  }
  else {
    // Only an absent tip denotes a fresh database. Decode, type, and I/O
    // failures must never turn recovered state into a new genesis.
    if (tip.error().code() != HogDbCode::kNotFound) {
      critical("Failed to read recovered DbTip: {}", tip.error());
      return EXIT_FAILURE;
    }
    if (db_hash != StorageLongHash{}) {
      critical("Database has committed state but no DbTip");
      return EXIT_FAILURE;
    }
    ConsensusValue value{};
    value.proposal_header.block_height = -1;
    ctx.set_tip(DbTip{.id = std::numeric_limits<BlockTXID>::max(),
                      .storage_long_hash = {},
                      .value = std::move(value)});
    Health::instance().set_current_block_height(-1)();
  }

  // The state hash does not cover native-token age rows, so this also rejects
  // any in a fresh database, which has no balances.
  HogDbStatus<void> reconcile_status = reconcile_startup_native_token_ages(
      ctx.get_db(), ctx.get_tip().value.proposal_header.block_height);
  if (!reconcile_status.has_value()) {
    critical("Failed to reconcile startup native-token ages: {}",
             reconcile_status.error());
    return EXIT_FAILURE;
  }

  // start the executor server.
  info("starting executor server.");
  HogDbExecutorServer exec_server(ctx);
  const uint16_t actual_exec_port =
      exec_server.start_server(make_bind_host_port(bind_ip, exec_port));
  CHECK(actual_exec_port == exec_port || exec_port == 0);
  info("PORT hog_db.exec={}", actual_exec_port);

  // start the mempool server.
  info("starting mempool server.");
  HogDbSchedServer mempool_server(ctx);
  mempool_server.max_message_size_ = kBulkRpcMaxMessageSize;
  const uint16_t actual_mempool_port =
      mempool_server.start_server(make_bind_host_port(bind_ip, mempool_port));
  CHECK(actual_mempool_port == mempool_port || mempool_port == 0);
  info("PORT hog_db.mempool={}", actual_mempool_port);

  // start the auth server.
  info("starting auth server.");
  HogDbAuthServer auth_server(ctx);
  const uint16_t actual_auth_port =
      auth_server.start_server(make_bind_host_port(bind_ip, auth_port));
  CHECK(actual_auth_port == auth_port || auth_port == 0);
  info("PORT hog_db.auth={}", actual_auth_port);

  info("starting gateway server.");
  HogDbGatewayServer gateway_server(ctx);
  const uint16_t actual_gateway_port =
      gateway_server.start_server(make_bind_host_port(bind_ip, gateway_port));
  CHECK(actual_gateway_port == gateway_port || gateway_port == 0);
  info("PORT hog_db.gateway={}", actual_gateway_port);

  if (coordinator_addr) {
    auto const &client = ctx.get_sched_db_client();
    assert(client);

    const std::string exec_address =
        format_advertised_address(bind_ip, actual_exec_port);
    const std::string sched_address =
        format_advertised_address(bind_ip, actual_mempool_port);
    const std::string auth_address =
        format_advertised_address(bind_ip, actual_auth_port);
    ShardCard card{.protocol = version::kHogdProtocol(),
                   .upid = {},
                   .block_height = 0,
                   .identity = ctx.get_shard_identity(),
                   .address_for_exec = exec_address.c_str(),
                   .address_for_sched = sched_address.c_str(),
                   .address_for_auth = auth_address.c_str()};

    client->scheddb_intro_shard(card)();
  }

  // block forever
  Health::instance().set_status(Health::Status::kOk)();
  info("hog_db initialization complete.");
  std::promise<void>().get_future().wait();

  return EXIT_SUCCESS;
}

} // namespace

} // namespace hogd

namespace {

void
print_usage(char *argv[])
{
  std::println("usage: {} --db-path <path> --ram-bytes <bytes> "
               "--bind-ip <ip> [--coordinator-addr <host:port>] "
               "[--executor-port <port>] [--mempool-port <port>] "
               "[--auth-port <port>] [--gateway-port <port>] "
               "[--metrics-port <port>] [--recover-to-height <height>] "
               "[--storage-engine <cpp|rust>] "
               "[-h|--help] [--version]",
               argv[0]);
}

[[noreturn]] void
usage(char *argv[])
{
  print_usage(argv);
  exit(EXIT_FAILURE);
}

} // namespace

int
main(int argc, char *argv[]) // NOLINT(bugprone-exception-escape)
{
  if (hogd::help_requested(argc, argv)) {
    print_usage(argv);
    return EXIT_SUCCESS;
  }
  if (hogd::print_version_and_exit_if_requested(argc, argv)) {
    return EXIT_SUCCESS;
  }
  int ret = hogd::hogd_init(argc, argv);
  if (ret)
    return ret;
  hogd::info("starting hog_db!");

  std::string path;
  std::string bind_ip;
  std::string coordinator_addr_raw;
  std::optional<size_t> ram_bytes;
  uint16_t exec_port = 0;
  uint16_t mempool_port = 0;
  uint16_t auth_port = 0;
  uint16_t gateway_port = 0;
  uint16_t metrics_port = 0;
  std::optional<hogd::BlockHeight> recover_height;
  std::optional<hogd::RamdbBackend> storage_engine;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--metrics-port" && i + 1 < argc) {
      metrics_port =
          hogd::parse_port_arg("--metrics-port", argv[++i], argv, usage);
      continue;
    }
    if (arg == "--db-path" && i + 1 < argc) {
      path = argv[++i];
      continue;
    }
    if (arg == "--bind-ip" && i + 1 < argc) {
      bind_ip = argv[++i];
      continue;
    }
    if (arg == "--ram-bytes" && i + 1 < argc) {
      ram_bytes = hogd::parse_integer_arg<size_t>("--ram-bytes", argv[++i],
                                                  argv, usage, /*base=*/0);
      continue;
    }
    if (arg == "--coordinator-addr" && i + 1 < argc) {
      coordinator_addr_raw = argv[++i];
      continue;
    }
    if (arg == "--executor-port" && i + 1 < argc) {
      exec_port =
          hogd::parse_port_arg("--executor-port", argv[++i], argv, usage);
      continue;
    }
    if (arg == "--mempool-port" && i + 1 < argc) {
      mempool_port =
          hogd::parse_port_arg("--mempool-port", argv[++i], argv, usage);
      continue;
    }
    if (arg == "--auth-port" && i + 1 < argc) {
      auth_port = hogd::parse_port_arg("--auth-port", argv[++i], argv, usage);
      continue;
    }
    if (arg == "--gateway-port" && i + 1 < argc) {
      gateway_port =
          hogd::parse_port_arg("--gateway-port", argv[++i], argv, usage);
      continue;
    }
    if (arg == "--storage-engine" && i + 1 < argc) {
      auto parsed = hogd::parse_ramdb_backend(argv[++i]);
      if (!parsed.has_value()) {
        hogd::arg_error("--storage-engine must be 'cpp' or 'rust'", argv,
                        usage);
      }
      storage_engine = parsed;
      continue;
    }
    if (arg == "--recover-to-height" && i + 1 < argc) {
      recover_height =
          hogd::parse_integer_arg<hogd::BlockHeight>("--recover-to-height",
                                                     argv[++i], argv, usage);
      if (*recover_height < 0) {
        hogd::arg_error("--recover-to-height must not be negative", argv,
                        usage);
      }
      continue;
    }
    usage(argv);
  }

  if (path.empty() || bind_ip.empty() || !ram_bytes.has_value()) {
    usage(argv);
  }

  const std::string *coordinator_addr =
      coordinator_addr_raw.empty() ? nullptr : &coordinator_addr_raw;

  const hogd::RamdbBackend resolved_storage_engine =
      storage_engine.has_value() ? *storage_engine
                                 : hogd::default_ramdb_backend();

  if (recover_height &&
      !hogd::recover_to_height(path, *ram_bytes, *recover_height,
                               resolved_storage_engine)) {
    return EXIT_FAILURE;
  }

  return hogd::hog_db_init(path, *ram_bytes, coordinator_addr, bind_ip,
                           exec_port, mempool_port, auth_port, gateway_port,
                           metrics_port, resolved_storage_engine);
};
