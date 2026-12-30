#include "hogd/test_ffi/db_context_wrapper.h"

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <format>
#include <memory>
#include <optional>
#include <string>

#include "auth_card.hh"
#include "auth_rpc.hh"
#include "consensus.hh"
#include "db_sched.hh"
#include "genesis.hh"
#include "hogd/base/log.h"
#include "hogd/base/rpc_client.h"
#include "hogd/base/rpc_message_size.h"
#include "hogd/genesis/genesis_configuration.h"
#include "hogd/hog_auth/auth_server.h"
#include "hogd/hog_auth/dbauth_client.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/event_server_proxy.h"
#include "hogd/hog_exec/runtime/item/database_proxy.h"
#include "hogd/hog_exec/runtime/item/storage_snapshot_cache.h"
#include "hogd/hog_mempool/config_hash.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "hogd/test_ffi/test_bindings.h"
#include "hogd/version.h"
#include "rpc_types.hh"
#include "storage_cost.hh"
#include "storage_item.hh"
#include "types.hh"
#include "x23/cpumap.h"
#include "x23/sockio.h"

namespace hogd {

namespace {
// TimePoint is Unix nanoseconds; system_clock's epoch is the Unix epoch on
// every platform this builds for.
TimePoint
wall_clock_timepoint()
{
  return static_cast<TimePoint>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

dbauth_client_t
make_dbauth_client(x23::HostPort const &hostport)
{
  auto client = make_rpc_client<DBAuth1>(hostport)();
  if (!client)
    panic("make_dbauth_client failed: {}",
          client.error().error_code().message());
  return std::move(*client);
}

} // namespace

DBContext::DBContext(StorageCostModelXdr const &cost_model,
                     NetworkHash network_hash,
                     Contract const &genesis_root_contract,
                     NetworkConfig const &network_config)
  : network_hash_(network_hash), db_proxy_(nullptr), snapshot_cache_(nullptr)
{
  db_proxy_ = std::make_unique<DatabaseProxy>(
      LocalMockDB{.read_port_number_ = hog_db_wrapper_.exec_port()});
  event_server_proxy_ = std::make_unique<EventServerProxy>(
      x23::HostPort{"localhost", event_exec_server_.start_server(0)},
      *x23::single_bucket_map);

  db_sched_client_ = make_srpc_client<DbSched1>(
      x23::HostPort{"localhost", hog_db_wrapper_.coord_port()}, false);

  x23::HostPort auth_port{"localhost", hog_db_wrapper_.auth_port()};
  auth_server_ = std::make_unique<AuthServer>(make_dbauth_client(auth_port),
                                              network_hash, 16);
  auth_db_server_->max_message_size_ = hogd::kBulkRpcMaxMessageSize;
  auth_db_server_->impl()->set_auth_server(*auth_server_);
  auth_db_server_.start_server(/*port=*/0);
  {
    std::string address_for_db =
        std::format("localhost:{}", auth_db_server_.port());
    std::string address_for_mempool = std::format("INVALID");
    AuthCard auth_card = {.protocol = version::kHogdProtocol(),
                          .upid = {},
                          .address_for_db = address_for_db.c_str(),
                          .address_for_mempool = address_for_mempool.c_str()};
    auth_server_->subscribe_to_auth_data_changes(auth_card)();
  }

  GenesisConfiguration genesis_configuration{.network_hash = network_hash,
                                             .storage_cost_model = cost_model,
                                             .network_config = network_config,
                                             .root_contract =
                                                 genesis_root_contract,
                                             .default_wallet =
                                                 native_default_wallet_hash()};
  ConsensusValue genesis_value{};
  genesis_value.proposal_header.block_height = 0;
  genesis_value.proposal_header.network_hash = network_hash;
  genesis_value.proposal_header.config_hash =
      compute_config_hash(genesis_configuration);
  auto res =
      db_sched_client_.dbsched_load_genesis_configuration(genesis_configuration,
                                                          genesis_value);
  if (res != DbSchedResult::DbSchedResultOK) {
    error("DBContext: dbsched_load_genesis_configuration failed");
    return;
  }

  initialized_ = advance_new_block() == kTestFFIErrorCodeNone;
}

BlockExecutionContext
DBContext::block_execution_context() const
{
  return BlockExecutionContext{
      .block_height = committed_height_ + 1,
      .block_timepoint = block_timepoint_,
  };
}

TestFFIErrorCode
DBContext::advance_new_block(BlockExecutionMode mode,
                             std::optional<TimePoint> block_timepoint)
{
  // Decided before anything is closed or committed: a refused advance must
  // leave the DB usable, not half-torn-down.
  const TimePoint next_timepoint =
      block_timepoint.value_or(wall_clock_timepoint());
  if (next_timepoint < block_timepoint_) {
    error("advance_new_block: block timepoint {} is earlier than the block it "
          "follows ({})",
          next_timepoint, block_timepoint_);
    return kTestFFIErrorCodeInvalidArgument;
  }

  if (current_block_id_ > 0) {
    auto res = db_sched_client_.dbsched_close_snapshot(current_block_id_);
    if (res.result() != DbSchedResult::DbSchedResultOK) {
      error("advance_new_block: dbsched_close_snapshot failed");
      return kTestFFIErrorCodeUnrecoverableError;
    }

    // block_timepoint_ still holds the outgoing block's value here; the new
    // block's is assigned below. Without this the committed header records 0
    // while the contracts in that block executed against something else, so
    // anything reading the block back disagrees with what ran in it.
    ConsensusValue value{};
    value.proposal_header.block_height = committed_height_ + 1;
    value.proposal_header.network_hash = network_hash_;
    value.proposal_header.block_timepoint = block_timepoint_;
    res = db_sched_client_.dbsched_commit_snapshot(current_block_id_, value);
    if (res.result() != DbSchedResult::DbSchedResultOK) {
      error("advance_new_block: dbsched_commit_block failed");
      return kTestFFIErrorCodeUnrecoverableError;
    }
    committed_height_++;

    event_server_.close_block(current_block_id_, current_block_id_)();
  }

  auto res =
      db_sched_client_.dbsched_create_snapshot(current_block_id_,
                                               current_block_id_ + 1, mode);
  if (res != DbSchedResult::DbSchedResultOK) {
    error("advance_new_block: dbsched_open_snapshot failed");
    return kTestFFIErrorCodeUnrecoverableError;
  }

  current_block_id_++;
  block_timepoint_ = next_timepoint;
  snapshot_cache_ =
      std::make_unique<StorageSnapshotCache>(current_block_id_,
                                             block_execution_context(),
                                             *db_proxy_);
  // Blocking is legal here: the FFI entrypoint is not an x23 ThreadPool
  // worker, which Async::operator() asserts.
  auto load_res = snapshot_cache_->load_db_tip()();
  if (!load_res.has_value()) {
    error("advance_new_block: load_db_tip failed");
    return kTestFFIErrorCodeUnrecoverableError;
  }
  event_server_.open_block(current_block_id_)();
  return kTestFFIErrorCodeNone;
}

SystemStatus<std::optional<WireStorageItem>>
DBContext::get_snapshot_item(AddressAndKey const &addrkey)
{
  return db_proxy_->get_snapshot_item(current_block_id_, addrkey)();
}

} // namespace hogd
