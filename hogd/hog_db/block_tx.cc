#include "hogd/hog_db/block_tx.h"

#include <cassert>
#include <exception>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "address_auth.hh"
#include "auth_rpc.hh"
#include "db_conflict.hh"
#include "hogd/base/compiler.h"
#include "hogd/base/log.h"
#include "hogd/base/perthread.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/base/xdr_util.h"
#include "hogd/crypto/lthash16.h"
#include "hogd/hog_db/db_hash.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock.h"
#include "hogd/hog_db/item_lock/auth_lock.h"
#include "hogd/hog_db/item_lock/balance_lock.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/item_lock/contract_refcount_lock.h"
#include "hogd/hog_db/item_lock/deletion_lock.h"
#include "hogd/hog_db/item_lock/pointer_lock.h"
#include "hogd/hog_db/status.h"
#include "rpc_types.hh"
#include "sched_db.hh"
#include "types.hh"
#include "x23/vec.h"
#include "x23/x23.h"

namespace hogd {

ATTRIBUTE_ALWAYS_INLINE HogDbStatus<int128_t>
BlockTX::do_lock(ItemLock &lock, const ItemChange &change,
                 const LockContext &ctx)
{
  return lock.try_atomic_change_lock(nullptr, &change, ctx);
}

ATTRIBUTE_ALWAYS_INLINE HogDbStatus<int128_t>
BlockTX::do_modify_lock(ItemLock &lock, const ItemChange &old_change,
                        const ItemChange &new_change, const LockContext &ctx)
{
  return lock.try_atomic_change_lock(&old_change, &new_change, ctx);
}

ATTRIBUTE_ALWAYS_INLINE void
BlockTX::do_unlock_item(ItemLock &lock, const ItemChange &change,
                        const LockContext &ctx)
{
  auto r = lock.try_atomic_change_lock(&change, nullptr, ctx);
  CHECK(r.has_value());
}

HogDbStatus<void>
BlockTX::release_balance(const Address &addr, int128_t delta)
{
  CHECK_GT(delta, 0);

  ItemKey key = make_address_balance_item_key(addr);
  auto *lock = addr_balance_locks_.insert_or_get(addr, [&] {
    return get_snapshot_cost_and_cache_data(key);
  });
  CHECK_PTR(lock);

  // A refund is credited to the committed balance. It is not a reservation
  // (#4095), so it is not admitted against what other transactions have
  // reserved on this lock, also when it is the first change to commit on it:
  // a lock nothing has committed on can carry reservations (#3014), such as
  // the credit of a push whose debit was refused and that has not rolled back
  // yet.
  //
  // When the refund is the first commit on the lock, the transaction reserved
  // nothing on this balance, so what it gives back is snapshot storage, and
  // you can't have snapshot storage items without a snapshot balance. The
  // credit is refused only if it takes that balance past INT128_MAX.
  LockContext ctx(&db_, block_height_, key, &cost_model_);
  auto r = lock->commit_balance_credit(delta, ctx);
  if (!r && is_invalidated()) [[unlikely]] {
    // A sibling may have already published this refund, so the duplicate
    // credit can overflow (#4899).
    return HogDbError(HogDbCode::kStaleBlock);
  }
  CHECK(r.has_value());
  return {};
}

HogDbStatus<std::pair<int128_t, ItemLockCacheData>>
BlockTX::get_snapshot_cost_and_cache_data(const ItemKey &key)
{
  auto snapshot_cost =
      db_.get_charged_storage_cost_and_cache_data(key, &cost_model_);
  if (!snapshot_cost) {
    // Corrupt persisted state: fail-stop here, with the key, rather than
    // after the executor round trip in the mempool's Unrecoverable CHECK.
    if (snapshot_cost.error() == HogDbCode::kCorruption)
      panic("corrupt persisted state under key {}", key);
    if (snapshot_cost.error() != HogDbCode::kNotFound) {
      return snapshot_cost.error();
    }
    assert(snapshot_cost.error() == HogDbCode::kNotFound);
    assert(!key.is_address_balance());

    return std::make_pair(0, ItemLockCacheData::from_none());
  }
  return *snapshot_cost;
}

HogDbStatus<BlockTX::LockResult>
BlockTX::lock(const ItemKey &key, ItemChange &change,
              std::optional<DbConflictCode> *conflict_reason)
{
  if (auto s = check_stale();
      !s || mode_ == BlockExecutionMode::kBlockExecutionModeViewing)
      [[unlikely]]
    return s ? HogDbError(HogDbCode::kInvalidExecutorBehavior) : s.error();
  // no storage cost for address balances.
  if (key.is_address_balance()) {

    auto *lock = addr_balance_locks_.insert_or_get(key.get_address(), [&] {
      return get_snapshot_cost_and_cache_data(
          make_address_balance_item_key(key.get_address()));
    });

    LockContext ctx(&db_, block_height_, key, &cost_model_);
    ctx.conflict_reason = conflict_reason;
    auto storage_cost = do_lock(*lock, change, ctx);
    if (!storage_cost) {
      return storage_cost.error();
    }
    return LockResult{.lock = lock, .storage_cost = 0};
  }

  auto *item = item_locks_.insert_or_get(key, [&] {
    return get_snapshot_cost_and_cache_data(key);
  });

  assert(item != nullptr);

  LockContext ctx(&db_, block_height_, key, &cost_model_);
  ctx.conflict_reason = conflict_reason;
  auto storage_cost = do_lock(*item, change, ctx);
  if (!storage_cost) {
    return storage_cost.error();
  }
  return LockResult{.lock = item, .storage_cost = *storage_cost};
}

HogDbStatus<int128_t>
BlockTX::modify_lock(ItemLock &lock, const ItemKey &key,
                     const ItemChange &old_change, const ItemChange &new_change,
                     std::optional<DbConflictCode> *conflict_reason)
{
  // no storage cost for address balances.
  if (key.is_address_balance()) {
    LockContext ctx(&db_, block_height_, key, &cost_model_);
    ctx.conflict_reason = conflict_reason;
    return do_modify_lock(lock, old_change, new_change, ctx)
        .and_then([](auto /*unused*/) -> HogDbStatus<int128_t> { return 0; });
  }

  LockContext ctx(&db_, block_height_, key, &cost_model_);
  ctx.conflict_reason = conflict_reason;
  auto r = do_modify_lock(lock, old_change, new_change, ctx);
  if (!r && is_invalidated()) [[unlikely]] {
    // Catches the narrow race where a sibling invalidated us *during*
    // do_modify_lock: its DAO block removal made an RCQ consume's past-block
    // re-read fail (e.g. kNotFound). This re-check is reliable because RAMDB
    // serializes that removal and this read through the same per-partition
    // mutex, so observing the removal happens-after the sibling's invalidate
    // store and this load sees it. A failure on a still-valid block (where the
    // re-check returns false) propagates unchanged -- a real invariant
    // violation, not staleness.
    return HogDbError(HogDbCode::kStaleBlock);
  }
  return r;
}

void
BlockTX::unlock(ItemLock &lock, const ItemKey &key, ItemChange &change)
{
  LockContext ctx(&db_, block_height_, key, &cost_model_);
  do_unlock_item(lock, change, ctx);
}

HogDbStatus<int128_t>
BlockTX::commit_change(ItemLock &lock, const ItemKey &key, ItemChange change)
{
  // TODO(geoff): In many cases we can evaluate here whether or not the item
  // change commit_change is a no-op.  In such cases, we can avoid acquiring the
  // lock.
  if (key.is_address_balance()) {
    LockContext ctx(&db_, block_height_, key, &cost_model_);
    auto r = lock.commit_change(std::move(change), ctx);
    if (!r.has_value()) {
      return r.error();
    }
    return 0;
  }
  LockContext ctx(&db_, block_height_, key, &cost_model_);
  // Only a deployment's first commit at its address moves refcounts. Work out
  // the moves while this commit may still be that one: once the lock is
  // finalized, it is not.
  ContractRefcountMoves moves;
  bool did_finalize = false;
  if (auto const *deployment = change.get_inner<DeployedContractData>();
      deployment != nullptr && !lock.is_finalized()) {
    auto m = contract_refcount_moves(key.get_address(),
                                     deployment->deployed_contract_hash().hash);
    if (!m) {
      return m.error();
    }
    moves = *m;
    ctx.did_finalize = &did_finalize;
  }
  auto r = lock.commit_change(std::move(change), ctx);
  if (r && did_finalize) {
    if (auto applied = apply_contract_refcount_moves(moves); !applied) {
      return applied.error();
    }
  }

  // Reject the commit if a sibling invalidated this block. An exclusive RCQ
  // commit revalidates against the live DAO and computes its committed cost
  // from that live metadata; a sibling that published a larger queue at this
  // key would make the committed cost exceed the reservation and trip
  // InvokeTX::commit()'s CHECK_LE (#2997). begin_commit_publication()
  // invalidates siblings *before* mutating the live DAO, so if this commit read
  // sibling-drifted metadata the invalidate is visible to this acquire load
  // (both the live-DAO read and the sibling's write serialize on the same
  // scalable_map bucket mutex). Bailing here lets InvokeTX::commit() abort the
  // doomed block before the CHECK_LE.
  if (is_invalidated()) [[unlikely]] {
    return HogDbError(HogDbCode::kStaleBlock);
  }
  return r;
}

HogDbStatus<ContractRefcountMoves>
BlockTX::contract_refcount_moves(const Address &addr, const SHA256Hash &hash)
{
  auto parent = db_.read_address_metadata(addr);
  if (!parent) {
    if (parent.error() != HogDbCode::kNotFound) {
      return parent.error();
    }
    return ContractRefcountMoves{.added = hash};
  }
  if (parent->hash == hash) {
    return ContractRefcountMoves{};
  }
  return ContractRefcountMoves{.added = hash, .removed = parent->hash};
}

HogDbStatus<void>
BlockTX::apply_contract_refcount_moves(
    const ContractRefcountMoves &moves) noexcept
try {
  if (moves.added) {
    contract_refcount_lock(*moves.added).add(1);
  }
  if (moves.removed) {
    contract_refcount_lock(*moves.removed).add(-1);
  }
  return {};
} catch (const std::exception &e) {
  // Setting up a refcount lock can allocate. Report a failure the way
  // ItemLock::commit_change does (#2266), and if logging throws too, noexcept
  // terminates.
  try {
    error("BlockTX::apply_contract_refcount_moves: allocation/internal "
          "failure: {}",
          e.what());
  } catch (...) {
    error("BlockTX::apply_contract_refcount_moves: allocation/internal "
          "failure (detail unavailable under memory pressure)");
  }
  return HogDbError{HogDbCode::kInternal};
}

ContractRefcountLock &
BlockTX::contract_refcount_lock(const SHA256Hash &hash)
{
  const ItemKey key = make_contract_refcount_item_key(hash);
  auto *item = item_locks_.insert_or_get(key, [&] {
    return get_snapshot_cost_and_cache_data(key);
  });
  CHECK_PTR(item);
  return item->contract_refcount(
      LockContext(&db_, block_height_, key, &cost_model_));
}

HogDbStatus<std::optional<x23::BufView>>
BlockTX::get_concurrent_rcq_entry(const ItemKey &key, uint32_t index)
{
  auto *lock = item_locks_.get(key);
  if (!lock) {
    // Key was deleted and recreated as an RCQ in the same tx, or the lock
    // doesn't exist yet. A freshly-created queue has no concurrent entries.
    return std::nullopt;
  }
  return lock->get_concurrent_entry(index);
}

HogDbStatus<int128_t>
BlockTX::read_nnint128_base(const ItemKey &key)
{
  if (auto s = check_stale(); !s) [[unlikely]]
    return s.error();
  auto *lock = item_locks_.get(key);
  if (!lock) {
    if (!key.is_contract_data()) {
      auto r = db_.read_nnint128(key);
      if (!r) {
        if (r.error() == HogDbCode::kNotFound ||
            r.error() == HogDbCode::kTypeMismatch) {
          return 0;
        }
        return r.error();
      }
      return *r;
    }

    auto snapshot = get_snapshot_cost_and_cache_data(key);
    if (!snapshot) {
      return snapshot.error();
    }
    lock = item_locks_.insert_or_get(key, *snapshot);
    CHECK_PTR(lock);
  }

  auto base = lock->get_cached_nnint128_base();
  if (base) {
    return *base;
  }
  return 0;
}

HogDbStatus<int128_t>
BlockTX::read_balance_base(const Address &addr)
{
  if (auto s = check_stale(); !s) [[unlikely]]
    return s.error();
  auto *lock = addr_balance_locks_.get(addr);
  if (!lock) {
    return db_.read_address_balance(addr);
  }
  auto base = lock->get_cached_nnint128_base();
  return base.has_value() ? *base : 0;
}

HogDbStatus<void>
BlockTX::commit(WorkerPool &pool)
{
  if (is_poisoned()) {
    return HogDbError(HogDbCode::kInternal);
  }
  if (!changeset_.has_value() ||
      mode_ == BlockExecutionMode::kBlockExecutionModeViewing) {
    return HogDbError(mode_ == BlockExecutionMode::kBlockExecutionModeViewing
                          ? HogDbCode::kInvalidExecutorBehavior
                          : HogDbCode::kInternal);
  }
  // apply() is the point of no return: it mutates RAMDB in place with no
  // rollback, and once it succeeds the changeset is consumed. An exception
  // escaping commit() (e.g. std::bad_alloc while copying auth notifications
  // after the apply) would unwind into the RPC dispatch layer, which turns it
  // into an ordinary error reply — leaving this process alive with RAMDB ahead
  // of the published DbTip and no auth/balance fanout for the applied block
  // (issue #2378). Fail stop instead: the durable commit has not run yet, so a
  // restart recovers cleanly at the parent block.
  try {
    if (auto r = db_.apply(*changeset_, pool); !r) {
      // An error status has the same no-rollback consequence as an exception:
      // a failure partway through a multi-key ChangeSet (e.g. an allocator
      // kNoMemory after an earlier put is already live) leaves a prefix of this
      // block's writes in the DAO while the published DbTip stays at the
      // parent. Returning the error would let a later block close from that
      // stale parent and compute a hash inconsistent with the live DAO (issue
      // #3930). Fail stop just like the handlers below; a throw while panic()
      // formats is caught by them and still terminates.
      panic("BlockTX::commit(): db_.apply() failed ({}); RAMDB has no rollback "
            "and may be ahead of the published DB tip",
            r.error());
    }
    changeset_.reset();

    // Extract auth/balance data (parallel destructive, no DAO writes).
    PerThread<KeyChangeBatch> key_changes;

    item_locks_.for_each_parallel_destructive_among_workers(
        [&key_changes, this](std::pair<const ItemKey &, const ItemLock &> v) {
          if (!v.second.is_finalized()) {
            return;
          }

          if (v.first.is_address_auth_data()) {
            if (auto const *inner =
                    v.second.get_inner<PointerLock<AuthLock>>()) {
              // A lock that wrote no row changed nothing auth can see.
              if (inner->get()->writes_row()) {
                key_changes->emplace_back(
                    v.first.to_contract_address(),
                    x23::Ptr<AddressAuthData>(new AddressAuthData(
                        inner->get()->build_result(block_height_))));
              }
            }
            else if (v.second.get_inner<DeletionLock>()) {
              key_changes->emplace_back(v.first.to_contract_address(), nullptr);
            }
            else {
              panic("unsupported type at auth data key: {}", v.first);
            }
          }
        },
        pool);

    PerThread<std::vector<Delta>> balance_deltas;

    addr_balance_locks_.for_each_parallel_destructive_among_workers(
        [&balance_deltas,
         this](std::pair<const Address &, const ItemLock &> v) {
          if (!v.second.is_finalized()) {
            return;
          }

          auto const *inner = v.second.get_inner<BalanceLock>();
          CHECK(inner != nullptr);

          // Forward the committed delta (which accounts for the storage cost
          // charged when a balance is created for the first time), not the raw
          // delta — otherwise the scheduler would observe a value larger than
          // the balance actually committed to the DB by the balance creation
          // cost.
          auto value = inner->get_committed_delta(
              LockContext(&db_, block_height_,
                          make_address_balance_item_key(v.first),
                          &cost_model_));

          if (value == 0) {
            return;
          }

          balance_deltas->push_back(Delta{.address = v.first.get_raw(),
                                          .native_token_delta = to_xdr(value)});
        },
        pool);

    background_commit_worker_.submit_job(block_height_, std::move(key_changes),
                                         std::move(balance_deltas));
  } catch (const std::exception &e) {
    // panic() formats its message with allocating calls and is not noexcept,
    // so under the same memory pressure that got us here it could throw and
    // escape this handler, defeating the fail stop. The noexcept wrapper
    // turns any such throw into std::terminate().
    [&e]() noexcept {
      panic("exception during BlockTX::commit(); RAMDB has no rollback and "
            "may be ahead of the published DB tip: {}",
            e.what());
    }();
  } catch (...) {
    []() noexcept {
      panic("exception during BlockTX::commit(); RAMDB has no rollback and "
            "may be ahead of the published DB tip");
    }();
  }

  return {};
}

HogDbStatus<void>
BlockTX::close_skip_hash_for_testing(WorkerPool &pool)
{
  if (is_poisoned()) {
    return HogDbError(HogDbCode::kInternal);
  }
  ChangeSet changes = db_.create_changeset(/*compute_hash=*/false);
  if (auto r = stage_locks(changes, pool); !r) {
    return r;
  }
  changeset_ = std::move(changes);
  return {};
}

HogDbStatus<StorageLongHash>
BlockTX::close(const StorageLongHash &base_hash, WorkerPool &pool)
{
  if (is_poisoned()) {
    return HogDbError(HogDbCode::kInternal);
  }
  ChangeSet changes = db_.create_changeset(/*compute_hash=*/true);
  if (auto r = stage_locks(changes, pool); !r) {
    return r.error();
  }

  LtHash16 delta = changes.close();
  changeset_ = std::move(changes);

  LtHash16 final_hash = lthash16_from_db_hash(base_hash);
  final_hash += delta;
  return db_hash_from_lthash16(final_hash);
}

HogDbStatus<void>
BlockTX::stage_locks(ChangeSet &changes, WorkerPool &pool)
{
  std::mutex err_lock;
  HogDbStatus<void> status;

  item_locks_.for_each_parallel_among_workers(
      [&](std::pair<const ItemKey &, ItemLock &> v) {
        if (!v.second.is_finalized()) {
          return;
        }
        auto r = v.second.stage_committed_changes(
            LockContext(&db_, block_height_, v.first, &cost_model_), changes);
        if (!r) [[unlikely]] {
          std::scoped_lock guard(err_lock);
          status = r;
        }
      },
      pool);

  if (!status) {
    return status;
  }

  addr_balance_locks_.for_each_parallel_among_workers(
      [&](std::pair<const Address &, ItemLock &> v) {
        if (!v.second.is_finalized()) {
          return;
        }
        auto r = v.second.stage_committed_changes(
            LockContext(&db_, block_height_,
                        make_address_balance_item_key(v.first), &cost_model_),
            changes);
        if (!r) [[unlikely]] {
          std::scoped_lock guard(err_lock);
          status = r;
        }
      },
      pool);

  return status;
}

} // namespace hogd
