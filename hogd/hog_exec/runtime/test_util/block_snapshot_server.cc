#include "hogd/hog_exec/runtime/test_util/block_snapshot_server.h"

#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "contract.hh"
#include "executor_to_db_rpc.hh"
#include "hogd/base/coropoll.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/runtime/test_util/queue_util.h"
#include "retrocausal_queue.hh"
#include "rpc_types.hh"
#include "types.hh"
#include "x23/async.h"

namespace hogd {

void
BlockSnapshotRpc::db_snapshot_read_null()
{}

x23::Async<ExpectedStorageItem>
BlockSnapshotRpc::get_snapshot_item(BlockID block, AddressAndKey addrkey)
{
  if (block != block_id_) {
    co_return ExpectedStorageItem(RPCError::kRPCBadBlockID);
  }

  // Scope the lock rather than unlock it early: it must not be alive at the
  // co_await below (misc-coroutine-hostile-raii).
  std::optional<uint64_t> stall_gen;
  {
    std::scoped_lock lock(stalled_items_mutex_);
    if (items_to_stall_.contains(addrkey)) {
      currently_stalled_items_.insert(addrkey);
      stalled_items_cv_.notify_all();
      stall_gen = stall_release_futex_.load();
    }
  }
  if (stall_gen) {
    uint64_t gen = *stall_gen;
    for (;;) {
      co_await stall_release_futex_.wait(gen);
      std::scoped_lock recheck(stalled_items_mutex_);
      if (!items_to_stall_.contains(addrkey)) {
        currently_stalled_items_.erase(addrkey);
        break;
      }
      gen = stall_release_futex_.load();
    }
  }

  {
    auto blocked = blocked_items_.take();
    if (blocked->contains(addrkey)) {
      co_return ExpectedStorageItem(RPCError::kRPCUnrecoverable);
    }
  }

  auto m = items_.take();
  auto it = m->find(addrkey);
  if (it == m->end()) {
    co_return ExpectedStorageItem(RPCError::kRPCNotFound);
  }
  ExpectedStorageItem out(RPCError::kRPCNone);
  out.item() = it->second;
  co_return out;
}

ExpectedContract
BlockSnapshotRpc::get_contract(BlockID block, SHA256Hash const &contract_hash)
{
  if (block != block_id_) {
    return ExpectedContract(RPCError::kRPCBadBlockID);
  }

  auto m = contracts_.take();
  auto it = m->find(contract_hash);
  if (it == m->end()) {
    return ExpectedContract(RPCError::kRPCNotFound);
  }
  ExpectedContract out(RPCError::kRPCNone);
  out.contract() = it->second;
  return out;
}

x23::Async<ExpectedDeployment>
BlockSnapshotRpc::get_deployment(BlockID block,
                                 ContractAddress contract_address)
{
  if (block != block_id_) {
    co_return ExpectedDeployment(RPCError::kRPCBadBlockID);
  }

  // Scoped for the same reason as in get_snapshot_item().
  std::optional<uint64_t> stall_gen;
  {
    std::scoped_lock lock(stalled_items_mutex_);
    if (deployments_to_stall_.erase(contract_address) != 0) {
      currently_stalled_deployments_.insert(contract_address);
      stalled_items_cv_.notify_all();
      stall_gen = stall_release_futex_.load();
    }
  }
  if (stall_gen) {
    uint64_t gen = *stall_gen;
    for (;;) {
      co_await stall_release_futex_.wait(gen);
      std::scoped_lock recheck(stalled_items_mutex_);
      if (!currently_stalled_deployments_.contains(contract_address)) {
        break;
      }
      gen = stall_release_futex_.load();
    }
  }

  auto m = deployments_.take();
  auto it = m->find(contract_address);
  if (it == m->end()) {
    co_return ExpectedDeployment(RPCError::kRPCNotFound);
  }
  ExpectedDeployment out(RPCError::kRPCNone);
  out.deployed_hash() = it->second;
  co_return out;
}

TryPushSubtransactionResult
BlockSnapshotRpc::try_push_new_subtransaction(BlockID /*unused*/,
                                              TransactionID /*unused*/,
                                              StorageDeltaBatch const &batch,
                                              bool /*unused*/)
{
  // test double: produces no diagnostics
  {
    auto blocked = blocked_subtransaction_keys_.take();
    for (auto const &delta : batch) {
      if (blocked->contains(delta.addrkey)) {
        return TryPushSubtransactionResult(RPCError::kRPCUnrecoverable);
      }
    }
  }
  return TryPushSubtransactionResult(RPCError::kRPCNone);
}

RPCError
BlockSnapshotRpc::pop_subtransactions(BlockID /*unused*/,
                                      TransactionID /*unused*/,
                                      uint32_t /*unused*/)
{
  return RPCError::kRPCNone;
}

RPCError
BlockSnapshotRpc::commit_transaction(BlockID /*unused*/,
                                     TransactionID /*unused*/,
                                     NewContractBatch const & /*unused*/)
{
  return RPCError::kRPCNone;
}

RPCError
BlockSnapshotRpc::abort_transaction(BlockID /*unused*/,
                                    TransactionID /*unused*/)
{
  return RPCError::kRPCNone;
}

ExpectedRetrocausalQueueBlock
BlockSnapshotRpc::get_next_retrocausal_queue_block(BlockID block,
                                                   AddressAndKey const &addrkey,
                                                   uint64_t search_start_number)
{
  if (block != block_id_) {
    return ExpectedRetrocausalQueueBlock(RPCError::kRPCBadBlockID);
  }
  auto m = queue_blocks_.take();
  auto it = m->find(addrkey);
  if (it == m->end()) {
    return ExpectedRetrocausalQueueBlock(RPCError::kRPCNotFound);
  }
  auto block_it = it->second.lower_bound(search_start_number);
  if (block_it == it->second.end()) {
    return ExpectedRetrocausalQueueBlock(RPCError::kRPCNotFound);
  }
  ExpectedRetrocausalQueueBlock blk(RPCError::kRPCNone);
  blk.queue_block() = block_it->second;
  return blk;
}

ExpectedQueueEntry
BlockSnapshotRpc::get_concurrent_retrocausal_queue_entry(
    BlockID block, AddressAndKey const &addrkey, uint32_t index)
{
  if (block != block_id_) {
    return ExpectedQueueEntry(RPCError::kRPCBadBlockID);
  }
  auto m = concurrent_rcq_items_.take();
  auto it = m->find(addrkey);
  if (it == m->end()) {
    return ExpectedQueueEntry(RPCError::kRPCNotFound);
  }
  auto &entries = it->second;
  if (index >= entries.size()) {
    return ExpectedQueueEntry(RPCError::kRPCNotFound);
  }
  ExpectedQueueEntry out(RPCError::kRPCNone);
  out.queue_entry() = entries[index];
  return out;
}

void
BlockSnapshotRpc::setup_create_contract(Contract const &contract)
{
  contracts_->emplace(sha256(contract), contract);
}

void
BlockSnapshotRpc::setup_create_deployment(
    ContractAddress addr, DeployedContractHash deployed_contract_hash)
{
  deployments_->emplace(addr, deployed_contract_hash);
}

void
BlockSnapshotRpc::setup_create_item(AddressAndKey const &addrkey,
                                    WireStorageItem item)
{
  items_->emplace(addrkey, std::move(item));
}

void
BlockSnapshotRpc::setup_create_queue(AddressAndKey const &addrkey,
                                     TestQueue queue)
{
  items_->emplace(addrkey, std::move(queue.item));
  queue_blocks_->emplace(addrkey, std::move(queue.blocks));
}

void
BlockSnapshotRpc::setup_add_concurrent_rcq_item(AddressAndKey const &addrkey,
                                                QueueEntry entry)
{
  auto it = concurrent_rcq_items_->find(addrkey);
  if (it == concurrent_rcq_items_->end()) {
    concurrent_rcq_items_->emplace(addrkey,
                                   std::vector<QueueEntry>{std::move(entry)});
  }
  else {
    it->second.push_back(entry);
  }
}

void
BlockSnapshotRpc::setup_ban_item(AddressAndKey const &addrkey)
{
  blocked_items_->insert(addrkey);
}

void
BlockSnapshotRpc::setup_ban_subtransaction_key(AddressAndKey const &addrkey)
{
  blocked_subtransaction_keys_->insert(addrkey);
}

void
BlockSnapshotRpc::setup_stall_item(AddressAndKey const &addrkey)
{
  std::scoped_lock lock(stalled_items_mutex_);
  items_to_stall_.insert(addrkey);
}

void
BlockSnapshotRpc::wait_for_stalled_item(AddressAndKey const &addrkey)
{
  std::unique_lock lock(stalled_items_mutex_);
  stalled_items_cv_.wait(lock, [&] {
    return currently_stalled_items_.contains(addrkey);
  });
}

void
BlockSnapshotRpc::release_stalled_item(AddressAndKey const &addrkey)
{
  {
    std::scoped_lock lock(stalled_items_mutex_);
    items_to_stall_.erase(addrkey);
    stalled_items_cv_.notify_all();
  }
  stall_release_futex_.rmw([](auto &v) { ++v; });
  stall_release_futex_.broadcast(&default_threadpool());
}

void
BlockSnapshotRpc::setup_stall_deployment(ContractAddress const &addr)
{
  std::scoped_lock lock(stalled_items_mutex_);
  deployments_to_stall_.insert(addr);
}

void
BlockSnapshotRpc::wait_for_stalled_deployment(ContractAddress const &addr)
{
  std::unique_lock lock(stalled_items_mutex_);
  stalled_items_cv_.wait(lock, [&] {
    return currently_stalled_deployments_.contains(addr);
  });
}

void
BlockSnapshotRpc::release_stalled_deployment(ContractAddress const &addr)
{
  {
    std::scoped_lock lock(stalled_items_mutex_);
    currently_stalled_deployments_.erase(addr);
  }
  stall_release_futex_.rmw([](auto &v) { ++v; });
  stall_release_futex_.broadcast(&default_threadpool());
}

} // namespace hogd
