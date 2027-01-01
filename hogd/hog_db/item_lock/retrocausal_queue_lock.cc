#include "hogd/hog_db/item_lock/retrocausal_queue_lock.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <expected>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <ranges>
#include <utility>
#include <vector>

#include "db_conflict.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/change_set.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "retrocausal_queue.hh"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {

namespace {

// The past-block position a replace resolves to: past every entry of the
// committed queue described by [meta].
RetrocausalQueuePastBlockConsumeDelta
replaced_past_consume(const RetrocausalQueueMetadata &meta)
{
  if (meta.live_entries == 0) {
    return meta.consume_state;
  }
  return {.max_fully_consumed_block_number = meta.max_live_block_num,
          .partial_consumed_number = 0};
}

} // namespace

namespace {

// RAII rollback helper local to try_atomic_change_lock. Holds a list of undo
// closures that run on destruction (in reverse order of registration) unless
// disarm() has been called. Not copyable, not movable: instances are strictly
// function-local and should not escape.
class ScopedUndo {
public:
  // try_atomic_change_lock registers at most two actions (consume bit and
  // entry reservation). Reserve up front so that push() never allocates after
  // a mutation has been published; the captures fit in std::function's
  // small-object buffer.
  ScopedUndo() { actions_.reserve(2); }
  ~ScopedUndo() noexcept
  {
    if (!armed_) {
      return;
    }
    // Run in reverse, mirroring stack-unwind semantics. The registered
    // closures only touch atomic counters and do not throw; if one ever
    // did, terminating here is preferable to leaving mutations uncommitted.
    for (auto &action : std::ranges::reverse_view(actions_)) {
      try {
        action();
      } catch (...) {
        panic("ScopedUndo rollback action threw; cannot safely recover");
      }
    }
  }

  ScopedUndo(const ScopedUndo &) = delete;
  ScopedUndo &operator=(const ScopedUndo &) = delete;
  ScopedUndo(ScopedUndo &&) = delete;
  ScopedUndo &operator=(ScopedUndo &&) = delete;

  void push(std::function<void()> action)
  {
    actions_.push_back(std::move(action));
  }

  void disarm() { armed_ = false; }

private:
  std::vector<std::function<void()>> actions_;
  bool armed_ = true;
};

} // namespace

// Every committed entry, consumed entry and tracked key fits in one arena
// allocation, and so do the arrays of them.
static_assert(kQueueEntryMaxLen <= ValueArena::kPerThreadAllocLength);
static_assert(2 * kRetrocausalQueueBlockEntriesMaxLen *
                  sizeof(std::span<const std::byte>) <=
              ValueArena::kPerThreadAllocLength);

RetrocausalQueueLock *
RetrocausalQueueLock::make_in(ValueArena &arena)
{
  void *p = arena.alloc_bytes(sizeof(RetrocausalQueueLock),
                              alignof(RetrocausalQueueLock));
  return new (p) RetrocausalQueueLock(&arena);
}

RetrocausalQueueLock *
RetrocausalQueueLock::copy_into(ValueArena &arena) const
{
  // Only admission has run: commit_change() runs on the copy.
  CHECK(!has_committed_);
  auto *copy = make_in(arena);
  if (auto const *meta = meta_.load(std::memory_order_acquire)) {
    copy->meta_cell_ = *meta;
    copy->meta_.store(&*copy->meta_cell_, std::memory_order_release);
  }
  copy->base_was_different_type_ = base_was_different_type_;
  copy->consumed_.store(consumed_.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
  copy->reserved_entry_count_.store(reserved_entry_count_.load(
                                        std::memory_order_relaxed),
                                    std::memory_order_relaxed);
  return copy;
}

RetrocausalQueueLock::EntryBytes
RetrocausalQueueLock::bytes_of(const QueueEntry &entry)
{
  return std::as_bytes(std::span(entry.data(), entry.size()));
}

QueueEntry
RetrocausalQueueLock::to_entry(EntryBytes bytes)
{
  auto const *data = reinterpret_cast<const uint8_t *>(bytes.data());
  return QueueEntry(data, data + bytes.size());
}

std::pair<RetrocausalQueueLock::EntryBytes,
          RetrocausalQueueLock::EntryTracking *>
RetrocausalQueueLock::track(EntryBytes entry, ValueArena &arena,
                            const std::unique_lock<x23::TestLock> & /*held*/)
{
  if (auto it = entry_tracking_.find(entry); it != entry_tracking_.end()) {
    return {it->first, &it->second};
  }
  auto bytes = arena.alloc_copy(entry);
  if (entry_tracking_.size() >= kRetrocausalQueueBlockEntriesMaxLen) {
    too_many_tracked_entries_ = true;
    return {bytes, nullptr};
  }
  auto [it, inserted] = entry_tracking_.emplace(bytes, EntryTracking{});
  return {it->first, &it->second};
}

// TODO(stutsman): almost identical to ReplayCacheLock::get_meta. Factor out
// similar to Rust.
HogDbStatus<RetrocausalQueueMetadata *>
RetrocausalQueueLock::get_meta(const LockContext *ctx) const
{
  RetrocausalQueueMetadata *meta = meta_.load(std::memory_order_acquire);
  if (meta) {
    return meta;
  }

  std::unique_lock<x23::TestLock> lock(meta_init_mtx_);
  meta = meta_.load(std::memory_order_acquire);
  if (meta) {
    return meta;
  }

  CHECK(ctx != nullptr);
  auto r = ctx->dao->read_retrocausal_queue_metadata(ctx->key);
  if (!r) {
    if (r.error() == HogDbError{HogDbCode::kNotFound} ||
        r.error() == HogDbError{HogDbCode::kTypeMismatch}) {
      trace("RCQ metadata not found for {}; creating new zero metadata.",
            ctx->key);
      if (r.error() == HogDbError{HogDbCode::kTypeMismatch}) {
        base_was_different_type_ = true;
      }
      meta_cell_ = RetrocausalQueueMetadata{};
      meta = &*meta_cell_;
      meta_.store(meta, std::memory_order_release);
      return meta;
    }
    return r.error();
  }

  meta_cell_ = *r;
  meta = &*meta_cell_;
  meta_.store(meta, std::memory_order_release);
  return meta;
}

HogDbStatus<int128_t>
RetrocausalQueueLock::try_atomic_change_lock(const change_type *before,
                                             const change_type *after,
                                             const LockContext &ctx)
{
  auto r = get_meta(&ctx);
  if (!r.has_value()) {
    return r.error();
  }
  CHECK(*r != nullptr);
  auto &meta = **r;

  if (!after) {
    // Undo the changes from before.
    CHECK(before != nullptr);
    if (claims_consumer(*before, meta)) {
      consumed_.store(false, std::memory_order_relaxed);
    }

    const size_t entries_to_unreserve = before->max_insert_count();
    if (entries_to_unreserve > 0) {
      reserved_entry_count_.fetch_sub(entries_to_unreserve,
                                      std::memory_order_relaxed);
    }

    return ctx.cost_model->get_retrocausal_queue_cost(meta.live_entries);
  }

  // This is either a new change or a modification to an existing change.
  CHECK(after != nullptr);
  ScopedUndo undo;
  auto const &delta = after->delta();

  // Check strict single-consumer constraint
  const bool this_tx_already_consumed =
      (before != nullptr && claims_consumer(*before, meta));
  if (claims_consumer(*after, meta)) {
    if (consumed_.load(std::memory_order_relaxed) &&
        !this_tx_already_consumed) {
      // We must abort to maintain MPSC semantics. If this tx has not consumed
      // any entries before, then some other transaction set delta.consume.
      // Hence, there would be two consumers for the block, which is a
      // conflict.
      return ctx.conflict(DbConflictCode::QueueConsumer);
    }

    if (!this_tx_already_consumed) {
      bool expected = false;
      if (!consumed_.compare_exchange_strong(expected, true)) {
        return ctx.conflict(DbConflictCode::QueueConsumer);
      }
      undo.push([this] { consumed_.store(false, std::memory_order_relaxed); });
    }
  }
  else if (this_tx_already_consumed) {
    // Update removed the consume.
    consumed_.store(false, std::memory_order_relaxed);
    // NOTE: this undo is defensive. Today this branch is only reachable via
    // pop_subtransactions, whose lock call has new_entries <=
    // previous_entries (shrink) and thus never hits the overflow check -
    // no failure path exists downstream. RetrocausalQueueIt::narrow() keeps
    // holds_consumer_slot() set across forward pushes. The undo preserves the
    // "ScopedUndo owns rollback" invariant so any future edit that adds a
    // fallible step after this point stays correct automatically.
    undo.push([this] { consumed_.store(true, std::memory_order_relaxed); });
  }

  // Executor should ensure that we never consume from a block that hasn't been
  // inserted to yet.
  CHECK(meta.max_live_block_num >=
        meta.consume_state.max_fully_consumed_block_number);

  // Reserve space in the RCQ block that will be generated. If there are too
  // many inserts in the same block, abort.
  const size_t new_entries_count = after->max_insert_count();
  const size_t previous_entries_count =
      (before != nullptr) ? before->max_insert_count() : 0;

  if (new_entries_count > previous_entries_count) {
    // Ban inserts once the committed (block-start) queue size has reached
    // kMaxRetrocausalQueueLiveEntries. live_entries may still overshoot the
    // bound by up to one block of inserts; the static_assert next to the
    // constant guarantees the overshoot stays inside the signed-int64
    // domain used by storage-cost accounting (issue #2917). Checking the
    // block-start snapshot keeps the decision deterministic across
    // concurrent transactions.
    if (meta.live_entries >= kMaxRetrocausalQueueLiveEntries) {
      return ctx.conflict(DbConflictCode::CapacityExceeded);
    }

    const size_t additional_entries =
        new_entries_count - previous_entries_count;
    const size_t reserved_before =
        reserved_entry_count_.fetch_add(additional_entries,
                                        std::memory_order_relaxed);
    // Register the unreserve undo once, unconditionally. On the overflow
    // branch ScopedUndo rolls this back for us on return; on the
    // fall-through it rolls back only if a later step fails.
    undo.push([this, additional_entries] {
      reserved_entry_count_.fetch_sub(additional_entries,
                                      std::memory_order_relaxed);
    });

    if (reserved_before + additional_entries >
        kRetrocausalQueueBlockEntriesMaxLen) {
      return ctx.conflict(DbConflictCode::CapacityExceeded);
    }
  }
  else if (new_entries_count < previous_entries_count) {
    // Rollback case: unreserve entries that are no longer needed.
    //
    // This shrink branch is only reachable via rollback_to_savepoint, which
    // restores a previously-validated change. The consume validation block
    // below re-reads block sizes from the live DAO, so it CAN still fail here:
    // a committed sibling block may have pruned those blocks out from under us.
    // But that same sibling commit invalidates this BlockTX first, so such a
    // failure only ever happens on a block that is already doomed and will be
    // discarded. When it does, ScopedUndo's fetch_add may transiently push
    // reserved_entry_count_ back above kRetrocausalQueueBlockEntriesMaxLen and
    // cause a spurious kConflict for a concurrent transaction sharing this
    // lock, but that sibling transaction is in the same invalidated block and
    // is itself about to observe kStaleBlock, so the inflation is harmless. The
    // failure is surfaced to the caller by BlockTX::modify_lock (translating it
    // to kStaleBlock) and handled in InvokeTX::rollback_to_savepoint.
    const size_t entries_to_unreserve =
        previous_entries_count - new_entries_count;
    reserved_entry_count_.fetch_sub(entries_to_unreserve,
                                    std::memory_order_relaxed);
    undo.push([this, entries_to_unreserve] {
      reserved_entry_count_.fetch_add(entries_to_unreserve,
                                      std::memory_order_relaxed);
    });
  }

  if (after->is_replace()) {
    // The executor replaced the key without reading the committed queue, so
    // HogDb places the consume: past every committed entry (see
    // commit_change).
    after->consumed_past_entries_ = meta.live_entries;
  }
  else if (auto const *consume = after->consume()) {
    // Now that we know this transaction will commit, we need to do one more
    // thing before we compute storage costs. commit_change() should not
    // consult the DAO, but the number of entries consumed by this delta
    // depends on the size of stored blocks. Compute the number of entries
    // consumed by this delta here and record it in case this transaction
    // commits.
    size_t consumed_entries = 0;

    auto const &snapshot_consume = meta.consume_state;
    auto const &new_consume = consume->past_block_consume;

    // Reject consumes that reference blocks beyond the current max live block.
    // No valid hog_exec could ever generate such a consume; attempting to
    // consume persistent blocks that have not yet come into existence is
    // impossible even in validation mode.
    if (new_consume.max_fully_consumed_block_number > meta.max_live_block_num) {
      return HogDbError{HogDbCode::kInvalidExecutorBehavior};
    }

    // Reject backward full-block consume. The snapshot's consume state is
    // the committed block-start state, identical in both proposal and
    // validation mode. hog_exec can only consume forward from the snapshot.
    if (new_consume.max_fully_consumed_block_number <
        snapshot_consume.max_fully_consumed_block_number) {
      return HogDbError{HogDbCode::kInvalidExecutorBehavior};
    }

    // If all live blocks are fully consumed, partial_consumed must be 0
    // (there's no next block to partially consume from).
    if (new_consume.max_fully_consumed_block_number ==
            meta.max_live_block_num &&
        new_consume.partial_consumed_number > 0) {
      return HogDbError{HogDbCode::kInvalidExecutorBehavior};
    }

    if (new_consume.max_fully_consumed_block_number ==
        snapshot_consume.max_fully_consumed_block_number) {
      // Reject backward partial_consumed within the same block.
      if (new_consume.partial_consumed_number <
          snapshot_consume.partial_consumed_number) {
        return HogDbError{HogDbCode::kInvalidExecutorBehavior};
      }

      // Verify partial doesn't exceed actual block size.
      if (new_consume.partial_consumed_number >
          snapshot_consume.partial_consumed_number) {
        auto block_num = snapshot_consume.max_fully_consumed_block_number + 1;
        auto block = ctx.dao->read_retrocausal_queue_block(ctx.key, block_num);
        if (!block.has_value()) {
          return block.error();
        }
        if (new_consume.partial_consumed_number > block->entries.size()) {
          return HogDbError{HogDbCode::kInvalidExecutorBehavior};
        }
      }

      consumed_entries += (new_consume.partial_consumed_number -
                           snapshot_consume.partial_consumed_number);
    }
    else {
      // First block (the one we were partially in)
      auto first_block_num =
          snapshot_consume.max_fully_consumed_block_number + 1;
      auto first_block =
          ctx.dao->read_retrocausal_queue_block(ctx.key, first_block_num);
      if (!first_block.has_value()) {
        return first_block.error();
      }
      consumed_entries += (first_block->entries.size() -
                           snapshot_consume.partial_consumed_number);

      // Intermediate blocks
      for (uint64_t b = first_block_num + 1;
           b <= new_consume.max_fully_consumed_block_number; ++b) {
        auto block = ctx.dao->read_retrocausal_queue_block(ctx.key, b);
        if (!block.has_value()) {
          return block.error();
        }
        consumed_entries += block->entries.size();
      }

      // Last block (the one we end up partially in, which is now the new fully
      // consumed point)
      consumed_entries += new_consume.partial_consumed_number;
    }

    after->consumed_past_entries_ = consumed_entries;
  }

  // Conservative reservation: assume insertion into an empty RCQ.
  // We can't rely on the snapshot credit (from prior-block entries) because
  // a concurrent TX in this block may have type-changed or deleted the item,
  // invalidating the snapshot baseline.
  //
  // For deltas that both insert and consume: current-block consumes reduce
  // the net entry count (they consume entries this TX inserted). Past-block
  // consumes are ignored since an empty queue has nothing from past blocks.
  //
  // We add item_lock_snapshot_cost so that snapshot_cost_transform (which
  // subtracts snapshot_cost_) yields exactly the standalone RCQ cost.
  // commit_change returns the actual marginal cost (which may be much less),
  // and the excess is refunded via released_cost in InvokeTX::commit.
  size_t net_entries = delta.insert.added_entries.size();
  size_t current_consumed = after->current_block_consumed().size();
  net_entries =
      (net_entries > current_consumed) ? net_entries - current_consumed : 0;
  int128_t standalone_cost =
      ctx.cost_model->get_retrocausal_queue_cost(net_entries);
  undo.disarm();
  return standalone_cost + ctx.item_lock_snapshot_cost;
}

int128_t
RetrocausalQueueLock::commit_change(bool /*did_finalize*/,
                                    int128_t snapshot_cost, change_type &change,
                                    const LockContext &ctx)
{
  // Spell out the consume a replace leaves to HogDb, so the rest of this lock
  // sees an ordinary consume of the whole committed queue. Done first, as the
  // demand map below points into the delta. The block-start metadata cached by
  // try_atomic_change_lock is read-only, so this needs no lock.
  if (change.is_replace()) {
    auto const &committed = **get_meta(nullptr);
    // Admission recorded this count for storage accounting; the blocks pruned
    // below follow the metadata. They must agree, including after rollback.
    assert(change.consumed_past_entries_ == committed.live_entries);
    auto &consume = change.delta_.consume;
    if (consume.status() == RetrocausalQueueConsume::kRcqReplaceConsume ||
        committed.live_entries > 0) {
      RetrocausalQueueConsumeDelta resolved{
          .past_block_consume = replaced_past_consume(committed)};
      if (consume.status() == RetrocausalQueueConsume::kRcqReplaceConsume) {
        resolved.current_block_consumed =
            std::move(consume.current_block_consumed());
      }
      consume.status(RetrocausalQueueConsume::kRcqConsume).delta() =
          std::move(resolved);
    }
    else {
      consume.status(RetrocausalQueueConsume::kRcqNoConsume);
    }
  }

  // Per-TX demand: observations plus current-block consumes.  A destructive
  // consume uses up one inserted entry, so the same insert cannot also cover
  // an observation within the same TX.  Adding both into one map and taking
  // the max across TXs lets has_unmatched_entries() reject doctored proposals
  // where a single insert is reused for both a consume and a later peek.
  //
  // Keys point into change.delta_, which outlives this map: the map is folded
  // into entry_tracking_ below before any part of the delta is moved out.
  auto entry_ptr_less = [](const QueueEntry *a, const QueueEntry *b) {
    return *a < *b;
  };
  std::map<const QueueEntry *, uint32_t, decltype(entry_ptr_less)>
      per_tx_demand(entry_ptr_less);
  for (auto const &entry : change.delta_.observed_concurrent_entries) {
    ++per_tx_demand[&entry];
  }
  for (auto const &entry : change.current_block_consumed()) {
    ++per_tx_demand[&entry];
  }

  CHECK_PTR(ctx.arena);
  std::unique_lock<x23::TestLock> lock(mtx_);

  auto r = get_meta(nullptr);
  CHECK(r.has_value());
  auto &meta = **r;

  auto calculate_cost = [&]() {
    int64_t live_entries = meta.live_entries + committed_element_count_delta_;
    // In validation mode, a consumer may commit before its corresponding
    // inserter, temporarily making the count negative.  Clamp to 0 for
    // the cost calculation.  This is safe w.r.t. the CHECK_LE(cost_change,
    // locked_storage_cost) invariant in InvokeTX::commit because clamping
    // from negative to 0 can only make cost_before LARGER, which makes
    // (cost_after - cost_before) SMALLER, tightening the gap below the
    // reservation, not exceeding it.  The pessimistic reserve in
    // try_atomic_change_lock already accounts for the worst case where a
    // concurrent consume empties the queue before the inserter commits.
    //
    // The real data-integrity invariant is the entry_tracking_ check in
    // stage_committed_changes, which verifies at end-of-block that all
    // consumed and observed entries were matched by inserts.
    live_entries = std::max(live_entries, int64_t{0});

    return ctx.cost_model->get_retrocausal_queue_cost(
        static_cast<uint64_t>(live_entries));
  };

  // The first commit on this lock replaces the snapshot item, so its cost
  // starts from the snapshot cost.  Later commits start from the current RCQ
  // cost, even if earlier commits only recorded observations (#4977).
  const bool first_commit = !has_committed_;
  has_committed_ = true;
  const int128_t cost_before = first_commit ? snapshot_cost : calculate_cost();

  auto &delta = change.delta_;

  const size_t elements_added = delta.insert.added_entries.size();
  RetrocausalQueueConsumeDelta *consume =
      delta.consume.status() == RetrocausalQueueConsume::kRcqConsume
          ? &*delta.consume.delta()
          : nullptr;
  const bool has_consume = consume != nullptr;
  const size_t current_consumed_count =
      has_consume ? consume->current_block_consumed.size() : 0;

  // Release excess reservation from self-consume high-water mark.
  size_t excess_reserved = change.max_insert_count() - elements_added;
  if (excess_reserved > 0) {
    reserved_entry_count_.fetch_sub(excess_reserved, std::memory_order_relaxed);
  }

  // Likewise release a consumer slot kept only for rollback.
  if (change.holds_consumer_slot() && !has_consume) {
    consumed_.store(false, std::memory_order_relaxed);
  }

  // Copy inserts and the consume into the block's arena, counting each entry.
  auto &arena = *ctx.arena;
  for (auto const &entry : delta.insert.added_entries) {
    auto [bytes, tracking] = track(bytes_of(entry), arena, lock);
    added_entries_.push_back(bytes);
    if (tracking != nullptr) {
      ++tracking->insert_count;
    }
  }
  if (has_consume) {
    CHECK(!consume_delta_.has_value());
    auto const &consumed = consume->current_block_consumed;
    auto *consumed_bytes = static_cast<EntryBytes *>(
        arena.alloc_bytes(consumed.size() * sizeof(EntryBytes),
                          alignof(EntryBytes)));
    for (size_t i = 0; i < consumed.size(); ++i) {
      auto [bytes, tracking] = track(bytes_of(consumed[i]), arena, lock);
      std::construct_at(&consumed_bytes[i], bytes);
      if (tracking != nullptr) {
        ++tracking->consume_count;
      }
    }
    consume_delta_.emplace(
        CommittedConsume{.past_block_consume = consume->past_block_consume,
                         .current_block_consumed = {consumed_bytes,
                                                    consumed.size()}});
  }
  for (auto const &[entry, count] : per_tx_demand) {
    auto [bytes, tracking] = track(bytes_of(*entry), arena, lock);
    if (tracking != nullptr) {
      tracking->observe_count = std::max(tracking->observe_count, count);
    }
  }

  int64_t element_delta = static_cast<int64_t>(elements_added) -
                          static_cast<int64_t>(change.consumed_past_entries_);
  if (has_consume) {
    element_delta -= static_cast<int64_t>(current_consumed_count);
  }
  committed_element_count_delta_ += element_delta;

  const int128_t cost_after = calculate_cost();

  return cost_after - cost_before;
}

bool
RetrocausalQueueLock::has_unmatched_entries() const
{
  if (too_many_tracked_entries_) {
    return true;
  }
  return std::ranges::any_of(entry_tracking_, [](auto const &kv) {
    auto const &t = kv.second;
    return t.consume_count > t.insert_count || t.observe_count > t.insert_count;
  });
}

HogDbStatus<void>
RetrocausalQueueLock::stage_committed_changes(const LockContext &ctx,
                                              ChangeSet &changes) const
{
  CHECK(ctx.dao != nullptr);

  // The entry_tracking_ was maintained incrementally in commit_change().
  // Every consumed entry must have a matching insert, and every observed
  // entry must have been inserted at least once. A violation indicates a
  // malicious proposer. Return an error before any DAO mutation so the block
  // can be safely rejected.
  if (has_unmatched_entries()) {
    return HogDbError{HogDbCode::kInvalidExecutorBehavior};
  }

  RetrocausalQueueMetadata const &base_metadata = *get_meta(&ctx).value();
  RetrocausalQueueMetadata updated_metadata = base_metadata;

  if (consume_delta_) {
    auto const &updated_past_block_consume = consume_delta_->past_block_consume;

    // Prune fully consumed blocks.
    for (uint64_t b =
             base_metadata.consume_state.max_fully_consumed_block_number;
         b < updated_past_block_consume.max_fully_consumed_block_number; ++b) {
      const uint64_t block_num = b + 1;
      auto block_key = make_retrocausal_queue_block_key(ctx.key, block_num);
      changes.remove(block_key);
    }
    updated_metadata.consume_state = updated_past_block_consume;
  }

  // Build the new block by filtering out consumed entries BY VALUE.
  // This is necessary because ItemView prioritizes Self entries over Concurrent
  // entries, so the consumed entries may not be at the front of added_entries_.
  // A sorted lockstep walk cancels one inserted copy per consumed copy and
  // leaves the survivors sorted, so the block needs no separate sort.
  x23::Vec<QueueEntry> remaining_entries;
  if (consume_delta_ && !consume_delta_->current_block_consumed.empty()) {
    std::vector<QueueEntry> sorted_added;
    sorted_added.reserve(added_entries_.size());
    for (auto bytes : added_entries_) {
      sorted_added.push_back(to_entry(bytes));
    }
    std::ranges::sort(sorted_added);

    std::vector<QueueEntry> sorted_consumed;
    sorted_consumed.reserve(consume_delta_->current_block_consumed.size());
    for (auto bytes : consume_delta_->current_block_consumed) {
      sorted_consumed.push_back(to_entry(bytes));
    }
    std::ranges::sort(sorted_consumed);

    // has_unmatched_entries() guarantees consumed is a sub-multiset of added,
    // so this cannot underflow.
    CHECK_LE(sorted_consumed.size(), sorted_added.size());
    remaining_entries.reserve(sorted_added.size() - sorted_consumed.size());

    auto added_it = sorted_added.begin();
    for (auto const &consumed : sorted_consumed) {
      while (added_it != sorted_added.end() && *added_it < consumed) {
        remaining_entries.push_back(*added_it);
        ++added_it;
      }
      // A matching insert must be sitting at added_it, for the same reason.
      CHECK(added_it != sorted_added.end() && *added_it == consumed);
      ++added_it;
    }
    remaining_entries.append(added_it, sorted_added.end());
  }
  else {
    remaining_entries.reserve(added_entries_.size());
    for (auto bytes : added_entries_) {
      remaining_entries.push_back(to_entry(bytes));
    }
    std::ranges::sort(remaining_entries);
  }

  if (!remaining_entries.empty()) {
    RetrocausalQueueBlock new_block;
    new_block.entries = std::move(remaining_entries);
    new_block.block_number = base_metadata.max_live_block_num + 1;

    auto block_key =
        make_retrocausal_queue_block_key(ctx.key, new_block.block_number);
    auto block_buf = x23::serialize(new_block);
    changes.put(block_key, 0, block_buf);

    updated_metadata.max_live_block_num = new_block.block_number;
  }

  int64_t new_live = static_cast<int64_t>(updated_metadata.live_entries) +
                     committed_element_count_delta_;
  if (new_live < 0) {
    return HogDbError{HogDbCode::kInvalidExecutorBehavior};
  }
  updated_metadata.live_entries = static_cast<uint64_t>(new_live);

  auto meta_key = make_contract_data_key(ctx.key);

  if (updated_metadata.live_entries == 0) {
    // Remove the item from the DAO if it actually existed in the snapshot.
    // This includes two cases:
    // (1) base_metadata.live_entries > 0: an existing RCQ was fully consumed.
    // (2) base_was_different_type_: the key held a different type (e.g.
    //     bytestring) that was deleted and replaced with an RCQ in the same
    //     block. The old item must be removed even though no RCQ metadata
    //     existed.
    if (base_metadata.live_entries > 0) {
      // Clean up remaining blocks. Use updated_metadata to account for
      // consumes already pruned above.
      uint64_t start_block =
          updated_metadata.consume_state.max_fully_consumed_block_number + 1;
      for (uint64_t b = start_block; b <= base_metadata.max_live_block_num;
           ++b) {
        auto block_key = make_retrocausal_queue_block_key(ctx.key, b);
        changes.remove(block_key);
      }
      changes.remove(meta_key);
    }
    else if (base_was_different_type_) {
      // The key held a different type (e.g. bytestring) that was deleted and
      // replaced with an RCQ in the same block. Remove the old item.
      changes.remove(meta_key);
    }
  }
  else {
    auto meta_buf = x23::serialize(updated_metadata);
    changes.put(meta_key, kRetrocausalQueue, meta_buf);
  }

  return {};
}

std::optional<x23::BufView>
RetrocausalQueueLock::get_concurrent_entry(uint32_t index) const
{
  // Safe past the unlock: the bytes live in the block's arena, so appending to
  // added_entries_ moves the spans but never the bytes.
  std::lock_guard lock(mtx_);

  if (index < added_entries_.size()) {
    auto const &entry = added_entries_[index];
    return x23::BufView(entry.data(), entry.size());
  }
  return std::nullopt;
}

HogDbStatus<void>
RetrocausalQueueLock::cleanup_on_deletion(const LockContext &ctx,
                                          ChangeSet &changes,
                                          bool keep_metadata)
{
  CHECK(ctx.dao != nullptr);

  // Read the RCQ metadata to find all blocks that need cleanup
  auto meta_ret = ctx.dao->read_retrocausal_queue_metadata(ctx.key);
  if (!meta_ret.has_value()) {
    // If metadata doesn't exist, it's a no-op (deleting non-existent RCQ)
    if (meta_ret.error() == HogDbCode::kNotFound) {
      return {};
    }
    return meta_ret.error();
  }

  auto const &meta = meta_ret.value();

  // Remove all unconsumed blocks.
  uint64_t start_block = meta.consume_state.max_fully_consumed_block_number + 1;
  for (uint64_t b = start_block; b <= meta.max_live_block_num; ++b) {
    auto block_key = make_retrocausal_queue_block_key(ctx.key, b);
    changes.remove(block_key);
  }

  // Remove the metadata unless the caller will overwrite it (type change).
  if (!keep_metadata) {
    auto meta_key = make_contract_data_key(ctx.key);
    changes.remove(meta_key);
  }

  return {};
}

} // namespace hogd
