#include "hogd/hog_db/item_lock.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <format>
#include <limits>
#include <mutex>
#include <optional>
#include <type_traits>
#include <variant>

#include "db_conflict.hh"
#include "hogd/base/cleanup.h"
#include "hogd/base/compiler.h"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/balance_lock.h"
#include "hogd/hog_db/item_lock/bytestring_lock.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/item_lock/deletion_lock.h"
#include "hogd/hog_db/item_lock/exclusive_lock.h"
#include "hogd/hog_db/item_lock/new_contract_lock.h"
#include "hogd/hog_db/item_lock/new_deployment_lock.h"
#include "hogd/hog_db/item_lock/nnint128_lock.h"
#include "hogd/hog_db/item_lock/outbox_lock.h"
#include "hogd/hog_db/item_lock/pointer_lock.h"
#include "hogd/hog_db/item_lock/replay_cache_lock.h"
#include "hogd/hog_db/status.h"
#include "x23/testlock.h"
#include "x23/vec.h"

namespace hogd {

namespace {

int128_t
snapshot_cost_transform(int128_t local_cost, int128_t snapshot_cost,
                        bool is_permanent_exclusive)
{
  if (is_permanent_exclusive) {
    return local_cost - snapshot_cost;
  }
  return std::max<int128_t>(local_cost - snapshot_cost, 0);
}

// Lock contents that own memory until the lock's first commit and then move it
// into the block's arena (e.g. BytestringLock): copy_for_publication() makes
// the arena copy without lock_ held, and publish() switches to it under lock_,
// before the lock is published to readers that do not take lock_, returning
// what the contents owned for the caller to free.
template<typename Contents>
concept publishes_on_commit =
    requires(Contents &contents, const typename Contents::change_type &change,
             const LockContext &ctx) {
      contents.publish(Contents::copy_for_publication(change, ctx));
    };

} // namespace

HogDbStatus<int128_t>
ItemLock::try_atomic_change_lock(const ItemChange *before,
                                 const ItemChange *after,
                                 const LockContext &ctx)
{
  auto ctx_with_snapshot = ctx;
  ctx_with_snapshot.item_lock_snapshot_cost = snapshot_cost_;

  auto lock_state = lock_state_.load(std::memory_order_acquire);

  if (lock_state == kFinalized) {
    return handle_try_atomic_from_finalized(before, after, ctx_with_snapshot);
  }

  if (lock_state == kFinalizedPermamentExclusiveLock) {
    return ctx.conflict(DbConflictCode::ExclusiveLockDenied);
  }
  CHECK_EQ(lock_state, kUncommitted);

  std::unique_lock<x23::TestLock> lock(lock_);

  // Recheck after acquiring the mutex: an exclusive commit may have
  // finalized while we were waiting.
  lock_state = lock_state_.load(std::memory_order_acquire);
  if (lock_state == kFinalizedPermamentExclusiveLock) {
    return ctx.conflict(DbConflictCode::ExclusiveLockDenied);
  }
  if (lock_state == kFinalized) {
    lock.unlock();
    return handle_try_atomic_from_finalized(before, after, ctx_with_snapshot);
  }

  if (before == nullptr) {
    CHECK_PTR(after);

    if constexpr (is_debug_build()) {
      if (ctx.key.is_address_balance()) {
        CHECK(after->is_balance());
      }
    }
    return handle_uncommitted_try_new_lock(after, ctx_with_snapshot, lock);
  }

  if (after == nullptr) {
    CHECK_PTR(before);
    handle_release_uncommitted_lock(before, ctx_with_snapshot, lock);
    // this value should be ignored, so returning a value that is obviously
    // invalid
    return std::numeric_limits<int128_t>::max();
  }

  CHECK_PTR(before);
  CHECK_PTR(after);
  CHECK_GT(pending_refcount_, 0U);
  // No need to modify pending_refcount_ here -- we already have a reference and
  // don't need to release it, as both before and after are non-null.
  return handle_try_atomic_from_pending(before, after, ctx_with_snapshot, lock);
}

HogDbStatus<int128_t>
ItemLock::commit_change(ItemChange change, const LockContext &ctx) noexcept
try {
  bool did_finalize = false;
  std::unique_lock<x23::TestLock> lock(lock_, std::defer_lock);

  if (change.is_exclusive()) {
    lock.lock();
    CHECK_EQ(pending_refcount_, 1U);

    prepare_lock_contents(&change, ctx, lock);

    auto admission_result = std::visit(
        [&](auto &lock) -> HogDbStatus<int128_t> {
          using lock_t = std::decay_t<decltype(lock)>;
          if constexpr (std::is_same_v<lock_t, std::monostate> ||
                        std::is_same_v<lock_t, ExclusiveLock>) {
            panic("bad exclusive state");
          }
          else {
            using change_type = typename lock_t::change_type;
            auto const *inner = change.get_inner<change_type>();
            CHECK_PTR(inner);
            return lock.try_atomic_change_lock(nullptr, inner, ctx);
          }
        },
        lock_contents_);

    if (!admission_result.has_value()) {
      return admission_result.error();
    }

    // The committing transaction is the only holder, so nobody waits on the
    // copy made here under lock_.
    std::visit(
        [&](auto &contents) {
          using contents_t = std::decay_t<decltype(contents)>;
          if constexpr (publishes_on_commit<contents_t>) {
            auto const *inner =
                change.get_inner<typename contents_t::change_type>();
            CHECK_PTR(inner);
            contents.publish(contents_t::copy_for_publication(*inner, ctx));
          }
        },
        lock_contents_);
    // The finalized state is published below, after this change has committed
    // on the typed lock and with lock_ still held.  Once it is visible, other
    // transactions commit on the typed lock without taking lock_, and the
    // exclusive change must be the typed lock's first commit: it reserved as
    // the only holder of the item, and an RCQ lock settles the snapshot cost
    // on whichever commit reaches it first (#4977).
    did_finalize = true;
  }
  else {
    auto old_state = std::visit(
        [&](auto &contents) -> uint32_t {
          using contents_t = std::decay_t<decltype(contents)>;
          if constexpr (publishes_on_commit<contents_t>) {
            if (lock_state_.load(std::memory_order_acquire) == kUncommitted) {
              auto const *inner =
                  change.get_inner<typename contents_t::change_type>();
              CHECK_PTR(inner);
              auto committed = contents_t::copy_for_publication(*inner, ctx);
              // Freed after lock_ is released.
              decltype(contents.publish(committed)) released;
              std::unique_lock<x23::TestLock> ul(lock_);
              if (lock_state_.load(std::memory_order_relaxed) == kUncommitted) {
                released = contents.publish(committed);
              }
              return lock_state_.exchange(kFinalized,
                                          std::memory_order_acq_rel);
            }
          }
          return lock_state_.exchange(kFinalized, std::memory_order_acq_rel);
        },
        lock_contents_);
    CHECK_NE(old_state, kFinalizedPermamentExclusiveLock);
    did_finalize = (old_state == kUncommitted);
  }

  auto cost = std::visit(
      [&](auto &lock) -> int128_t {
        using lock_t = std::decay_t<decltype(lock)>;
        if constexpr (std::is_same_v<lock_t, std::monostate> ||
                      std::is_same_v<lock_t, ExclusiveLock>) {
          panic("bad finalized state");
        }
        else {
          auto *inner = change.get_inner<typename lock_t::change_type>();
          CHECK_PTR(inner);
          return lock.commit_change(did_finalize, snapshot_cost_, *inner, ctx);
        }
      },
      lock_contents_);

  if (lock.owns_lock()) {
    CHECK(change.is_exclusive() || change.is_permanent_exclusive());
    auto target_state = change.is_permanent_exclusive()
                            ? kFinalizedPermamentExclusiveLock
                            : kFinalized;
    auto old_state =
        lock_state_.exchange(target_state, std::memory_order_acq_rel);
    CHECK_EQ(old_state, kUncommitted);
  }
  return cost;
} catch (const std::exception &e) {
  // An allocation failure (bad_alloc / length_error / bad_array_new_length,
  // all derived from std::exception) can throw partway through commit, leaving
  // the lock partially mutated -- e.g. an RCQ consume marker published without
  // the matching balance entry that block close uses to reject it (issue
  // #2266).  We cannot safely roll the in-memory state back, so surface
  // kInternal: the RPC layer maps it to an unrecoverable error and halts the
  // node, rather than leaving a half-committed lock to be staged later.  The
  // noexcept specifier guarantees that even an exception outside this family
  // terminates here instead of being downgraded to a recoverable SYSTEM_ERR by
  // the SRPC dispatcher.
  //
  // The log emission itself formats via std::format and can allocate, so under
  // the same OOM it may throw again.  Fall back to a static, unformatted
  // message (far less likely to allocate) so the failure is never silent.  If
  // even that throws, the noexcept boundary terminates -- an acceptable last
  // resort.
  try {
    error("ItemLock::commit_change: unrecoverable allocation/internal failure: "
          "{}",
          e.what());
  } catch (...) {
    error("ItemLock::commit_change: unrecoverable allocation/internal failure "
          "(detail unavailable under memory pressure)");
  }
  return HogDbError{HogDbCode::kInternal};
}

HogDbStatus<void>
ItemLock::commit_balance_credit(int128_t delta, const LockContext &ctx)
{
  if (lock_state_.load(std::memory_order_acquire) == kUncommitted) {
    std::unique_lock<x23::TestLock> lock(lock_);

    // Recheck after acquiring the mutex. A transaction that holds the lock
    // finalizes it when it commits, and does not take the mutex for that, so
    // the state can also change below. The credit is then still admitted as a
    // first commit, which is the stricter of the two, and the lock ends up
    // finalized with the BalanceLock that transaction installed.
    if (lock_state_.load(std::memory_order_acquire) == kUncommitted) {
      const bool unheld = pending_refcount_ == 0;
      if (unheld) {
        const ItemChange credit{Balance(delta)};
        prepare_lock_contents(&credit, ctx, lock);
      }
      auto *balance = std::get_if<BalanceLock>(&lock_contents_);
      if (balance == nullptr) {
        return ctx.conflict(DbConflictCode::TypeMismatch);
      }
      if (auto admitted = balance->admit_first_committed_credit(delta, ctx);
          !admitted) {
        if (unheld) {
          reset_lock_contents(lock);
        }
        return admitted;
      }
      // With the mutex held, so that a transaction waiting for it finds the
      // lock finalized and its contents installed.
      auto old_state =
          lock_state_.exchange(kFinalized, std::memory_order_acq_rel);
      CHECK_NE(old_state, kFinalizedPermamentExclusiveLock);
    }
  }

  CHECK_EQ(lock_state_.load(std::memory_order_acquire), kFinalized);
  auto *balance = std::get_if<BalanceLock>(&lock_contents_);
  if (balance == nullptr) {
    return ctx.conflict(DbConflictCode::TypeMismatch);
  }
  balance->add_committed_credit(delta);
  return {};
}

HogDbStatus<int128_t>
ItemLock::handle_try_atomic_from_finalized(const ItemChange *before,
                                           const ItemChange *after,
                                           const LockContext &ctx)
{
  CHECK(!std::holds_alternative<std::monostate>(lock_contents_));
  CHECK(!std::holds_alternative<ExclusiveLock>(lock_contents_));
  CHECK(before == nullptr || (!before->is_exclusive()));

  if (after != nullptr && after->is_exclusive()) {
    return ctx.conflict(DbConflictCode::ExclusiveLockDenied);
  }

  auto local_cost = std::visit(
      [&](auto &lock) -> HogDbStatus<int128_t> {
        using lock_t = std::decay_t<decltype(lock)>;

        if constexpr (std::is_same_v<lock_t, std::monostate> ||
                      std::is_same_v<lock_t, ExclusiveLock>) {
          panic("finalized bad state");
        }
        else {
          using change_type = typename lock_t::change_type;

          change_type const *before_inner = nullptr;
          if (before != nullptr) {
            before_inner = before->get_inner<change_type>();
            CHECK_PTR(before_inner);
          }

          change_type const *after_inner = nullptr;
          if (after != nullptr) {
            after_inner = after->get_inner<change_type>();
            if (after_inner == nullptr) {
              return ctx.conflict(DbConflictCode::TypeMismatch);
            }
          }
          return lock.try_atomic_change_lock(before_inner, after_inner, ctx);
        }
      },
      lock_contents_);
  if (!local_cost.has_value()) {
    return local_cost;
  }
  CHECK((before == nullptr || !before->is_permanent_exclusive()) &&
        (after == nullptr || !after->is_permanent_exclusive()));

  return snapshot_cost_transform(local_cost.value(), snapshot_cost_, false);
}

// pending_refcount_ is the number of transactions that have successfully
// acquired a ref on this lock.  Does not include current transaction if before
// is nullptr.
HogDbStatus<int128_t>
ItemLock::handle_try_atomic_from_pending(
    const ItemChange *before, const ItemChange *after, const LockContext &ctx,
    std::unique_lock<x23::TestLock> const &ul)
{
  CHECK(!std::holds_alternative<std::monostate>(lock_contents_));
  CHECK(ul.owns_lock());
  CHECK(before == nullptr || pending_refcount_ > 0);

  bool before_holds_exclusive_lock =
      (before != nullptr && before->is_exclusive());

  if (before_holds_exclusive_lock) {
    CHECK(std::holds_alternative<ExclusiveLock>(lock_contents_));
    // If after is nullptr, this case is handled elsewhere
    // (handle_release_uncommitted_lock)
    CHECK_PTR(after);

    if (after->is_exclusive()) {
      auto res = std::get<ExclusiveLock>(lock_contents_)
                     .try_atomic_change_lock(before, after, ctx);
      if (!res.has_value()) {
        return res;
      }
      return snapshot_cost_transform(*res, snapshot_cost_,
                                     after->is_permanent_exclusive());
    }

    // downgrade from exclusive to non-exclusive
    prepare_lock_contents(after, ctx, ul);

    // before might be a different type of change, which is incompatible with
    // the type-specific lock API.  So when downgrading from exclusive to
    // non-exclusive, we perform the type-specific locking as though no lock
    // were held.
    auto res = std::visit(
        [&](auto &lock) -> HogDbStatus<int128_t> {
          using lock_t = std::decay_t<decltype(lock)>;
          if constexpr (std::is_same_v<lock_t, std::monostate> ||
                        std::is_same_v<lock_t, ExclusiveLock>) {
            panic("bad pending state");
          }
          else {
            using change_type = typename lock_t::change_type;
            auto const *after_inner = after->get_inner<change_type>();
            CHECK_PTR(after_inner);
            return lock.try_atomic_change_lock(nullptr, after_inner, ctx);
          }
        },
        lock_contents_);
    if (!res.has_value()) {
      return res;
    }
    CHECK(!after->is_permanent_exclusive());
    return snapshot_cost_transform(res.value(), snapshot_cost_, false);
  }

  if (after != nullptr && after->is_exclusive()) {
    CHECK(!before_holds_exclusive_lock);
    // upgrading from non-exclusive to exclusive

    if (before == nullptr && pending_refcount_ > 0) {
      // we do not have a lock, and some other transaction already has a ref on
      // this lock. Cannot acquire in exclusive mode
      return ctx.conflict(DbConflictCode::ExclusiveLockDenied);
    }

    if (before != nullptr && pending_refcount_ > 1) {
      CHECK(!before->is_exclusive());
      // we have a lock, but some other transaction already has a ref on this
      // lock. Cannot acquire in exclusive mode
      return ctx.conflict(DbConflictCode::ExclusiveLockDenied);
    }

    CHECK((before == nullptr && pending_refcount_ == 0) ||
          (before != nullptr && pending_refcount_ == 1));

    // Validate the exclusive change before replacing lock_contents_ so the
    // upgrade is failure-atomic. set_exclusive_lock() overwrites the prior
    // (non-exclusive) lock variant, and the validation is fallible (e.g. an
    // RCQ delta can fail exclusive validation); the lock variant is not
    // movable, so we cannot snapshot-and-restore it. ExclusiveLock is
    // stateless and its validator reads only `after`/`ctx`, so validating on
    // a temporary is equivalent to validating the installed lock. On failure
    // lock_contents_ is left untouched instead of poisoned with an
    // ExclusiveLock that no longer matches the change the transaction retains.
    //
    // This equivalence holds only while ExclusiveLock carries no state: if it
    // ever gains members, validating a throwaway temporary would discard state
    // that the installed lock needs, so this failure-atomic path must be
    // revisited (move the validated lock into lock_contents_ on success rather
    // than reconstructing it via set_exclusive_lock()). See issue #3152.
    static_assert(std::is_empty_v<ExclusiveLock>,
                  "ExclusiveLock must stay stateless for the failure-atomic "
                  "exclusive upgrade to validate on a temporary; see #3152");
    ExclusiveLock exclusive_lock;
    auto res = exclusive_lock.try_atomic_change_lock(before, after, ctx);
    if (!res.has_value()) {
      return res;
    }
    set_exclusive_lock(ul);
    return snapshot_cost_transform(*res, snapshot_cost_,
                                   after->is_permanent_exclusive());
  }

  auto local_cost = std::visit(
      [&](auto &lock) -> HogDbStatus<int128_t> {
        using lock_t = std::decay_t<decltype(lock)>;

        if constexpr (std::is_same_v<lock_t, std::monostate>) {
          panic("bad pendingstate");
        }
        else if constexpr (std::is_same_v<lock_t, ExclusiveLock>) {
          return ctx.conflict(DbConflictCode::ExclusiveLockDenied);
        }
        else {
          using change_type = typename lock_t::change_type;

          change_type const *before_inner = nullptr;
          if (before != nullptr) {
            before_inner = before->get_inner<change_type>();
            CHECK_PTR(before_inner);
          }

          change_type const *after_inner = nullptr;
          if (after != nullptr) {
            after_inner = after->get_inner<change_type>();
            if (after_inner == nullptr) {
              return ctx.conflict(DbConflictCode::TypeMismatch);
            }
          }

          return lock.try_atomic_change_lock(before_inner, after_inner, ctx);
        }
      },
      lock_contents_);

  if (!local_cost.has_value()) {
    return local_cost;
  }

  bool is_permanent_exclusive =
      after != nullptr && after->is_permanent_exclusive();
  return snapshot_cost_transform(local_cost.value(), snapshot_cost_,
                                 is_permanent_exclusive);
}

HogDbStatus<int128_t>
ItemLock::handle_uncommitted_try_new_lock(const ItemChange *after,
                                          const LockContext &ctx,
                                          std::unique_lock<x23::TestLock> &ul)
{
  // A first admission installs the lock before taking a reference. Undo the
  // install on any exit that leaves no reference, error return or throw, so
  // a same-key retry does not find a half-built lock (#3000).
  Defer undo_install{[&] {
    if (pending_refcount_ == 0) {
      reset_lock_contents(ul);
    }
  }};

  if (pending_refcount_ == 0) {
    CHECK(std::holds_alternative<std::monostate>(lock_contents_));
    CHECK_PTR(after);
    prepare_lock_contents(after, ctx, ul);
  }

  auto res = handle_try_atomic_from_pending(nullptr, after, ctx, ul);
  if (res.has_value()) {
    pending_refcount_++;
  }
  return res;
}

void
ItemLock::handle_release_uncommitted_lock(
    const ItemChange *before, const LockContext &ctx,
    std::unique_lock<x23::TestLock> const &ul)
{
  CHECK(ul.owns_lock());
  CHECK_GT(pending_refcount_, 0U);
  CHECK_PTR(before);
  pending_refcount_--;
  if (pending_refcount_ == 0) {
    reset_lock_contents(ul);
    return;
  }

  auto res = handle_try_atomic_from_pending(before, nullptr, ctx, ul);
  if (!res.has_value()) {
    panic("failed to release uncommitted lock");
  }
}

void
ItemLock::set_exclusive_lock(std::unique_lock<x23::TestLock> const &ul)
{
  CHECK(ul.owns_lock());
  CHECK_LE(pending_refcount_, 1U);
  lock_contents_.emplace<ExclusiveLock>();
}

void
ItemLock::prepare_lock_contents(const ItemChange *after,
                                const LockContext & /*ctx*/,
                                std::unique_lock<x23::TestLock> const &ul)
{
  CHECK((pending_refcount_ == 0 &&
         std::holds_alternative<std::monostate>(lock_contents_)) ||
        (pending_refcount_ == 1 &&
         std::holds_alternative<ExclusiveLock>(lock_contents_)));

  CHECK_PTR(after);
  CHECK(ul.owns_lock());

  if (after->is_bytes()) {
    auto const *bytes = after->get_inner<Bytes>();
    CHECK_PTR(bytes);
    lock_contents_.emplace<BytestringLock>(bytes->value_view());
    return;
  }

  if (after->is_nnint128()) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access)
    lock_contents_.emplace<NNInt128Lock>(
        after->get_raw_nnint128().value().base());
    // NOLINTEND(bugprone-unchecked-optional-access)
    return;
  }

  if (after->is_balance()) {
    CHECK(snapshot_type_ == kItemLockCacheDataBalance);
    // balance_base_ holds the snapshot balance, or INT128_MIN when the balance
    // is missing (see set_snapshot_data). Balances are always nonnegative, so
    // decode it back to a real optional here: any nonnegative value is a
    // present balance, and the only valid negative value is the sentinel.
    // Decoding explicitly keeps the sentinel from reaching BalanceLock through
    // an implicit int128_t -> optional conversion, which would present a
    // missing balance as a real INT128_MIN base and grant near-unlimited add
    // capacity (#3809).
    std::optional<int128_t> snapshot_balance;
    if (balance_base_ >= 0) {
      snapshot_balance = balance_base_;
    }
    else {
      CHECK(balance_base_ == std::numeric_limits<int128_t>::min());
    }
    lock_contents_.emplace<BalanceLock>(snapshot_balance);
    return;
  }

  if (after->is_deletion()) {
    lock_contents_.emplace<DeletionLock>();
    return;
  }

  if (after->is_create_contract()) {
    // Read the change in place: to_new_contract() would copy the whole
    // contract into an optional before NewContractLock copies it again.
    auto const *new_contract = after->get_inner<NewContractData>();
    CHECK_PTR(new_contract);
    lock_contents_.emplace<NewContractLock>(new_contract->new_contract());
    return;
  }

  if (after->is_deploy_contract()) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access)
    lock_contents_.emplace<NewDeploymentLock>(
        after->to_new_deployment().value().deployed_contract_hash());
    // NOLINTEND(bugprone-unchecked-optional-access)
    return;
  }

  if (after->is_auth_data()) {
    // Read the change in place: to_auth_data() would copy the whole auth
    // table into an optional before AuthLock copies its base again.
    auto const *auth_data = after->get_inner<PointerItem<AuthDataItem>>();
    CHECK_PTR(auth_data);
    lock_contents_.emplace<PointerLock<AuthLock>>(
        (*auth_data)->base_auth_data(), (*auth_data)->row_exists());
    return;
  }

  if (after->is_replay_cache()) {
    // ReplayCacheLock lazily loads replay cache data in try_atomic_change_lock,
    // so we don't pass in base snapshot data here like we do with most types.
    lock_contents_.emplace<PointerLock<ReplayCacheLock>>();
    return;
  }

  if (after->is_retrocausal_queue()) {
    lock_contents_.emplace<PointerLock<RetrocausalQueueLock>>();
    return;
  }

  if (after->is_outbox()) {
    // Outboxes have no snapshot: every block starts from an empty outbox.
    lock_contents_.emplace<OutboxLock>();
    return;
  }

  panic("unsupported change type");
}

void
ItemLock::reset_lock_contents(std::unique_lock<x23::TestLock> const &ul)
{
  CHECK(ul.owns_lock());
  CHECK_EQ(pending_refcount_, 0U);

  lock_contents_ = std::monostate{};
}

std::optional<x23::BufView>
ItemLock::get_concurrent_entry(uint32_t index) const
{
  // Only an ordinary finalized lock publishes its entries to later readers.
  //
  // kUncommitted: nothing is published yet, and lock_contents_ may still be
  // changing under mtx_.
  //
  // kFinalizedPermamentExclusiveLock: the committer's inserts are in
  // lock_contents_, but this lock refuses every later lock request in the
  // block. That includes the observation-only delta a validator pushes to
  // replay a read of the entry, so an entry served here would let the proposer
  // commit a transaction (a peek, or an observation kept after a TryInvoke
  // child's push conflicts and is rolled back) that every validator rejects
  // with ExecResultTxNonDeterministicError. No later transaction in the block
  // can consume or observe these entries, so the read reports none.
  //
  // The check is stable: a lock leaves kUncommitted at most once, and never
  // moves between kFinalized and kFinalizedPermamentExclusiveLock, so an entry
  // served from kFinalized stays observable for the rest of the block.
  auto lock_state = lock_state_.load(std::memory_order_acquire);
  if (lock_state != kFinalized) {
    return std::nullopt;
  }

  return std::visit(
      [index](auto const &lock) -> std::optional<x23::BufView> {
        using lock_t = std::decay_t<decltype(lock)>;
        if constexpr (std::is_same_v<lock_t,
                                     PointerLock<RetrocausalQueueLock>>) {
          return lock.get()->get_concurrent_entry(index);
        }
        else {
          // Lock is in exclusive/deletion/other state (e.g. after a delete
          // that was followed by RCQ operations in the same tx). No concurrent
          // entries exist in this lock.
          return std::nullopt;
        }
      },
      lock_contents_);
}

HogDbStatus<void>
ItemLock::stage_committed_changes(const LockContext &ctx,
                                  ChangeSet &changes) const
{
  CHECK(is_finalized());
  CHECK(!std::holds_alternative<std::monostate>(lock_contents_));
  CHECK(!std::holds_alternative<ExclusiveLock>(lock_contents_));

  // Clean up auxiliary keys when the snapshot type had them but the committed
  // type doesn't. Currently only RCQ has auxiliary keys (block entries at
  // Prefix::kRetrocausalQueueBlock).
  //
  // Case 1 (snapshot RCQ → committed RCQ): handled by
  //   RetrocausalQueueLock::stage_committed_changes via normal consume pruning.
  // Case 2 (snapshot RCQ → committed non-RCQ, non-Deletion): handled here.
  // DeletionLock handles its own cleanup via DAO type read.
  if (snapshot_has_auxiliary_keys()) {
    // Currently only RCQ has auxiliary keys. If a new aux-key type is added
    // to snapshot_has_auxiliary_keys(), its cleanup path must be added here.
    CHECK(snapshot_type_ == kItemLockCacheDataRCQ);

    auto committed_is_rcq =
        std::holds_alternative<PointerLock<RetrocausalQueueLock>>(
            lock_contents_);
    auto committed_is_deletion =
        std::holds_alternative<DeletionLock>(lock_contents_);
    if (!committed_is_rcq && !committed_is_deletion) {
      if (auto r =
              RetrocausalQueueLock::cleanup_on_deletion(ctx, changes,
                                                        /*keep_metadata=*/true);
          !r) {
        return r;
      }
    }
  }

  return std::visit(
      [&](auto &lock) -> HogDbStatus<void> {
        using LockType = std::decay_t<decltype(lock)>;
        if constexpr (std::is_same_v<LockType, std::monostate> ||
                      std::is_same_v<LockType, ExclusiveLock>) {
          panic("bad finalized state");
        }
        else {
          return lock.stage_committed_changes(ctx, changes);
        }
      },
      lock_contents_);
}

} // namespace hogd
