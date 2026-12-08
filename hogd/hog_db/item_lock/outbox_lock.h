#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

#include "hogd/base/types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "outbound_queue.hh"

namespace hogd {

// OutboxLock tracks the messages a block inserts into one contract's outbound
// queue (protocol outbound_queue.x), and enforces the sender's per-block limit,
// LockContext::max_outbox_block_messages (the network's
// max_outbound_queue_block_entries):
//
// - Proposing (LockContext::reserve_outbox_messages), transactions reserve
//   their messages when they lock, and a lock that would take the outbox past
//   the limit is refused with CapacityExceeded. The proposer leaves that
//   transaction out, and a transaction that has reserved can always commit.
// - Validating, nothing is refused at lock time: which transactions hold the
//   outbox at once depends on the validator's schedule, so a reservation could
//   refuse a valid block. A block whose committed messages exceed the limit is
//   invalid instead, when it closes; that count does not depend on the order
//   in which the transactions committed.
//
// An outbox is not DB state: it has no snapshot (every block starts from an
// empty outbox), no storage cost, and stages nothing into the ChangeSet. At
// block close its committed messages are inserted into the block's trie of
// outbound messages instead.
//
// Outbox changes are never exclusive: inserts commute, and an exclusive lock
// would shut every other transaction out of the outbox for nothing.
class OutboxLock {
public:
  using change_type = OutboxIt;

  OutboxLock() = default;

  // Moves this transaction's hold on the outbox from [before] to [after].
  // When the context reserves, refuses with CapacityExceeded, changing
  // nothing, if [after] would take the outbox past the limit. Outboxes have no
  // storage cost, so this always returns 0.
  HogDbStatus<int128_t> try_atomic_change_lock(const OutboxIt *before,
                                               const OutboxIt *after,
                                               const LockContext &ctx);

  // Takes [change]'s messages into the lock as OutboundMessages: sent by the
  // outbox's contract, from the change's transaction, numbered from 0 in
  // insert order. Always returns 0.
  int128_t commit_change(bool did_finalize, int128_t snapshot_cost,
                         OutboxIt &change, const LockContext &ctx);

  // Fails with kInvalidExecutorBehavior if the block committed more messages
  // than the limit. Otherwise stages nothing: outboxes are never written to
  // the DB.
  HogDbStatus<void> stage_committed_changes(const LockContext &ctx,
                                            ChangeSet &changes) const;

  // The committed messages in trie order, by (sender, tx_hash, nonce), which
  // does not depend on the order in which the block's transactions committed.
  // The pointers are valid for this lock's lifetime. Only call once every
  // transaction in the block is done.
  std::vector<OutboundMessage const *> committed_messages_in_trie_order() const;

  uint64_t held_message_count() const;
  uint64_t committed_message_count() const;

private:
  mutable std::mutex mtx_;

  // Messages of every transaction that holds this lock, committed or not.
  // When proposing, never exceeds the block's limit.
  uint64_t held_count_ = 0;

  // Messages from committed transactions, in commit order.
  std::vector<OutboundMessage> committed_messages_;
};

static_assert(item_lock<OutboxLock>);

} // namespace hogd
