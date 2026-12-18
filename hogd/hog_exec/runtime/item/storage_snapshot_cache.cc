#include "hogd/hog_exec/runtime/item/storage_snapshot_cache.h"
#include "hogd/hog_exec/runtime/item/deployed_contract.h"
#include "hogd/hog_exec/runtime/rv32/program.h"

#include <cassert>
#include <cstddef>
#include <expected>
#include <format>
#include <memory>
#include <optional>
#include <utility>

#include "contract.hh"
#include "ffi_enums.hh"
#include "hogd/base/compiler.h"
#include "hogd/base/log.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h" // IWYU pragma: keep
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/item/contract_load_key.h"
#include "hogd/hog_exec/runtime/item/database_proxy.h"
#include "hogd/hog_exec/runtime/item/frame_item_key.h"
#include "hogd/hog_exec/runtime/item/snapshot_storage_item.h"
#include "hogd/hog_exec/runtime/metrics.h"
#include "hogd/hog_exec/runtime/prepared_contract.h"
#include "hogd/hog_exec/runtime/rv32/rv32_contract.h"
#include "rpc_types.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/serialize.h"

namespace hogd {

StorageSnapshotCache::StorageSnapshotCache(
    BlockID block_id, BlockExecutionContext const &block_execution,
    DatabaseProxy &db_proxy)
  : block_id_(block_id), block_execution_context_(block_execution),
    db_proxy_(db_proxy)
{}

StorageSnapshotCache::~StorageSnapshotCache()
{
  release_db_tip();
}

x23::MaybeAsync<SystemStatus<const ContractCacheEntry *>>
StorageSnapshotCache::try_get_contract_entry(SHA256Hash const &hash)
{
  {
    // Use shared lock for read-only cache lookup
    auto [obj, sl] = contract_cache_.find_shared(hash);
    if (obj) {
      return SystemStatus<const ContractCacheEntry *>{
          obj->has_value() ? &**obj : nullptr};
    }
  }
  return load_contract_entry(hash);
}

x23::Async<SystemStatus<const ContractCacheEntry *>>
StorageSnapshotCache::load_contract_entry(SHA256Hash hash)
{
  auto db_res = co_await db_proxy_.get_contract(block_id_, hash);
  if (!db_res) {
    co_return db_res.error();
  }

  if constexpr (is_debug_build()) {
    if (db_res.value()) {
      auto received_hash = sha256(*db_res.value());
      if (received_hash != hash) {
        panic("Received incorrect contract hash from db: {} != {}",
              show_byte_array(received_hash), show_byte_array(hash));
      }
    }
  }

  // Build the entry, eagerly translating rv32 contracts so the deployment
  // back-pointer exposes a ready-to-instantiate image with no extra lookup.
  std::optional<ContractCacheEntry> entry;
  size_t contract_bytes = 0;
  if (db_res.value()) {
    contract_bytes = x23::xdr_size(*db_res.value());
    Contract contract = std::move(db_res.value()).value();
    PreparedContract prepared;
    if (contract.contract_type() == ContractType::kRv32) {
      // Deployed under whatever bounds were in force then; the ceilings keep
      // it runnable after the chain lowers them. Every stored contract passed
      // attachment verification, so one that no longer translates is a node
      // fault: fail the lookup instead of returning an unrunnable entry.
      auto translated = Rv32Contract::create(contract.rv32_contract(),
                                             rv32::Rv32Limits::ceiling());
      if (!translated.has_value()) [[unlikely]] {
        error("Unrecoverable: stored rv32 contract {} does not translate",
              show_byte_array(hash));
        co_return SystemError{SystemErrorCode::Unrecoverable};
      }
      prepared.rv32.emplace(std::move(*translated));
    }
    entry.emplace(ContractCacheEntry{.contract = std::move(contract),
                                     .prepared = std::move(prepared)});
  }

  // TODO(geoff): If we decide to NOT reset the cache after every block,
  // then the contract cache needs to only cache positive lookups
  auto [obj, lock] = contract_cache_.insert(hash, std::move(entry));
  if (obj != nullptr) {
    if (obj->has_value()) {
      HogexecMetrics::mark_snapshot_cache_contract_load(contract_bytes);
    }
    co_return obj->has_value() ? &**obj : nullptr;
  }
  CHECK(lock.owns_lock());
  // concurrent insert happened: fetch the result from the cache again
  auto *obj2 = contract_cache_.find(hash, lock);
  CHECK_PTR(obj2);
  co_return obj2->has_value() ? &**obj2 : nullptr;
}

namespace {

// Adds [key] to [loads] if it is there already or a new load is left for it.
bool
take_load(ContractLoads &loads, ContractLoadKey const &key)
{
  if (loads.loaded.contains(key)) {
    return true;
  }
  if (loads.new_loads == 0) {
    return false;
  }
  --loads.new_loads;
  loads.loaded.insert(key);
  return true;
}

} // namespace

x23::MaybeAsync<SystemStatus<DeployedContractLookup>>
StorageSnapshotCache::try_get_deployed_contract(ContractAddress const &addr,
                                                ContractLoads loads)
{
  const size_t budget = loads.new_loads;
  if (!take_load(loads, ContractLoadKey::deployment(addr))) {
    return SystemStatus<DeployedContractLookup>{
        DeployedContractLookup{.out_of_loads = true}};
  }
  const SHA256Hash *code_hash = nullptr;
  {
    // Use shared lock for read-only cache lookup
    auto [obj, sl] = deployment_cache_.find_shared(addr);
    if (obj) {
      const DeployedContract *deployed = obj->has_value() ? &**obj : nullptr;
      const bool out_of_loads =
          deployed != nullptr &&
          !take_load(loads, ContractLoadKey::code(deployed->hash.hash));
      if (deployed == nullptr || out_of_loads || deployed->entry != nullptr) {
        return SystemStatus<DeployedContractLookup>{
            DeployedContractLookup{.deployed =
                                       out_of_loads ? nullptr : deployed,
                                   .db_rpcs = budget - loads.new_loads,
                                   .out_of_loads = out_of_loads}};
      }
      // Cached without its code.
      code_hash = &deployed->hash.hash;
    }
  }
  return load_deployed_contract(addr, code_hash, loads, budget);
}

x23::Async<SystemStatus<DeployedContractLookup>>
StorageSnapshotCache::load_deployed_contract(ContractAddress addr,
                                             const SHA256Hash *code_hash,
                                             ContractLoads loads, size_t budget)
{
  // The caller took the deployment's load; only the code's is decided here.
  assert(loads.loaded.contains(ContractLoadKey::deployment(addr)));
  if (code_hash == nullptr) {
    auto deployed = co_await load_deployed_contract_hash(addr);
    if (!deployed) {
      co_return deployed.error();
    }
    if (*deployed == nullptr) {
      co_return DeployedContractLookup{.db_rpcs = budget - loads.new_loads};
    }
    code_hash = &(*deployed)->hash;
  }

  if (!take_load(loads, ContractLoadKey::code(*code_hash))) {
    co_return DeployedContractLookup{.db_rpcs = budget - loads.new_loads,
                                     .out_of_loads = true};
  }

  // Warm + translate the contract code, then back-point at its entry in
  // place, unless a concurrent load already did (it names the same entry).
  auto entry = co_await try_get_contract_entry(*code_hash);
  if (!entry) {
    co_return entry.error();
  }
  auto [obj, lock] = deployment_cache_.find(addr);
  CHECK_PTR(obj);
  if (!obj->has_value()) [[unlikely]] {
    // A deployment was found here.
    co_return SystemError{SystemErrorCode::Unrecoverable};
  }
  DeployedContract &cached = **obj;
  if (*entry != nullptr && cached.entry == nullptr) {
    cached.entry = *entry;
  }
  co_return DeployedContractLookup{.deployed = &cached,
                                   .db_rpcs = budget - loads.new_loads};
}

x23::MaybeAsync<SystemStatus<const DeployedContractHash *>>
StorageSnapshotCache::try_get_deployed_contract_hash(
    ContractAddress const &addr)
{
  {
    // Use shared lock for read-only cache lookup
    auto [obj, sl] = deployment_cache_.find_shared(addr);
    if (obj) {
      return SystemStatus<const DeployedContractHash *>{
          obj->has_value() ? &(*obj)->hash : nullptr};
    }
  }
  return load_deployed_contract_hash(addr);
}

x23::Async<SystemStatus<const DeployedContractHash *>>
StorageSnapshotCache::load_deployed_contract_hash(ContractAddress addr)
{
  auto db_res = co_await db_proxy_.get_deployment(block_id_, addr);
  if (!db_res) {
    co_return db_res.error();
  }

  // Cached without its code; try_get_deployed_contract() fills it in.
  std::optional<DeployedContract> deployed;
  if (db_res.value()) {
    deployed.emplace(db_res.value().value());
  }

  auto [obj, lock] = deployment_cache_.insert(addr, std::move(deployed));
  if (obj != nullptr) {
    co_return obj->has_value() ? &(*obj)->hash : nullptr;
  }
  CHECK(lock.owns_lock());
  // concurrent insert happened: fetch the result from the cache again
  auto *obj2 = deployment_cache_.find(addr, lock);
  CHECK_PTR(obj2);
  co_return obj2->has_value() ? &(*obj2)->hash : nullptr;
}

x23::MaybeAsync<SystemStatus<const SnapshotStorageItem *>>
StorageSnapshotCache::try_get_snapshot_item(FrameItemKey const &key)
{
  {
    // Use shared lock for read-only cache lookup
    auto [obj, sl] = snapshot_item_cache_.find_shared(key);
    if (obj) {
      return SystemStatus<const SnapshotStorageItem *>{obj};
    }
  }
  return load_snapshot_item(key);
}

x23::Async<SystemStatus<const SnapshotStorageItem *>>
StorageSnapshotCache::load_snapshot_item(FrameItemKey key)
{
  // The one place the XDR form is needed: the database reads by it, and the
  // item keeps it for the retrocausal-queue reads it may make later.
  const AddressAndKey addrkey = key.to_address_and_key();
  auto db_res = co_await db_proxy_.get_snapshot_item(block_id_, addrkey);
  if (!db_res.has_value()) {
    co_return db_res.error();
  }

  // Measured here, before the item is moved out of the reply.
  const size_t item_bytes = db_res->has_value() ? x23::xdr_size(**db_res) : 0;

  // Another load may have cached the key while this one was at the database.
  // Checked under the bucket's lock, before the item is built, so that only
  // the load that caches the item copies its bytes into the arena.
  auto [cached, ul] = snapshot_item_cache_.find(key);
  if (cached != nullptr) {
    co_return cached;
  }

  // cache both positive and negative lookups.
  auto entry = SnapshotStorageItem::make_variant(std::move(*db_res),
                                                 addrkey.key, item_bytes_);
  if (!entry) {
    co_return entry.error();
  }

  auto *out = snapshot_item_cache_.emplace(key, ul, std::move(entry).value(),
                                           addrkey, block_id_, db_proxy_);
  CHECK_PTR(out);
  HogexecMetrics::mark_snapshot_cache_item_load(item_bytes);
  co_return out;
}

const ConcurrentQueueEntries &
StorageSnapshotCache::get_concurrent_queue_entries(FrameItemKey const &key)
{
  {
    auto [obj, sl] = concurrent_queue_cache_.find_shared(key);
    if (obj) {
      return *obj;
    }
  }
  auto [out, ul] = concurrent_queue_cache_.insert(key, key.to_address_and_key(),
                                                  block_id_, db_proxy_);
  if (out) {
    return *out;
  }
  CHECK(ul.owns_lock());
  // concurrent insert happened: fetch the result from the cache again
  auto *obj = concurrent_queue_cache_.find(key, ul);
  CHECK_PTR(obj);
  return *obj;
}

x23::Async<SystemStatus<void>>
StorageSnapshotCache::load_db_tip()
{
  auto db_res =
      co_await db_proxy_.get_db_tip(block_id_,
                                    block_execution_context_.block_height);
  if (!db_res) {
    co_return db_res.error();
  }

  // The height the block was opened with must agree with the tip just read,
  // or this node is executing a different block than it is building. Checked
  // here, the block's one fallible tip read, so every later height read stays
  // a plain load.
  const BlockHeight derived = db_res->value.proposal_header.block_height + 1;
  if (block_execution_context_.block_height != derived) [[unlikely]] {
    error("Block height mismatch: opened with {}, db tip implies {}",
          block_execution_context_.block_height, derived);
    co_return std::unexpected(SystemError{SystemErrorCode::Unrecoverable});
  }

  set_db_tip(std::move(db_res.value()));
  co_return SystemStatus<void>{};
}

void
StorageSnapshotCache::set_db_tip(DbTip tip)
{
  CHECK(db_tip_ == nullptr);
  CHECK_EQ(block_execution_context_.block_height,
           tip.value.proposal_header.block_height + 1);
  db_tip_ = std::make_unique<DbTip>(std::move(tip));
  network_config_params_ =
      std::make_unique<NetworkConfigParams>(db_tip_->network_config.v0());
}

void
StorageSnapshotCache::release_db_tip()
{
  db_tip_.reset();
  network_config_params_.reset();
}

} // namespace hogd
