#pragma once

#include <array>
#include <atomic>
#include <cassert>
#include <cstring>
#include <exception>
#include <format>
#include <limits>
#include <memory>
#include <semaphore>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <utility>

#include "address_auth.hh"
#include "built_contracts/contract_loader.h"
#include "contract.hh"
#include "db_sched.hh"
#include "hogd/base/log.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/test.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/container/merkle/merkle_trie.h"
#include "hogd/crypto/crypto.h"
#include "hogd/genesis/genesis_configuration.h"
#include "hogd/hog_auth/auth_server.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/native_token_age_reconciliation.h"
#include "hogd/hog_db/rpc_context.h"
#include "hogd/hog_db/rpc_from_auth.h"
#include "hogd/hog_db/rpc_from_exec.h"
#include "hogd/hog_db/rpc_from_sched.h"
#include "hogd/hog_db/status.h"
#include "hogd/hog_exec/interface/executor.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/test_util/test_event_aggregator.h"
#include "hogd/hog_mempool/rpc_from_auth.h"
#include "hogd/hog_mempool/rpc_from_coord.h"
#include "hogd/hog_mempool/rpc_from_db.h"
#include "hogd/hog_mempool/rpc_from_event.h"
#include "hogd/hog_mempool/rpc_from_exec.h"
#include "hogd/hog_mempool/shared.h"
#include "hogd/hog_mempool/test/coordinator.h"
#include "hogd/ramdb/db.h"
#include "hogd/ramdb/db_status.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "hogd/version.h"
#include "rpc_types.hh"
#include "sched_coord.hh"
#include "sched_db.hh"
#include "sched_event.hh"
#include "storage_cost.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/corosync.h"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {

// The mempool tests exercise native-token age accounting with transactions
// budgeting 5B gas each (txs.h), past the default max_tx_gas, so their chain
// states no cap.
inline NetworkConfig
mempool_test_network_config()
{
  NetworkConfig config = stock_network_config();
  NetworkConfigParams::set_param(config, ConfigParamID::kConfigParamMaxTxGas,
                                 std::numeric_limits<GasAmount>::max());
  return config;
}

constexpr ContractAddress
make_account_address(uint8_t i)
{
  ContractAddress
      addr{}; // Value initialization - zero-initializes all elements
  addr[0] = i;
  return addr;
}

class GatedAuthDBRpc : public AuthDBRpc {
public:
  x23::CoroFutex<bool> paused{false};

  x23::Async<bool> authdb_stage_snapshot_auth(BlockID id, BlockID parent,
                                              KeyChangeChunk chunk)
  {
    co_await paused.wait(true);
    co_return co_await AuthDBRpc::authdb_stage_snapshot_auth(id, parent,
                                                             std::move(chunk));
  }
};

class CountingAuthMempoolRpc : public AuthMempoolRpc {
public:
  std::atomic<size_t> committed{0};
  std::atomic<size_t> speculative{0};
  std::counting_semaphore<> snapshot_requests{0};
  std::atomic<bool> truncate_next_reply{false};

  x23::Async<AuthErrorCodeBatch>
  authmempool_verify_transactions(BlockHeight height,
                                  SignedTransactionBatch txs)
  {
    committed.fetch_add(txs.size());
    return AuthMempoolRpc::authmempool_verify_transactions(height,
                                                           std::move(txs));
  }

  x23::Async<AuthErrorCodeBatch>
  authmempool_verify_snapshot_transactions(SnapshotAuthParent parent,
                                           SignedTransactionBatch txs)
  {
    speculative.fetch_add(txs.size());
    auto verifying = AuthMempoolRpc::authmempool_verify_snapshot_transactions(
        parent, std::move(txs));
    snapshot_requests.release();
    auto results = co_await verifying;
    if (truncate_next_reply.exchange(false) && !results.empty())
      results.pop_back();
    co_return results;
  }
};

class MempoolTestInfra {
public:
  static constexpr NetworkHash kNetworkHash{};
  static constexpr std::string kAddress = "127.0.0.1";
  static constexpr std::array<ContractAddress, 4> kAccountAddresses =
      std::array{make_account_address(3), make_account_address(4),
                 make_account_address(5), make_account_address(6)};

  struct Options {
    bool skip_genesis_block = false;
    size_t mempool_tx_size_limit =
        MempoolCoordinatorRpc::kDefaultMempoolTxSizeLimit;
    // The network this stack runs as: what --network-hash is to the binaries.
    NetworkHash network_hash = kNetworkHash;
    // Database directory to open, or empty for a fresh temporary one. Pass a
    // directory that outlives the instance to restart a stack over the
    // database an earlier instance committed to.
    std::string db_directory;
  };

  // Brings up the whole stack and registers every subsystem with the mempool.
  // Throws when startup fails, e.g. [x23::XdrCallFailed] when the mempool
  // rejects the coordinator intro; the partially started stack is torn down.
  explicit MempoolTestInfra(const Options &options);

  MempoolTestInfra(bool skip_genesis_block = false,
                   size_t mempool_tx_size_limit =
                       MempoolCoordinatorRpc::kDefaultMempoolTxSizeLimit)
    : MempoolTestInfra(Options{.skip_genesis_block = skip_genesis_block,
                               .mempool_tx_size_limit = mempool_tx_size_limit})
  {}

  ~MempoolTestInfra()
  {
    // [sched_db_server_] sends RPCs to [db_scheduler_server_] (via the
    // scheduler). We reset the scheduler pointer in [sched_db_server_] before
    // we destruct [db_scheduler_server_] below so that [sched_db_server_]
    // does not send an RPC to a stopped server and then throw an exception
    // when the RPC fails.
    sched_db_server_.impl()->reset_scheduler()();
    // The scheduler sends RPCs to [db_scheduler_server_] in a detached
    // coroutine. It is important to call [Scheduler::shut_down()] before we
    // destroy [db_scheduler_server_] so that we wait for any detached
    // coroutines to complete. Otherwise, if we destroy [db_scheduler_server_]
    // first, the detached coroutines may attempt to send RPCs on an invalid
    // file descriptor, which will cause an exception to be thrown.
    mempool_coord_server_.impl()->scheduler()->shut_down();
    // mempool_coord_server_.shut_down();

    // TODO(jhumphri): Implement clean shutdown for all RPC servers.
    // We need to call [executor_.shut_down()] so that the [Executor]
    // destructor does not block.
    executor_.shut_down();

    // coordinator_sched_server_.shut_down();

    // event_exec_server_.shut_down();
    //  event_sched_server_.shut_down();

    db_auth_server_.reset();
    db_scheduler_server_.reset();
    db_executor_server_.reset();
    // [ctx_] holds an instance of [sched_db_client], so we need to destroy it
    // so that the [sched_db_client] is in turned destroyed and therefore does
    // not continue using the default coropoll.
    ctx_.reset();

    // sched_exec_server_.shut_down();
    // sched_event_server_.shut_down();
    // sched_db_server_.shut_down();
  }

  void set_native_tokens(const ContractAddress &account, int group,
                         BlockHeight age, uint128_t num_native_tokens)
  {
    CHECK_GE(group, 0);
    CHECK_LT(group, kNativeTokenAgeNumGroups);

    NativeTokenAge average;
    memset(&average, 0, sizeof(average));
    HogDbStatus<NativeTokenAge> res =
        get_db().read_address_average_native_token_age(account);
    if (res.has_value()) {
      average = *res;
    }

    average.address = account;
    average.average_ages[group] = age;
    average.num_native_tokens[group] = to_xdr(num_native_tokens);
    CHECK(
        get_db().write_address_average_native_token_age({average}).has_value());
  }

  void set_address_auth_data(const ContractAddress &account,
                             const AddressAuthData &auth_data)
  {
    CHECK(get_db().write_address_auth_data(account, auth_data).has_value());
  }

  x23::Async<void> register_auth_data_updates(BlockHeight height,
                                              KeyChangeBatch key_changes)
  {
    CHECK_PTR(auth_server_.get());
    return auth_server_->register_auth_data_updates(height,
                                                    std::move(key_changes));
  }

  void set_dbtip(const DbTip &db_tip)
  {
    CHECK(get_db().write_dbtip(db_tip).has_value());
    ctx_->set_tip(db_tip);
  }

  void deploy_built_contract_to_address(const ContractAddress &address,
                                        std::string_view artifact_filename)
  {
    std::shared_ptr<Contract> contract = load_rv32_contract(artifact_filename);
    auto bytes = x23::serialize(*contract);
    auto contract_hash = sha256(*contract);
    CHECK(
        get_db()
            .write_contract_code(contract_hash, std::as_bytes(std::span(bytes)))
            .has_value());
    CHECK(get_db()
              .write_address_metadata(
                  address,
                  DeployedContractHash{.hash = contract_hash,
                                       .contract_size =
                                           static_cast<uint32_t>(bytes.size()),
                                       .contract_type =
                                           contract->contract_type()})
              .has_value());
    CHECK(get_db()
              .write_address_auth_data(address, make_default_auth_data())
              .has_value());
    grant_initial_tokens_for_account(address);
  }

  void write_invalid_age(const ContractAddress &address, uint8_t row_type)
  {
    const auto key = make_address_key(address, Prefix::kNativeTokenAge);
    const std::array<std::byte, 1> truncated{};
    CHECK(get_db()
              .get_ramdb()
              .put(std::as_bytes(std::span(key)), row_type, truncated)
              .has_value());
  }

  HogDbStatus<int128_t> read_address_balance(const ContractAddress &address)
  {
    return get_db().read_address_balance(address);
  }

  HogDbStatus<NativeTokenAge>
  read_address_average_native_token_age(const ContractAddress &address)
  {
    return get_db().read_address_average_native_token_age(address);
  }

  // Mirrors the startup reconciliation hog-db and hog-devnode run; the stack
  // skips it because seeded accounts hold more scheduling tokens than balance.
  HogDbStatus<void> reconcile_native_token_ages_at_recovered_tip()
  {
    CHECK(ctx_->has_committed_tip());
    return reconcile_startup_native_token_ages(
        get_db(), ctx_->get_tip().value.proposal_header.block_height);
  }

  HogDbStatus<DeployedContractHash>
  read_address_metadata(const ContractAddress &address)
  {
    return get_db().read_address_metadata(address);
  }

  HogDbStatus<AddressAuthData>
  read_address_auth_data(const ContractAddress &address)
  {
    return get_db().read_address_auth_data(address);
  }

  HogDbStatus<ReplayCacheMetadata>
  read_address_replay_cache_meta(const ContractAddress &address)
  {
    return get_db().read_address_replay_cache_meta(address);
  }

  HogDbStatus<int128_t> read_nnint128(const ItemKey &key)
  {
    return get_db().read_nnint128(key);
  }

  RPCContext &db_context() { return *ctx_; }

  AuthServer &auth_server() { return *auth_server_; }

  x23::CoroFutex<bool> &pause_snapshot_delivery()
  {
    return auth_db_server_.impl()->paused;
  }

  CountingAuthMempoolRpc &auth_checks() { return *auth_mempool_server_.impl(); }

  // This getter is used by [auth_test.cc].
  MempoolCoordinatorRpc &mempool_coord_rpc()
  {
    // XXX should we return a shared_ptr?
    return *mempool_coord_server_->impl();
  }

  sched_coord_client_t mempool_coord_client()
  {
    auto client =
        create_client<SchedulerCoord1>(MempoolTestInfra::kAddress,
                                       mempool_coord_server_.port())();
    CHECK(client.has_value());
    return std::move(*client);
  }

  // This getter is used by [mempool_test.cc].
  CoordinatorSchedRpc &coord_sched_rpc()
  {
    return *coordinator_sched_server_->impl();
  }

  TestEventAggregatorSchedRpc &event_sched_rpc()
  {
    return *event_sched_server_->impl();
  }

  TestEventAggregator &event_aggregator() { return event_server_; }

  void register_runtime_after_genesis()
  {
    register_event_with_mempool();
    register_executor_with_mempool();
    mempool_coord_server_->impl()->finish_runtime_init()();
  }

  void register_event_only_after_genesis() { register_event_with_mempool(); }

  void register_executor_only_after_event()
  {
    register_executor_with_mempool();
  }

private:
  static constexpr std::string kTestContractFileName = "fibonacci.rv32a";
  static constexpr uint128_t kStorageTokenAmount = 1'000'000'000;
  static constexpr size_t kRamDbBytes = 15UL * 1024 * 1024 * 1024; // 20 GiB.

  static std::string make_address(const std::string &host, uint16_t port)
  {
    return std::format("{}:{}", host, port);
  }

  static AddressAuthData make_default_auth_data()
  {
    std::array<PublicKeyConfigOpt, kMaxSigners> public_keys;
    for (PublicKeyConfigOpt &public_key : public_keys) {
      public_key = nullptr;
    }

    return AddressAuthData{.public_keys = public_keys, .required_weight = 0};
  }

  void init_db_backend(std::unique_ptr<sched_db_client_t> sched_db_client)
  {
    // check the database's integrity and find the highest valid LSN.
    DBStatus<uint64_t> lsn = Database::check(db_directory_, kRamDbBytes);
    CHECK(lsn.has_value());
    info("database '{}' passed integrity check; current LSN is {}",
         db_directory_, *lsn);

    // create the database, loading up to the highest valid LSN.
    // TODO(abelay): When sharding is supported, this will become a separate
    // step.
    DBStatus<std::unique_ptr<Database>> ramdb =
        Database::open_lsn(db_directory_, *lsn, kRamDbBytes);
    CHECK(ramdb.has_value());

    auto db = HogDbDAO(RAMDB(std::move(*ramdb)));
    ctx_ =
        std::make_unique<RPCContext>(std::move(db), std::move(sched_db_client));
    if (ctx_->has_committed_tip()) {
      const auto model = ctx_->get_db().read_cost_model();
      CHECK(model.has_value());
      ctx_->initialize_cost_model(*model);
      return;
    }
    // Tests without genesis use placeholder execution parameters.
    ctx_->initialize_cost_model(StorageCostModel(StorageCostModelXdr{
        .ext = ExtensionPoint(0),
        .base_data_item_cost = 12000,
        .bytestring_cost_per_byte = 10,
        .base_contract_deployment_cost = 12000,
        .contract_deployment_cost_per_byte = 10,
    }));
    ctx_->set_network_config(mempool_test_network_config());
  }

  HogDbDAO &get_db()
  {
    assert(ctx_);
    return ctx_->get_db();
  }

  void init_contracts()
  {
    std::shared_ptr<Contract> contract =
        load_rv32_contract(kTestContractFileName);

    // Write contract to hog_db.
    auto bytes = x23::serialize(*contract);
    auto contract_hash = sha256(*contract);
    CHECK(
        get_db()
            .write_contract_code(contract_hash, std::as_bytes(std::span(bytes)))
            .has_value());

    for (const ContractAddress &address : kAccountAddresses) {
      // Write deployment.
      uint32_t contract_size = bytes.size();
      CHECK(
          get_db()
              .write_address_metadata(
                  address, DeployedContractHash{.hash = contract_hash,
                                                .contract_size = contract_size,
                                                .contract_type =
                                                    contract->contract_type()})
              .has_value());
      CHECK(get_db()
                .write_address_auth_data(address, make_default_auth_data())
                .has_value());
      grant_initial_tokens_for_account(address);
    }
  }

  void grant_initial_tokens_for_account(const ContractAddress &address)
  {
    static_assert(kStorageTokenAmount >= 0);

    CHECK(get_db()
              .write_address_balance(address, kStorageTokenAmount)
              .has_value());
    // TODO(jhumphri): Multiply by something other than 10. Or just give the
    // account unlimited native tokens with UINT128_MAX.
    set_native_tokens(address, /*group=*/kNativeTokenAgeGroupToSchedule,
                      /*age=*/0, /*num_native_tokens=*/5'000'000'000 * 10);
  }

  void register_db_with_mempool()
  {
    auto client =
        create_client<SchedDb1>(kAddress, sched_db_server_.port())().value();
    std::string exec_address =
        make_address(kAddress, db_executor_server_->port());
    std::string sched_address =
        make_address(kAddress, db_scheduler_server_->port());
    std::string auth_address = make_address(kAddress, db_auth_server_->port());
    client.scheddb_intro_shard({.protocol = version::kHogdProtocol(),
                                .block_height = 0,
                                .address_for_exec = exec_address.c_str(),
                                .address_for_sched = sched_address.c_str(),
                                .address_for_auth = auth_address.c_str()})();
  }

  void register_event_with_mempool()
  {
    auto client = create_client<SchedEvent1>(MempoolTestInfra::kAddress,
                                             sched_event_server_.port())()
                      .value();
    std::string exec_address =
        make_address(kAddress, event_exec_server_.port());
    std::string sched_address =
        make_address(kAddress, event_sched_server_->port());
    EventCard card{.protocol = version::kHogdProtocol(),
                   .upid = {},
                   .address_for_exec = exec_address.c_str(),
                   .address_for_sched = sched_address.c_str()};
    while (true) {
      auto prepared = client.schedevent_prepare_event(card)();
      if (prepared.outcome() == EventPrepareOutcome::EventPrepareNotReady) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        continue;
      }
      CHECK_EQ(prepared.outcome(), EventPrepareOutcome::EventPrepareOK);
      auto activated = client.schedevent_activate_event(prepared.snapshot())();
      CHECK_EQ(activated.outcome(), EventActivationOutcome::EventActivationOK);
      break;
    }
  }

  void register_auth_with_mempool()
  {
    sched_auth_client_t client =
        create_client<MempoolAuth1>(kAddress, mempool_auth_server_.port())()
            .value();
    AuthCard auth_card = {
        .protocol = version::kHogdProtocol(),
        .upid = {},
        .address_for_db =
            make_address(kAddress, auth_db_server_.port()).c_str(),
        .address_for_mempool =
            make_address(kAddress, auth_mempool_server_.port()).c_str()};
    auth_server_->set_mempool_client(std::move(client));
    auth_server_->subscribe_and_register(std::move(auth_card))();
  }

  void register_executor_with_mempool()
  {
    const sockaddr_storage coordinator_sockaddr =
        host_port_to_sockaddr(kAddress, sched_exec_server_.port());
    executor_.start(/*bind_ip=*/"127.0.0.1", /*self_port=*/0,
                    coordinator_sockaddr);
  }

  x23::Async<void> register_coordinator_with_mempool()
  {
    auto client = create_client<SchedulerCoord1>(MempoolTestInfra::kAddress,
                                                 mempool_coord_server_.port())()
                      .value();
    std::string coord_address =
        make_address(kAddress, coordinator_sched_server_.port());
    CoordCard card{.protocol = version::kHogdProtocol(),
                   .address_for_sched = coord_address.c_str()};
    CHECK_EQ(co_await client.schedulercoord_intro_coord(card),
             CoordinatorRegistrationOutcome::CoordinatorRegistrationOK);
  }

  // Tears down whatever startup reached before the constructor rethrows. The
  // destructor body never runs for a failed construction, so this covers what
  // member destruction alone cannot: the executor blocks in its destructor
  // until shut down, and a registered scheduler must stop before
  // [db_scheduler_server_] goes away.
  void prepare_for_failed_construction() noexcept;

  // The constructor body: starts every server and registers the subsystems.
  void start(const Options &options);

  // Various backend components required by the database.
  // The temporary directory is only created when [Options::db_directory] is
  // empty; otherwise the caller owns the directory.
  std::unique_ptr<TmpDir> owned_db_dir_;
  std::string db_directory_;
  std::unique_ptr<RPCContext> ctx_;

  // These hold references to ctx_, so they should be destroyed before ctx_.
  // The database server that the executor accesses.
  std::unique_ptr<HogDbExecutorServer> db_executor_server_;
  // The database server that the scheduler accesses.
  std::unique_ptr<HogDbSchedServer> db_scheduler_server_;
  // The database server that the authenticator accesses.
  std::unique_ptr<HogDbAuthServer> db_auth_server_;

  // The event server that the mempool accesses.
  TestEventAggregator event_server_;
  std::unique_ptr<TestEventAggregatorSchedServer> event_sched_server_ =
      std::make_unique<TestEventAggregatorSchedServer>(event_server_);
  TestEventAggregatorExecServer event_exec_server_ =
      TestEventAggregatorExecServer(event_server_);

  // The executor server.
  Executor executor_;

  // This is a fake coordinator server that the mempool notifies when txs
  // become vetted.
  RpcServer<CoordinatorSchedRpc> coordinator_sched_server_;

  // The mempool servers.
  // We keep the [mempool_coord_server_] declaration below the various
  // database-related declarations above so that it is destructed first. We want
  // the database RPC server and its backend to be running so that the mempool
  // can flush its cache.
  RpcServer<MempoolAuthRpc> mempool_auth_server_;
  RpcServer<MempoolDbRpc> sched_db_server_;
  RpcServer<MempoolCoordinatorRpc> mempool_coord_server_;
  RpcServer<MempoolEventRpc> sched_event_server_;
  RpcServer<MempoolExecutorRpc> sched_exec_server_;

  std::unique_ptr<AuthServer> auth_server_;
  RpcServer<GatedAuthDBRpc> auth_db_server_;
  RpcServer<CountingAuthMempoolRpc> auth_mempool_server_;
};

} // namespace hogd
