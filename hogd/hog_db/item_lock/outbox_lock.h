#pragma once

#include <cstdint>
#include <vector>

#include "hogd/base/types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "outbound_queue.hh"
#include "x23/testlock.h"

namespace hogd {

// Tracks the message ids a block inserts into one contract's outbound queue,
// up to max_outbound_queue_block_entries. A proposer refuses locks past the
// limit; a validator checks the total at close. Never written to the DB.
class OutboxLock {
public:
  using change_type = OutboxIt;

  OutboxLock() = default;

  // Moves this transaction's hold from [before] to [after]. When proposing,
  // refuses growth past the limit with CapacityExceeded. Always returns 0.
  HogDbStatus<int128_t> try_atomic_change_lock(const OutboxIt *before,
                                               const OutboxIt *after,
                                               const LockContext &ctx);

  // Takes [change]'s message ids into the lock. Always returns 0.
  int128_t commit_change(bool did_finalize, int128_t snapshot_cost,
                         OutboxIt &change, const LockContext &ctx);

  // Fails with kInvalidExecutorBehavior if the block committed more messages
  // than the limit. Otherwise stages nothing: outboxes are never written to
  // the DB.
  HogDbStatus<void> stage_committed_changes(const LockContext &ctx,
                                            ChangeSet &changes) const;

  // The committed message ids, sorted, so the order does not depend on the
  // order in which the block's transactions committed. An id inserted k times
  // appears k times, adjacent. Only call once every transaction in the block is
  // done.
  std::vector<OutboundMessageId> sorted_committed_message_ids() const;

  uint64_t held_message_count() const;
  uint64_t committed_message_count() const;

private:
  mutable x23::TestLock mtx_;

  // Messages of every transaction that holds this lock, committed or not.
  // When proposing, never exceeds the block's limit.
  uint64_t held_count_ = 0;

  // Message ids from committed transactions, in commit order. All were sent
  // by the outbox's contract.
  std::vector<OutboundMessageId> committed_ids_;
};

static_assert(item_lock<OutboxLock>);

} // namespace hogd
