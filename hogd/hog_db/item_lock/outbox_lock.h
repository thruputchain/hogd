#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

#include "hogd/base/types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"

namespace hogd {

// Per-block capacity of one outbox, summed over every transaction in the block
// that appends to it. A transaction whose appends would take the outbox past
// either bound is refused with CapacityExceeded.
inline constexpr uint64_t kOutboxBlockMaxMessages = 1024;
inline constexpr uint64_t kOutboxBlockMaxBytes = uint64_t{1} << 20;

// OutboxLock tracks the messages a block appends to one outbox and enforces
// the outbox's per-block limits.
//
// An outbox is not DB state: it has no snapshot (every block starts from an
// empty outbox), no storage cost, and stages nothing into the ChangeSet. At
// block close its committed messages are inserted into the outbox merkle trie
// instead.
//
// Transactions reserve capacity in try_atomic_change_lock, so the sum of what
// the block's transactions hold never exceeds the limits, and a transaction
// that has reserved can always commit.
class OutboxLock {
public:
  using change_type = OutboxIt;

  OutboxLock() = default;

  // Whether [change] alone exceeds an outbox's per-block capacity, so no
  // outbox could ever admit it.
  static bool exceeds_block_capacity(const OutboxIt &change)
  {
    return change.message_count() > kOutboxBlockMaxMessages ||
           change.total_bytes() > kOutboxBlockMaxBytes;
  }

  // Moves this transaction's reservation from [before] to [after]. Refuses,
  // changing nothing, if [after] would take the outbox past its per-block
  // capacity. Outboxes have no storage cost, so this always returns 0.
  HogDbStatus<int128_t> try_atomic_change_lock(const OutboxIt *before,
                                               const OutboxIt *after,
                                               const LockContext &ctx);

  // Takes [change]'s messages into the lock. Always returns 0.
  int128_t commit_change(bool did_finalize, int128_t snapshot_cost,
                         OutboxIt &change, const LockContext &ctx);

  // Stages nothing: outboxes are never written to the DB.
  HogDbStatus<void> stage_committed_changes(const LockContext &ctx,
                                            ChangeSet &changes) const;

  // The committed messages in the order they enter the outbox trie: sorted by
  // content, so that the order does not depend on the order in which the
  // block's transactions committed. The views point into this lock and are
  // valid for its lifetime. Only call once every transaction in the block is
  // done.
  std::vector<std::span<const std::byte>>
  committed_messages_in_trie_order() const;

  uint64_t reserved_message_count() const;
  uint64_t reserved_bytes() const;

private:
  mutable std::mutex mtx_;

  // Capacity held by every transaction that holds this lock, committed or
  // not. Never exceeds kOutboxBlockMaxMessages / kOutboxBlockMaxBytes.
  uint64_t reserved_count_ = 0;
  uint64_t reserved_bytes_ = 0;

  // Messages from committed transactions, in commit order.
  std::vector<OutboxMessage> committed_messages_;
  uint64_t committed_bytes_ = 0;
};

static_assert(item_lock<OutboxLock>);

} // namespace hogd
