#include "hogd/hog_db/rpc_context.h"

#include <atomic>
#include <cassert>
#include <limits>
#include <mutex>
#include <span>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "db_sched.hh"
#include "hogd/base/coropoll.h"
#include "hogd/base/log.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_db/block_tx.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/native_token_age_batch.h"
#include "hogd/hog_db/status.h"
#include "rpc_types.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/corosync.h"
#include "x23/threadpool.h"

namespace hogd {

x23::Async<void>
RPCContext::acquire_commit_pass(x23::CoroGuard &pass)
{
  ++waiting_commits_;
  co_await pass(ramdb_write_pass_lock_);
  --waiting_commits_;
}

x23::Async<HogDbStatus<void>>
RPCContext::write_native_token_ages(NativeTokenAgeBatch ages)
{
  // Leave the RPC worker free to register commits during a full loglet.
  static x23::ThreadPool age_writer{1};
  x23::CoroGuard order;
  co_await order(age_writers_);
  size_t next = 0;
  while (next < ages.size()) {
    co_await age_writer.bg();
    x23::CoroGuard pass;
    co_await pass(ramdb_write_pass_lock_);
    // A commit hands off on the RPC pool. Drop the pass before switching back.
    if (x23::ThreadPool::get_thread_pool() != &age_writer)
      continue;
    // A commit arriving mid-pass waits only for the current put.
    for (size_t i = 0; i < kNativeTokenAgesPerWrite && next < ages.size();
         ++i) {
      if (waiting_commits_.load() != 0)
        break;
      if (auto r = db_.write_address_average_native_token_age(ages[next]); !r)
        co_return r.error();
      ++next;
    }
  }
  co_return HogDbStatus<void>{};
}

HogDbStatus<PerThreadARC<BlockTX> *>
RPCContext::open_block_tx(BlockTXID bid, BlockExecutionMode mode)
{
  std::scoped_lock g(lock_);
  return open_block_tx_locked(bid, mode);
}

HogDbStatus<PerThreadARC<BlockTX> *>
RPCContext::open_block_tx_locked(BlockTXID bid, BlockExecutionMode mode,
                                 std::optional<BlockTXID> parent)
{
  // The new block's height is the tip's height + 1. A recovered tip can carry
  // a tampered maximum BlockHeight -- the <DBTIP> row is global metadata,
  // excluded from the state hash, so it survives recovery unchanged -- and
  // BlockHeight is signed, so evaluating that + 1 would be UB. No successor
  // block exists at the maximum height; reject it before constructing a
  // BlockTX (issue #3955).
  BlockHeight parent_height = -1;
  NetworkConfigParams params;
  tip_.with([&](TipState const &state) {
    parent_height = state.tip.value.proposal_header.block_height;
    params = state.params;
  });
  auto committed = current_committed_id_.load();
  auto parent_id = parent.value_or(committed);
  std::shared_ptr<HogDbDAO> view;
  if (parent_id != committed) {
    auto closed = closed_view_locked(parent_id);
    if (!closed)
      return HogDbError(HogDbCode::kStaleBlock);
    parent_height = closed->height;
    view = std::move(closed->db);
  }
  if (parent_height == std::numeric_limits<BlockHeight>::max()) [[unlikely]] {
    error("Refusing to open block {}: tip height {} is the maximum "
          "representable BlockHeight, so it has no successor",
          bid, parent_height);
    return HogDbError(HogDbCode::kOverflow);
  }

  // create the block tx.
  auto [it, inserted] =
      block_txes_.emplace(std::piecewise_construct, std::forward_as_tuple(bid),
                          std::forward_as_tuple(get_db(), get_cost_model(),
                                                background_commit_worker_,
                                                parent_height + 1, mode, params,
                                                parent_id, std::move(view)));
  if (!inserted) {
    warn("Attempt to open block tx {} that already exists", bid);
    return HogDbError(HogDbCode::kExists);
  }

  return &it->second;
}

x23::Async<HogDbStatus<PerThreadARC<BlockTX> *>>
RPCContext::open_block_tx_at_parent(BlockTXID parent_id, BlockTXID bid,
                                    BlockExecutionMode mode)
{
  while (true) {
    {
      std::scoped_lock g(lock_);
      if (!commit_publishing_.load(std::memory_order_acquire)) {
        if (bid == current_committed_id_.load() || bid == parent_id)
          co_return HogDbError(HogDbCode::kStaleBlock);
        co_return open_block_tx_locked(bid, mode, parent_id);
      }
    }
    co_await co_wait_for_no_commit_publishing();
  }
}

x23::Async<HogDbStatus<ViewingSnapshot>>
RPCContext::open_viewing_snapshot(BlockTXID bid)
{
  while (true) {
    {
      std::scoped_lock g(lock_);
      if (!commit_publishing_.load(std::memory_order_acquire)) {
        DbTip tip = get_tip();
        if (tip.value.proposal_header.block_height < 0) {
          co_return HogDbError(HogDbCode::kNotFound);
        }
        auto res = open_block_tx_locked(
            bid, BlockExecutionMode::kBlockExecutionModeViewing);
        if (!res) {
          co_return res.error();
        }

        ViewingSnapshot snapshot;
        snapshot.viewing_block_id = bid;
        snapshot.tip = std::move(tip);
        co_return snapshot;
      }
    }
    co_await co_wait_for_no_commit_publishing();
  }
}

PerThreadARC<BlockTX> *
RPCContext::get_block_tx_slow(BlockTXID bid, bool acquire_reference)
{
  PerThreadARC<BlockTX> *tx;
  // This lock should be held during the cache updates, not just the lookup.
  // Otherwise, technically, release_block_tx_reference() could be called in
  // between when we get the tx pointer from block_txes_ and when we insert it
  // into the cache.
  std::scoped_lock g(lock_);

  // retrieve the block tx (if it exists).
  {
    auto it = block_txes_.find(bid);
    if (it == block_txes_.end()) {
      tx = nullptr;
    }
    else {
      tx = &(it->second);
    }
  }
  if (!tx)
    return nullptr;

  if (acquire_reference && !tx->try_acquire_reference()) [[unlikely]]
    return nullptr;

  // then make sure it's in the cache so we can avoid this cost next time.
  block_tx_cache_.insert(bid, tx);
  return tx;
}

bool
RPCContext::is_snapshot_read_stale_slow(BlockTXID bid)
{
  PerThreadARC<BlockTX> *tx;
  // This lock should be held during the cache updates, not just the lookup.
  // Otherwise, technically, release_block_tx_reference() could be called in
  // between when we get the tx pointer from block_txes_ and when we insert it
  // into the cache.
  std::scoped_lock g(lock_);

  // retrieve the block tx (if it exists).
  {
    auto it = block_txes_.find(bid);
    if (it == block_txes_.end()) {
      return true;
    }
    tx = &(it->second);
  }
  assert(tx);

  // then make sure it's in the cache so we can avoid this cost next time.
  block_tx_cache_.insert(bid, tx);
  return tx->get().is_invalidated();
}

void
RPCContext::remove_shutdown_block_tx(BlockTXID bid)
{
  std::scoped_lock g(lock_);
  // remove each copy of the block tx that was cached.
  block_tx_cache_.erase(bid);

  // remove the block tx.
  //
  // We make sure to delete the BlockTX _after_
  // deleting the pointers to it in the threadlocal caches.
  block_txes_.erase(bid);

  closed_blocks_.erase(bid);
}

std::shared_ptr<HogDbDAO>
RPCContext::snapshot_db(BlockTXID bid)
{
  // Keep the view alive even if the snapshot is abandoned during this
  // read. The caller rechecks staleness before returning the result.
  auto base = std::shared_ptr<HogDbDAO>(std::shared_ptr<HogDbDAO>{}, &db_);
  if (bid == current_committed_id_.load())
    return base;
  if (auto cached = block_tx_cache_.visit(bid, [](PerThreadARC<BlockTX> &tx) {
        return tx.get().view();
      })) {
    return *cached ? *cached : base;
  }
  std::scoped_lock guard(lock_);
  auto it = block_txes_.find(bid);
  return it != block_txes_.end() && it->second.get().view()
             ? it->second.get().view()
             : base;
}

std::optional<RPCContext::ClosedView>
RPCContext::closed_view(BlockTXID bid)
{
  std::scoped_lock guard(lock_);
  if (commit_publishing_.load())
    return {};
  return closed_view_locked(bid);
}

std::optional<RPCContext::ClosedView>
RPCContext::closed_view_locked(BlockTXID bid)
{
  RAMDB::Layers layers;
  BlockHeight height = -1;
  const auto committed = current_committed_id_.load();
  while (bid != committed) {
    auto it = block_txes_.find(bid);
    if (it == block_txes_.end() || !closed_blocks_.contains(bid) ||
        it->second.get().is_invalidated() ||
        layers.size() >= block_txes_.size())
      return {};
    auto &tx = it->second.get();
    if (layers.empty())
      height = tx.get_height();
    layers.push_back(tx.layer());
    bid = tx.parent();
  }
  if (layers.empty())
    return {};
  return ClosedView{height, std::make_shared<HogDbDAO>(
                                RAMDB(db_.get_ramdb(), std::move(layers)))};
}

std::optional<DbTip>
RPCContext::execution_parent(BlockTXID bid)
{
  std::scoped_lock guard(lock_);
  auto it = block_txes_.find(bid);
  if (it == block_txes_.end() || it->second.get().is_invalidated())
    return {};
  auto tip = get_tip();
  auto parent = it->second.get().parent();
  if (parent == tip.id)
    return tip;
  auto hash = closed_blocks_.find(parent);
  if (hash == closed_blocks_.end())
    return {};
  // Only the scheduler has the full speculative consensus value. Supply
  // the identity, height, state and immutable network fields execution uses.
  auto network = tip.value.proposal_header.network_hash;
  tip.id = parent;
  tip.value = {};
  tip.value.proposal_header.network_hash = network;
  tip.value.proposal_header.block_height = it->second.get().get_height() - 1;
  tip.storage_long_hash = hash->second.hash;
  tip.value.proposal_header.storage_hash =
      sha256(std::as_bytes(std::span(hash->second.hash)));
  return tip;
}

bool
RPCContext::descends_from_locked(BlockTXID bid, BlockTXID ancestor)
{
  const auto tip = current_committed_id_.load();
  for (size_t n = 0; n <= block_txes_.size(); ++n) {
    if (bid == ancestor)
      return true;
    if (bid == tip)
      return false;
    auto it = block_txes_.find(bid);
    if (it == block_txes_.end())
      return false;
    bid = it->second.get().parent();
  }
  return false;
}

bool
RPCContext::invalidate_subtree(BlockTXID bid)
{
  std::scoped_lock guard(lock_);
  bool staged_auth = false;
  for (auto &[id, arc] : block_txes_) {
    if (!descends_from_locked(id, bid))
      continue;
    arc.get().invalidate();
    auto it = closed_blocks_.find(id);
    if (it != closed_blocks_.end() && it->second.staged_auth)
      staged_auth = true;
  }
  return staged_auth;
}

void
RPCContext::invalidate_siblings(BlockTXID committer)
{
  std::scoped_lock g(lock_);
  invalidate_siblings_locked(committer);
}

void
RPCContext::invalidate_siblings_locked(BlockTXID committer)
{
  for (auto &[id, arc] : block_txes_) {
    if (!descends_from_locked(id, committer)) {
      arc.get().invalidate();
    }
  }
}

void
RPCContext::begin_commit_publication(BlockTXID committer)
{
  std::scoped_lock g(lock_);
  CHECK(!commit_publishing_.load(std::memory_order_relaxed));
  commit_publishing_.store(true, std::memory_order_release);
  invalidate_siblings_locked(committer);
}

void
RPCContext::finish_commit_publication() noexcept
{
  commit_publishing_.store(false, std::memory_order_release);
  commit_publishing_.notify_all();
  // After the clear, so a woken coroutine's re-check observes it. The pool is
  // named explicitly: the committer usually runs on a worker of that very
  // pool, but tests finish publications from plain threads, where the
  // thread-local pool lookup broadcast() defaults to has nothing.
  publication_generation_.rmw([](auto &v) { ++v; });
  publication_generation_.broadcast(&default_threadpool());
}

x23::Async<void>
RPCContext::co_wait_for_no_commit_publishing()
{
  for (;;) {
    // The generation is read before the flag: a publication finishing
    // between the two bumps the generation, so the wait below returns
    // immediately rather than missing the wake.
    const auto generation = publication_generation_.load();
    if (!commit_publishing_.load(std::memory_order_acquire)) {
      co_return;
    }
    co_await publication_generation_.wait(generation);
  }
}

RPCContext::CommitPublicationGuard::CommitPublicationGuard(RPCContext &ctx,
                                                           BlockTXID committer)
  : ctx_(&ctx)
{
  ctx_->begin_commit_publication(committer);
}

RPCContext::CommitPublicationGuard::~CommitPublicationGuard()
{
  ctx_->finish_commit_publication();
}

HogDbStatus<void>
RPCContext::update_dbtip(BlockTXID bid, ConsensusValue value,
                         const StorageLongHash &db_hash)
{
  DbTip new_tip;
  bool network_hash_mismatch = false;
  bool timepoint_went_backwards = false;
  tip_.with([&](TipState &state) {
    DbTip &tip = state.tip;
    // The network hash is fixed for the life of the chain, but it lives in
    // the consensus value, which this replaces wholesale rather than carrying
    // forward the way default_wallet and network_config are. A caller that
    // builds a value without it moves the chain onto network zero, and
    // contracts reading GetNetworkHash then see a different network than
    // signatures are verified against. Genesis installs it -- the tip before
    // it is pre-genesis, at height -1 -- and every commit after must agree.
    if (tip.value.proposal_header.block_height >= 0 &&
        value.proposal_header.network_hash !=
            tip.value.proposal_header.network_hash) {
      network_hash_mismatch = true;
      return;
    }
    // Blocks only move forward in time. The timepoint reaches the db the same
    // way the network hash does -- carried on a consensus value that replaces
    // the tip wholesale -- so the same class of caller bug puts an older
    // timepoint on a newer block, and anything reading the chain back then
    // sees time run backwards across a commit. Equal is left alone: two
    // blocks sharing a nanosecond is implausible, not incoherent.
    if (tip.value.proposal_header.block_height >= 0 &&
        value.proposal_header.block_timepoint <
            tip.value.proposal_header.block_timepoint) {
      timepoint_went_backwards = true;
      return;
    }
    tip.value = std::move(value);
    tip.storage_long_hash = db_hash;
    tip.id = bid;
    current_committed_height_.store(tip.value.proposal_header.block_height,
                                    std::memory_order_relaxed);
    current_committed_id_.store(bid, std::memory_order_release);
    new_tip = tip;
  });
  if (network_hash_mismatch) [[unlikely]] {
    error("Refusing to commit block {}: its consensus value carries a "
          "different network hash than the committed tip",
          bid);
    return HogDbError(HogDbCode::kInternal);
  }
  if (timepoint_went_backwards) [[unlikely]] {
    error("Refusing to commit block {}: its consensus value carries a "
          "timepoint earlier than the committed tip's",
          bid);
    return HogDbError(HogDbCode::kInternal);
  }
  return get_db().write_dbtip(new_tip);
}

// Members are destroyed in reverse declaration order: invoke_txes_ goes
// first, so each leftover InvokeTX releases its BlockTX reference (possibly
// garbage collecting an abandoned block through remove_shutdown_block_tx(),
// whose state is declared before invoke_txes_ and is therefore still alive),
// and only then are the remaining BlockTXs destroyed.
RPCContext::~RPCContext() = default;

} // namespace hogd
