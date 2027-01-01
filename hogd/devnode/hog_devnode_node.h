#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "genesis.hh"
#include "hogd/base/rpc_server.h"
#include "hogd/devnode/bootstrap_accounts.h"
#include "hogd/devnode/fake_coordinator.h"
#include "hogd/devnode/hog_devnode_tmp_dir.h"
#include "hogd/hog_auth/auth_server.h"
#include "hogd/hog_db/rpc_context.h"
#include "hogd/hog_db/rpc_from_auth.h"
#include "hogd/hog_db/rpc_from_exec.h"
#include "hogd/hog_db/rpc_from_gateway.h"
#include "hogd/hog_db/rpc_from_sched.h"
#include "hogd/hog_event/rpc_context.h"
#include "hogd/hog_event/rpc_from_exec.h"
#include "hogd/hog_event/rpc_from_indexer.h"
#include "hogd/hog_event/rpc_from_sched.h"
#include "hogd/hog_exec/interface/executor.h"
#include "hogd/hog_exec/interface/rpc_from_view_gateway.h"
#include "hogd/hog_indexer/db.h"
#include "hogd/hog_indexer/pull_controller.h"
#include "hogd/hog_indexer/recent_tx_failure_cache.h"
#include "hogd/hog_indexer/rpc_from_block_explorer.h"
#include "hogd/hog_mempool/age_store.h"
#include "hogd/hog_mempool/rpc_from_auth.h"
#include "hogd/hog_mempool/rpc_from_coord.h"
#include "hogd/hog_mempool/rpc_from_db.h"
#include "hogd/hog_mempool/rpc_from_event.h"
#include "hogd/hog_mempool/rpc_from_exec.h"
#include "hogd/hog_mempool/rpc_from_gateway.h"
#include "hogd/hog_mempool/shared.h"
#include "transaction.hh"
#include "x23/async.h"

namespace hogd {

class HogDevnodeNode {
public:
  // RAMDB maps this capacity but does not consume it as steady-state RSS.
  static constexpr std::size_t kDefaultRamDbBytes = 15UL * 1024 * 1024 * 1024;

  // Checks the data dir's bootstrap metadata against [bootstrap_config], then
  // opens and validates the persisted HogDB, before any service starts.
  static std::expected<HogDbDAO, std::string>
  open_storage(HogDevnodeDirectories const &dirs,
               std::optional<std::filesystem::path> const &data_dir,
               LocalBootstrapConfig const &bootstrap_config,
               NetworkHash const &network_hash, std::size_t ramdb_bytes,
               RamdbBackend storage_engine);

  // Starts every service on [db], from open_storage(), then recovers or
  // bootstraps the chain.
  static std::expected<std::unique_ptr<HogDevnodeNode>, std::string>
  start(std::string bind_host, std::uint16_t requested_scheduler_port,
        HogDevnodeDirectories directories, HogDbDAO db,
        LocalBootstrapConfig bootstrap_config,
        std::optional<std::filesystem::path> const &data_dir,
        NetworkHash network_hash);
  ~HogDevnodeNode();

  HogDevnodeNode(HogDevnodeNode const &) = delete;
  HogDevnodeNode &operator=(HogDevnodeNode const &) = delete;
  HogDevnodeNode(HogDevnodeNode &&) = delete;
  HogDevnodeNode &operator=(HogDevnodeNode &&) = delete;

  std::string const &bind_host() const { return bind_host_; }
  // Coordinator control-plane endpoint used by the local block driver.
  std::uint16_t scheduler_port() const { return mempool_coord_server_.port(); }
  // Public scheduler gateway endpoint used for transaction submission and
  // pending-state reads.
  std::uint16_t scheduler_gateway_port() const
  {
    return mempool_gateway_server_.port();
  }
  // Advertised in the runtime manifest as the `indexer` endpoint.
  std::uint16_t read_port() const
  {
    return indexer_block_explorer_server_->port();
  }
  // Advertised in the runtime manifest as the `dbGateway` endpoint.
  std::uint16_t gateway_port() const { return db_gateway_server_->port(); }
  // Advertised in the runtime manifest as the `viewGateway` endpoint.
  std::uint16_t view_gateway_port() const
  {
    return view_gateway_server_->port();
  }
  std::vector<BootstrapAccountMetadata> const &bootstrap_accounts() const
  {
    return bootstrap_accounts_;
  }
  LocalBootstrapConfig const &bootstrap_config() const
  {
    return bootstrap_config_;
  }
  GenesisConfiguration const &genesis_configuration() const
  {
    return genesis_configuration_;
  }
  bool recovered_existing_chain() const noexcept
  {
    return recovered_existing_chain_;
  }
  std::string const &runtime_dir() const { return dirs_.runtime.directory(); }

private:
  // ONC RPC single-fragment record limit; x23 cannot frame a larger message.
  static constexpr std::size_t kDevRpcMaxMessageSize = 0x7fffffff;

  HogDevnodeNode(std::string bind_host, HogDevnodeDirectories directories,
                 LocalBootstrapConfig bootstrap_config,
                 std::optional<std::filesystem::path> const &data_dir,
                 NetworkHash network_hash);

  std::expected<void, std::string>
  start_services(std::uint16_t requested_scheduler_port, HogDbDAO db);
  std::expected<void, std::string>
  init_db_backend(HogDbDAO db,
                  std::unique_ptr<sched_db_client_t> sched_db_client);
  void init_indexer_backend();
  void start_indexer_servers();
  std::expected<void, std::string> reconcile_event_outbox_with_recovered_tip();
  std::expected<void, std::string>
  validate_event_outbox_against_recovered_tip() const;
  std::expected<void, std::string> reconcile_indexer_with_recovered_tip();
  void start_indexer_pull();
  void register_db_with_mempool();
  void register_event_with_mempool();
  void register_auth_with_mempool();
  void register_executor_with_mempool();
  x23::Async<void> register_coordinator_with_mempool();
  std::expected<void, std::string> write_data_dir_metadata() const;
  std::expected<void, std::string>
  load_recovered_bootstrap_metadata(LocalBootstrapConfig const &config);
  x23::Async<std::expected<void, std::string>>
  materialize_bootstrap_accounts(LocalBootstrapConfig const &config);
  x23::Async<std::expected<void, std::string>>
  initialize_fresh_event_outbox_origin();
  void commit_initialization_batch(SignedTransactionBatch const &txs);
  std::expected<void, std::string> refresh_bootstrap_account_balances();
  void prepare_for_failed_start() noexcept;

  std::string bind_host_;
  const NetworkHash network_hash_;
  std::optional<std::filesystem::path> data_dir_;
  LocalBootstrapConfig bootstrap_config_;
  GenesisConfiguration genesis_configuration_;
  std::vector<BootstrapAccountMetadata> bootstrap_accounts_;
  bool recovered_existing_chain_ = false;
  // Set once start_services() succeeds; picks the destructor's teardown.
  bool started_ = false;

  // Declaration order matters: event_ctx_ borrows dirs_.event.directory(),
  // and the event RPC servers below borrow event_ctx_.
  HogDevnodeDirectories dirs_;
  std::unique_ptr<IndexDB> indexer_db_;
  // Declaration order matters: the indexer services below borrow
  // indexer_failure_cache_ by reference, so it must be declared before (and
  // thus outlive) them.
  RecentTxFailureCache indexer_failure_cache_;
  std::unique_ptr<RpcServer<IndexerBlockExplorerRpc>>
      indexer_block_explorer_server_;
  std::unique_ptr<RPCContext> ctx_;
  EventRPCContext event_ctx_;

  std::unique_ptr<HogDbExecutorServer> db_executor_server_;
  std::unique_ptr<HogDbSchedServer> db_scheduler_server_;
  std::unique_ptr<HogDbAuthServer> db_auth_server_;
  std::unique_ptr<HogDbGatewayServer> db_gateway_server_;
  std::unique_ptr<ViewGatewayServer> view_gateway_server_;

  EventMempoolServer event_sched_server_;
  EventExecServer event_exec_server_;
  // Declaration order keeps the pull endpoint and its borrowed state alive
  // until the controller has stopped and joined.
  EventIndexerServer event_indexer_server_;
  std::unique_ptr<IndexerPullController> indexer_pull_controller_;

  Executor executor_;

  RpcServer<DevCoordinatorSchedRpc> coordinator_sched_server_;

  // [mempool_auth_server_] invokes [MempoolCoordinatorRpc::auth_data_changed]
  // via the [this]-capturing callback the coordinator registers in
  // [finish_init()], and that callback broadcasts on the coordinator's
  // [auth_data_height_]. The coordinator is constructed from
  // [mempool_auth_server_->impl()], so it must be declared first and would
  // otherwise be destroyed last -- after the coordinator -- letting an
  // in-flight callback race the coordinator's destructor. Hold it behind a
  // pointer so failed-start cleanup can disconnect the coordinator's
  // callback and close this server before member destruction reaches the
  // coordinator. See [prepare_for_failed_start]. (The normal
  // ~HogDevnodeNode path instead drains DB forwards via the subscription
  // manager in [ctx_.reset()] before the coordinator disconnects the callback
  // during member destruction.)
  std::unique_ptr<RpcServer<MempoolAuthRpc>> mempool_auth_server_ =
      std::make_unique<RpcServer<MempoolAuthRpc>>();
  RpcServer<MempoolDbRpc> sched_db_server_;
  RpcServer<MempoolCoordinatorRpc> mempool_coord_server_ =
      RpcServer<MempoolCoordinatorRpc>(
          sched_db_server_->impl(), mempool_auth_server_->impl(), network_hash_,
          MempoolCoordinatorRpc::kDefaultMempoolTxSizeLimit,
          /*num_exec_shards=*/1,
          AgeStoreConfig{.path = data_dir_ ? (*data_dir_ / "scheduler").string()
                                           : std::string{}});
  MempoolGatewayServer mempool_gateway_server_{mempool_coord_server_.impl()};
  RpcServer<MempoolEventRpc> sched_event_server_;
  RpcServer<MempoolExecutorRpc> sched_exec_server_;

  std::unique_ptr<AuthServer> auth_server_;
  RpcServer<AuthDBRpc> auth_db_server_;
  RpcServer<AuthMempoolRpc> auth_mempool_server_;
};

} // namespace hogd
