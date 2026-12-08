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

// OutboxLock tracks the messages a block appends to one outbox and enforces
// the outbox's per-block message limit, LockContext::max_outbox_block_messages
// (the network's max_outbound_queue_block_entries).
//
// An outbox is not DB state: it has no snapshot (every block starts from an
// empty outbox), no storage cost, and stages nothing into the ChangeSet. At
// block close its committed messages are inserted into the outbox merkle trie
// instead.
//
// Transactions reserve capacity in try_atomic_change_lock, so the messages the
// block's transactions hold never exceed the limit, and a transaction that has
// reserved can always commit.
//
// Outbox changes are never exclusive: appends commute, and an exclusive lock
// would shut every other transaction out of the outbox for nothing.
class OutboxLock {
public:
  using change_type = OutboxIt;

  OutboxLock() = default;

  // Moves this transaction's reservation from [before] to [after]. Refuses
  // with CapacityExceeded, changing nothing, if [after] would take the outbox
  // past ctx.max_outbox_block_messages. Outboxes have no storage cost, so this
  // always returns 0.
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

private:
  mutable std::mutex mtx_;

  // Messages held by every transaction that holds this lock, committed or
  // not. Never exceeds the block's limit.
  uint64_t reserved_count_ = 0;

  // Messages from committed transactions, in commit order.
  std::vector<OutboxMessage> committed_messages_;
};

static_assert(item_lock<OutboxLock>);

} // namespace hogd
