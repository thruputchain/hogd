// rpc_from_sched.cc - handles RPC messages from the scheduler.

#include "hogd/hog_db/rpc_from_sched.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <span>
#include <utility>

// generated x23 headers
#include "address_auth.hh"
#include "consensus.hh"
#include "contract.hh"
#include "db_sched.hh"
#include "genesis.hh"
#include "storage_item.hh"

#include "hogd/base/compiler.h"
#include "hogd/base/coropoll.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/rpc_message_size.h"
#include "hogd/base/string.h"
#include "hogd/hog_exec/common/limits.h"
#include "hogd/hog_exec/runtime/rv32/program.h"
#include "hogd/hog_mempool/config_hash.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "rpc_types.hh"
#include "types.hh"

#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/base/xdr_util.h" // IWYU pragma: keep
#include "hogd/container/merkle/hex_array.h"
#include "hogd/crypto/crypto.h"
#include "hogd/genesis/genesis_configuration.h"
#include "hogd/genesis/genesis_constants.h"
#include "hogd/hog_db/block_tx.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/invoke_tx.h"
#include "hogd/hog_db/rpc_context.h"
#include "hogd/hog_db/status.h"
#include "hogd/metrics/health.h"
#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/corosync.h"
#include "x23/threadpool.h"
#include "x23/vec.h"

namespace hogd {

namespace {

template<typename T>
DbSchedResult
to_db_result(HogDbStatus<T> ret)
{
  // TODO(abelay): the RPC error codes ought to be the same as or similar to
  // HogDbStatus; the current ones don't capture the range of possible errors.
  if (!ret) {
    error("to_db_result error: {}", ret.error());
    return DbSchedResult::DbSchedResultError;
  }
  return DbSchedResult::DbSchedResultOK;
}

} // namespace

NativeTokenAgeResults
HogDbSchedRpc::dbsched_get_native_token_ages(
    const ContractAddressBatch &addresses)
{
  HogDbDAO &db = ctx_.get_db();
  NativeTokenAgeResults ret;
  ret.reserve(addresses.size());

  for (const ContractAddress &address : addresses) {
    HogDbStatus<NativeTokenAge> status =
        db.read_address_average_native_token_age(address);
    if (status) {
      ret.emplace_back(DbSchedResult::DbSchedResultOK);
      ret.back().native_token_age() = status.value();
      continue;
    }

    // Each balance has a matching age record. Startup reconciliation checks
    // that both records exist before serving reads.
    if (status.error() == HogDbCode::kNotFound) {
      ret.emplace_back(DbSchedResult::DbSchedResultUnfunded);
      continue;
    }
    warn("Failed to read native-token age for address {}: {}",
         HexArray(address).str(), status.error());
    ret.emplace_back(DbSchedResult::DbSchedResultError);
  }
  return ret;
}

x23::Async<DbSchedResult>
HogDbSchedRpc::dbsched_write_native_token_ages(NativeTokenAgeBatch ages)
{
  x23::CoroGuard write_pass;
  co_await write_pass(ctx_.ramdb_write_pass_lock());
  HogDbDAO &db = ctx_.get_db();
  for (const NativeTokenAge &age : ages) {
    if (!db.write_address_average_native_token_age(age)) {
      co_return DbSchedResult::DbSchedResultError;
    }
  }
  co_return DbSchedResult::DbSchedResultOK;
}

DbAddressAuthDataBatchResult
HogDbSchedRpc::dbsched_get_address_auth_data(
    BlockID block_id, const ContractAddressBatch &accounts)
{
  const auto tip = ctx_.get_tip();
  if (tip.id != block_id || !ctx_.has_committed_tip(tip))
    return DbAddressAuthDataBatchResult(DbSchedResult::DbSchedResultError);

  DbAddressAuthDataBatchResult ret(DbSchedResult::DbSchedResultOK);
  ret.address_auth_data_batch().reserve(accounts.size());
  for (const ContractAddress &account : accounts) {
    auto row = ctx_.get_db().read_address_auth_data(account);
    if (!row || row->last_written_height < 0 ||
        row->last_written_height > tip.value.proposal_header.block_height)
      return DbAddressAuthDataBatchResult(DbSchedResult::DbSchedResultError);
    ret.address_auth_data_batch().push_back(std::move(*row));
  }
  if (ctx_.is_committed_read_stale(tip))
    return DbAddressAuthDataBatchResult(DbSchedResult::DbSchedResultError);
  return ret;
}

HogDbStatus<void>
HogDbSchedRpc::commit_block(BlockID id, ConsensusValue value,
                            PerThreadARC<BlockTX> *btx,
                            const StorageLongHash &db_hash)
{
  // Install/clear inside the write pass: other write passes read invariants_.
  if constexpr (is_debug_build()) {
    ctx_.get_db().enable_debug_invariants(ctx_.get_cost_model(),
                                          ctx_.get_shard_identity());
  }
  x23::Defer clear_invariants([&] { ctx_.get_db().clear_invariants(); });

  // check if already committed.
  if (ctx_.get_tip().id == id) {
    error("tried to commit the same block '{}' more than once", id);
    return HogDbError(HogDbCode::kExists);
  }

  assert(btx != nullptr);

  if (btx->get().is_invalidated()) {
    error("tried to commit already-invalidated block '{}'", id);
    return HogDbError(HogDbCode::kInternal);
  }

  if (!btx->initiate_shutdown()) {
    error("Started to commit block '{}' while there were still outstanding "
          "references",
          id);
    return HogDbError(HogDbCode::kInternal);
  }
  x23::Defer _d([&] { ctx_.remove_shutdown_block_tx(id); });

  // Invalidate siblings BEFORE updating the dbtip below. The publication guard
  // also blocks new snapshots from opening after this invalidation until the
  // tip has been updated to match the newly committed data.
  // Sibling invalidation is not rolled back on commit failure; if commit()
  // fails the DB state is unrecoverable and all open blocks are invalid.
  {
    RPCContext::CommitPublicationGuard publication_guard(ctx_, id);

    // Once btx->get().commit() begins mutating live RAMDB state (and
    // CommitPublicationGuard invalidates sibling blocks), any apply, invariant,
    // tip-update, or sync failure leaves live memory diverged from durable disk
    // state. Fail-stop so readers cannot observe non-durable state.
    // Subscribers can start work at this height while RAMDB is syncing.
    auto publish_tip = [&] {
      if (!ctx_.get_db().check_invariants()) {
        panic("invariants check failed after applying block {}", id);
      }
      if (auto ret = ctx_.update_dbtip(id, std::move(value), db_hash); !ret) {
        panic("failed to update DbTip after applying block {}: {}", id,
              ret.error());
      }
    };
    auto ret = btx->get().commit(WorkerPool::get_default_pool(), publish_tip);
    if (!ret) {
      panic("failed to apply block {} to RAMDB: {}", id, ret.error());
    }
  }

  // persist everything to the ramdb. Writes have quiesced here (sync()'s
  // precondition), so this is also the safe point to snapshot when enough
  // WAL lies beyond snapshot coverage that disk cleanup could reclaim it
  // (#3704). The snapshot copies items on its own thread; only the sync is
  // paid inline.
  HogDbStatus<uint64_t> lsn = ctx_.get_db().snapshot_recommended()
                                  ? ctx_.get_db().commit_and_snapshot()
                                  : ctx_.get_db().commit();
  if (!lsn) {
    panic("failed to sync committed block {}: {}", id, lsn.error());
  }

  DbTip committed_tip = ctx_.get_tip();
  auto committed_txs_hash = committed_tip.value.proposal_header.txs_hash;
  auto committed_events_hash = committed_tip.value.proposal_header.events_hash;
  info("committed block {}: txs_hash='{}' events_hash='{}', db_hash='{}', "
       "height='{}', lsn='{}",
       id, encode_base64(std::as_bytes(std::span(committed_txs_hash))),
       encode_base64(std::as_bytes(std::span(committed_events_hash))),
       encode_base64(std::as_bytes(std::span(committed_tip.storage_long_hash))),
       committed_tip.value.proposal_header.block_height, *lsn);
  CHECK_NE(committed_tip.value.proposal_header.block_height, -1);
  // recover_to_height finds the block at height h as the commit with LSN h, so
  // each block, starting with genesis at height 0, must make exactly one
  // commit.
  CHECK_EQ(*lsn, static_cast<uint64_t>(
                     committed_tip.value.proposal_header.block_height) +
                     1);
  return {};
}

x23::Async<DbSchedResult>
HogDbSchedRpc::dbsched_create_snapshot(BlockID parent_id, BlockID new_id,
                                       BlockExecutionMode mode)
{
  auto res = co_await ctx_.open_block_tx_at_parent(parent_id, new_id, mode);
  if (!res && res.error() == HogDbCode::kStaleBlock) {
    error("parent_id {} is not a live closed snapshot or tip", parent_id);
    co_return DbSchedResult::DbSchedResultInvalidParentId;
  }
  if constexpr (is_debug_build()) {
    if (res)
      block_id_state_manager_.log_block_open(parent_id, new_id);
  }
  co_return to_db_result(res);
}

x23::Async<DbBlockResult>
HogDbSchedRpc::dbsched_commit_snapshot(BlockID id, ConsensusValue value)
{
  // Keep the entire synchronous write pass off the RPC pool. Even a single
  // worker must be free to open the successor snapshot during disk sync.
  auto *pool = x23::ThreadPool::get_thread_pool();
  if (pool == nullptr) {
    pool = &default_threadpool();
  }
  x23::CoroGuard write_pass;
  co_await write_pass(ctx_.ramdb_write_pass_lock());
  const bool committed = co_await pool->async([&] {
    auto *btx = ctx_.get_block_tx(id, false);
    if (btx == nullptr) [[unlikely]] {
      return false;
    }
    if (btx->get().parent() != ctx_.get_tip().id ||
        btx->get().is_invalidated() ||
        value.proposal_header.block_height != btx->get().get_height())
      return false;
    auto db_hash = ctx_.closed_db_hash(id);
    if (!db_hash) {
      error("dbsched_commit_snapshot called before close for block {}", id);
      return false;
    }
    if constexpr (is_debug_build()) {
      block_id_state_manager_.log_block_commit(id);
    }
    return commit_block(id, std::move(value), btx, *db_hash).has_value();
  });
  if (!committed) {
    co_return DbBlockResult(DbSchedResult::DbSchedResultError);
  }

  // Capture this commit's reply before the next writer can advance the tip.
  const DbTip tip = ctx_.get_tip();
  write_pass.reset();
  co_await Health::instance().set_current_block_height(
      tip.value.proposal_header.block_height);

  DbBlockResult result(DbSchedResult::DbSchedResultOK);
  result.block().storage_hash = tip.value.proposal_header.storage_hash;
  result.block().storage_long_hash = tip.storage_long_hash;
  result.block().config_hash_preimage =
      make_config_hash_preimage(ctx_.get_cost_model(), tip.network_config,
                                tip.default_wallet);
  co_return result;
}

x23::Async<DbSchedResult>
HogDbSchedRpc::dbsched_abandon_snapshot(BlockID id)
{
  if constexpr (is_debug_build()) {
    block_id_state_manager_.log_block_abandon(id);
  }
  auto *ret = ctx_.get_block_tx(id, false);
  if (!ret) {
    co_return DbSchedResult::DbSchedResultError;
  }

  const bool staged_auth = ctx_.invalidate_subtree(id);
  if (ret->initiate_shutdown()) {
    // remove_shutdown_block_tx() also drops any cached db hash for this block.
    ctx_.remove_shutdown_block_tx(id);
  }

  if (staged_auth)
    co_await ctx_.get_auth_change_subscription_manager().discard_snapshot(id);
  co_return DbSchedResult::DbSchedResultOK;
}

x23::Async<SnapshotCloseResult>
HogDbSchedRpc::dbsched_close_snapshot_with_auth(BlockID id)
{
  SnapshotUpdate update{};
  SnapshotCloseResult result;
  result.closed = close_snapshot(id, &update);
  if (result.closed.result() != DbSchedResult::DbSchedResultOK)
    co_return result;

  result.accounts.reserve(update.changes.size());
  for (const auto &change : update.changes)
    result.accounts.push_back(change.address);
  if (x23::xdr_size(result) + 1024 > x23::default_max_message_size)
    co_return SnapshotCloseResult{
        .closed = DbBlockResult(DbSchedResult::DbSchedResultError)};

  auto &subscribers = ctx_.get_auth_change_subscription_manager();
  if (!(co_await subscribers.publish_snapshot(id, update.parent, update.height,
                                              update.changes)) ||
      !ctx_.finish_close(id, result.closed.block().storage_long_hash,
                         /*staged_auth=*/true)) {
    co_await subscribers.discard_snapshot(id);
    co_return SnapshotCloseResult{
        .closed = DbBlockResult(DbSchedResult::DbSchedResultError)};
  }
  co_return result;
}

DbBlockResult
HogDbSchedRpc::dbsched_close_snapshot(BlockID id)
{
  return close_snapshot(id, nullptr);
}

DbBlockResult
HogDbSchedRpc::close_snapshot(BlockID id, SnapshotUpdate *update)
{
  if constexpr (is_debug_build()) {
    block_id_state_manager_.log_block_close(id);
  }
  // TODO(abelay): rename this to finish_snapshot. It will be called before
  // either commit_snapshot or abort_snapshot because the db hash is needed
  // to create a proposal block.

  // TODO(abelay): we could potential free memory here too.
  PerThreadARC<BlockTX> *btx = ctx_.get_block_tx(id, false);
  if (btx == nullptr) [[unlikely]] {
    return DbBlockResult(DbSchedResult::DbSchedResultError);
  }

  auto parent = ctx_.execution_parent(id);
  if (!parent)
    return DbBlockResult(DbSchedResult::DbSchedResultError);
  auto db_hash_result = btx->get().close(parent->storage_long_hash);
  if (!db_hash_result) [[unlikely]] {
    return DbBlockResult(DbSchedResult::DbSchedResultError);
  }
  DbBlockResult ret(DbSchedResult::DbSchedResultOK);
  if (update) {
    update->parent = btx->get().parent();
    update->height = btx->get().get_height();
    update->changes = btx->get().snapshot_key_changes();
  }
  else if (!ctx_.finish_close(id, *db_hash_result, /*staged_auth=*/false)) {
    return DbBlockResult(DbSchedResult::DbSchedResultError);
  }
  ret.block().storage_hash = sha256(std::as_bytes(std::span(*db_hash_result)));
  ret.block().storage_long_hash = *db_hash_result;
  ret.block().config_hash_preimage =
      make_config_hash_preimage(ctx_.get_cost_model(),
                                ctx_.get_tip().network_config,
                                ctx_.get_tip().default_wallet);
  return ret;
}

x23::Async<DbSchedResult>
HogDbSchedRpc::dbsched_load_genesis_configuration(
    GenesisConfiguration genesis_configuration, ConsensusValue value)
{
  constexpr BlockID kGenesisBlockID = 0;
  constexpr BlockHeight kGenesisBlockHeight = 0;
  x23::CoroGuard write_pass;
  co_await write_pass(ctx_.ramdb_write_pass_lock());
  if (ctx_.get_tip().value.proposal_header.block_height != -1) {
    error("Genesis block can only be loaded if the database has no blocks");
    co_return DbSchedResult::DbSchedResultError;
  }
  // Before compute_config_hash, which CHECKs this: the genesis is untrusted,
  // so a non-canonical list has to be a rejection rather than an abort.
  if (!config_hashable(genesis_configuration.network_config)) {
    error("genesis network config parameters are not the gapless prefix 0, 1, "
          "2, ... of the parameter ids");
    co_return DbSchedResult::DbSchedResultError;
  }
  if (value.proposal_header.block_height != kGenesisBlockHeight ||
      value.proposal_header.network_hash !=
          genesis_configuration.network_hash ||
      value.proposal_header.config_hash !=
          compute_config_hash(genesis_configuration)) {
    error("invalid genesis height, network hash, or config hash");
    co_return DbSchedResult::DbSchedResultError;
  }
  const NetworkConfigParams config_params(
      genesis_configuration.network_config.v0());
  if (const uint32_t stated = config_params.max_contract_size_bytes;
      stated > kContractSizeCeilingBytes) {
    error("genesis max_contract_size_bytes {} exceeds the {} this build can "
          "store and a transaction can carry",
          stated, kContractSizeCeilingBytes);
    co_return DbSchedResult::DbSchedResultError;
  }
  // The commit batch a transaction can realize is the smaller of the stated
  // count at the stated size and what one transaction body carries plus
  // per-row slack; refuse the pair only if that cannot fit one message (#2190).
  constexpr size_t kBatchOverhead = 1_KiB;
  const size_t count = config_params.max_new_contracts_per_tx;
  const size_t stated_batch =
      count * serialized_contract_bound(config_params.max_contract_size_bytes);
  const size_t carried_batch =
      kContractSizeCeilingBytes + (count * kSerializedContractEnvelopeBytes);
  const size_t batch_bytes =
      std::min(stated_batch, carried_batch) + kBatchOverhead;
  if (batch_bytes > kExecToDbMessageCap) {
    error("genesis max_new_contracts_per_tx {} of max_contract_size_bytes {} "
          "needs a {}-byte commit batch; this build sends at most {} in one "
          "message",
          count, config_params.max_contract_size_bytes, batch_bytes,
          kExecToDbMessageCap);
    co_return DbSchedResult::DbSchedResultError;
  }
  if (const uint32_t stated = config_params.max_rv32_code_bytes;
      stated > rv32::kCodeCeilingBytes) {
    error("genesis max_rv32_code_bytes {} exceeds the {} this build's VM "
          "translates",
          stated, rv32::kCodeCeilingBytes);
    co_return DbSchedResult::DbSchedResultError;
  }
  if (const uint32_t stated = config_params.max_rv32_memory_bytes;
      stated > rv32::kMemoryCeilingBytes) {
    error("genesis max_rv32_memory_bytes {} exceeds the {} this build's VM "
          "provisions",
          stated, rv32::kMemoryCeilingBytes);
    co_return DbSchedResult::DbSchedResultError;
  }
  // Admitting a format this build cannot read, or a syscall API minor it
  // does not implement, would let a node on a build that can attach a
  // contract this one refuses or cannot run.
  if (const auto unsupported = unsupported_admission_range(config_params)) {
    error("genesis network config is not one this build can serve: {}",
          *unsupported);
    co_return DbSchedResult::DbSchedResultError;
  }
  // Every root commit pushes a savepoint, even without child TryInvokes.
  if (config_params.max_savepoint_depth == 0) {
    error("genesis max_savepoint_depth must be at least 1 for root commits");
    co_return DbSchedResult::DbSchedResultError;
  }
  if (const uint32_t stated = config_params.max_savepoint_depth;
      stated > kSavepointDepthCeiling) {
    error("genesis max_savepoint_depth {} exceeds the {} this build's "
          "executor stacks sustain",
          stated, kSavepointDepthCeiling);
    co_return DbSchedResult::DbSchedResultError;
  }
  // The ceiling bounds the wire type, so a genesis naming more would let a
  // contract write a bytestring no peer could carry.
  if (const uint32_t stated = config_params.max_bytestring_len;
      stated > static_cast<uint32_t>(kBytestringCeilingLen)) {
    error("genesis max_bytestring_len {} exceeds the protocol ceiling of {}",
          stated, kBytestringCeilingLen);
    co_return DbSchedResult::DbSchedResultError;
  }
  // A subtransaction push is one message on the executor->HogDb link, so a
  // genesis naming more than the link carries could never be honored.
  if (const uint32_t stated = config_params.max_subtransaction_output_bytes;
      stated > kBulkRpcMaxMessageSize) {
    error("genesis max_subtransaction_output_bytes {} exceeds the {} one "
          "executor->HogDb message carries",
          stated, kBulkRpcMaxMessageSize);
    co_return DbSchedResult::DbSchedResultError;
  }
  ctx_.set_default_wallet(genesis_configuration.default_wallet);
  ctx_.set_network_config(genesis_configuration.network_config);
  ctx_.initialize_cost_model(
      StorageCostModel(genesis_configuration.storage_cost_model));
  if (auto write = ctx_.get_db().write_cost_model(ctx_.get_cost_model());
      !write) {
    error("failed to write genesis cost model: {}", write.error());
    co_return DbSchedResult::DbSchedResultError;
  }

  // Install only the execution prerequisites that cannot be created by the
  // ceremony itself: the root and native contracts, their deployments, and
  // the root auth record required by normal auth-server verification.
  bool failure = false;
  visit_genesis_execution_prerequisites(
      genesis_configuration,
      [&](auto const &contract) {
        const auto bytes = x23::serialize(*contract);
        if (auto r = ctx_.get_db().write_contract_code(
                sha256(*contract), std::as_bytes(std::span(bytes)));
            !r) {
          error("failed to write genesis contract: {}", r.error());
          failure = true;
        }
      },
      [&](ContractAddress const &address, DeployedContractHash const &hash) {
        // Reject genesis deploys at the null address; it must stay the
        // "nothing lives here" sentinel.
        if (address == kNullContractAddress) {
          error("genesis deploys a contract at the reserved null address");
          failure = true;
          return;
        }
        if (auto r = ctx_.get_db().write_address_metadata(address, hash); !r) {
          error("failed to write genesis deployment: {}", r.error());
          failure = true;
          return;
        }
        // These deployments are written outside any block, so count them here
        // the way BlockTX counts a block's deployments.
        auto count = ctx_.get_db().read_contract_refcount(hash.hash);
        if (!count) {
          error("failed to read genesis contract refcount: {}", count.error());
          failure = true;
          return;
        }
        if (auto r =
                ctx_.get_db().write_contract_refcount(hash.hash, *count + 1);
            !r) {
          error("failed to write genesis contract refcount: {}", r.error());
          failure = true;
        }
      },
      [&](ContractAddress const &address, AddressAuthData const &auth) {
        if (auto r = ctx_.get_db().write_address_auth_data(address, auth); !r) {
          error("failed to write genesis auth: {}", r.error());
          failure = true;
        }
      });
  if (failure) {
    co_return DbSchedResult::DbSchedResultError;
  }

  // The root must pass ordinary transaction admission before its first
  // invocation can mint tokens. Install the balance and its matching age
  // together, as BalanceLock does for accounts created by transactions.
  if (auto r =
          ctx_.get_db().write_address_balance(kGenesisRootContractAddress, 0);
      !r) {
    error("failed to write genesis root balance: {}", r.error());
    co_return DbSchedResult::DbSchedResultError;
  }
  NativeTokenAge root_age{};
  root_age.address = kGenesisRootContractAddress;
  if (auto r = ctx_.get_db().write_address_average_native_token_age(root_age);
      !r) {
    error("failed to write genesis root native-token age: {}", r.error());
    co_return DbSchedResult::DbSchedResultError;
  }

  if constexpr (is_debug_build()) {
    block_id_state_manager_.log_block_id_tip(kGenesisBlockID);
  }

  const StorageLongHash base_hash = ctx_.get_db().compute_full_db_hash();
  auto block =
      ctx_.open_block_tx(kGenesisBlockID,
                         BlockExecutionMode::kBlockExecutionModeProposal);
  if (!block) {
    error("failed to open genesis block: {}", block.error());
    co_return DbSchedResult::DbSchedResultError;
  }

  InvokeTX *itx = ctx_.get_invoke_tx(kGenesisBlockID, 0);
  CHECK_PTR(itx);
  if (auto sync = itx->sync_balance_locks(); !sync) {
    error("failed to sync genesis balance locks: {}", sync.error());
    co_return DbSchedResult::DbSchedResultError;
  }
  if (auto commit = itx->commit(); !commit) {
    error("failed to commit genesis transaction: {}", commit.error());
    co_return DbSchedResult::DbSchedResultError;
  }
  auto db_hash_result = block.value()->get().close(base_hash);
  if (!db_hash_result) {
    error("genesis close failed: {}", db_hash_result.error());
    co_return DbSchedResult::DbSchedResultError;
  }
  const StorageLongHash db_hash = *db_hash_result;
  ctx_.close_invoke_tx(kGenesisBlockID, 0, itx);
  value.proposal_header.storage_hash =
      sha256(std::as_bytes(std::span(db_hash)));
  const DbSchedResult result = to_db_result(
      commit_block(kGenesisBlockID, std::move(value), block.value(), db_hash));
  write_pass.reset();
  if (result == DbSchedResult::DbSchedResultOK) {
    co_await Health::instance().set_current_block_height(kGenesisBlockHeight);
  }
  CHECK_EQ(ctx_.get_db().compute_full_db_hash(), db_hash);
  co_return result;
}

DbShardResult
HogDbSchedRpc::dbsched_shard_restore(BlockHeight /*height*/)
{
  return DbShardResult::ShardOK;
}

} // namespace hogd
