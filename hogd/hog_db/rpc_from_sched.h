#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

// generated x23 headers
#include "db_sched.hh"
#include "genesis.hh"
#include "hogd/base/compiler.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/hog_db/block_id_manager.h"
#include "hogd/hog_db/block_tx.h"
#include "rpc_types.hh"
#include "types.hh"

#include "hogd/base/rpc_server.h"
#include "hogd/hog_db/rpc_context.h"
#include "hogd/hog_db/status.h"
#include "x23/async.h"

namespace hogd {

// Async server implementing the DbSched interface
class HogDbSchedRpc {
public:
  using rpc_service = DbSched1;

  // TODO(geoff): Some kind of check on ctx, to determine whether
  // the ledger has been initialized or do we have a truly empty database
  explicit HogDbSchedRpc(RPCContext &ctx) : ctx_(ctx)
  {
    if constexpr (is_debug_build()) {
      auto tip = ctx_.get_tip();
      if (tip.id != UINT64_MAX) {
        block_id_state_manager_.log_block_id_tip(tip.id);
      }
    }
  }

  static void dbsched_null() {}

  // The retired wire methods fail closed without touching RAMDB.
  static NativeTokenAgeResults
  dbsched_get_native_token_ages(const ContractAddressBatch &addresses)
  {
    NativeTokenAgeResults errors;
    errors.reserve(addresses.size());
    for (size_t i = 0; i < addresses.size(); ++i) {
      errors.emplace_back(DbSchedResult::DbSchedResultError);
    }
    return errors;
  }

  static DbSchedResult
  dbsched_write_native_token_ages(const NativeTokenAgeBatch & /*ages*/)
  {
    return DbSchedResult::DbSchedResultError;
  }

  DbBalancePageResult dbsched_get_balance_page(BlockHeight height,
                                               uint64_t remaining);

  DbAddressAuthDataBatchResult
  dbsched_get_address_auth_data(BlockID block_id,
                                const ContractAddressBatch &accounts);

  x23::Async<DbSchedResult> dbsched_create_snapshot(BlockID parent_id,
                                                    BlockID new_id,
                                                    BlockExecutionMode mode);

  x23::Async<DbBlockResult> dbsched_commit_snapshot(BlockID id,
                                                    ConsensusValue value);
  DbSchedResult dbsched_abandon_snapshot(BlockID id);
  DbBlockResult dbsched_close_snapshot(BlockID id);

  x23::Async<DbSchedResult>
  dbsched_load_genesis_configuration(GenesisConfiguration genesis_configuration,
                                     ConsensusValue value);

  static DbShardResult dbsched_shard_restore(BlockHeight height);

  DbTipResult dbsched_get_tip()
  {
    HogDbStatus<DbTip> ret = ctx_.get_db().read_dbtip();
    if (!ret) {
      return DbTipResult(DbSchedResult::DbSchedResultError);
    }
    DbTipResult result(DbSchedResult::DbSchedResultOK);
    result.db_tip() = *ret;
    return result;
  }

private:
  RPCContext &ctx_;
  // One startup scan at a time, guarded by ctx_.ramdb_write_pass_lock().
  std::vector<DbBalancePage> balance_pages_;
  BlockHeight scan_height_ = -1;

  std::conditional_t<is_debug_build(), BlockIDStateManager,
                     UncheckedBlockIDStateManager>
      block_id_state_manager_;

  // commit_block is a helper function that performs all the steps necessary to
  // commit.
  // There must be an active reference to the blocktx.  This active reference
  // should be the last reference that is open for the btx..
  HogDbStatus<void> commit_block(BlockID id, ConsensusValue value,
                                 PerThreadARC<BlockTX> *btx,
                                 const StorageLongHash &db_hash);
};
static_assert(is_DbSched1<HogDbSchedRpc *, x23::MaybeAsync>);

class HogDbSchedServer : public RpcServer<HogDbSchedRpc> {
public:
  explicit HogDbSchedServer(RPCContext &ctx) : RpcServer(ctx) {}
};

} // namespace hogd
