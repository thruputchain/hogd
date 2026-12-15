#include "hogd/hog_db/item_lock/outbox_lock.h"

#include <limits>
#include <mutex>

#include "db_conflict.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"

namespace hogd {

namespace {

uint64_t
limit_of(const LockContext &ctx)
{
  CHECK_PTR(ctx.params);
  return ctx.params->max_outbound_queue_block_entries;
}

} // namespace

HogDbStatus<int128_t>
OutboxLock::try_atomic_change_lock(const OutboxIt *before,
                                   const OutboxIt *after,
                                   const LockContext &ctx)
{
  // Reserve each change's high-water mark, so that rolling back to an earlier
  // count never needs capacity the lock no longer holds.
  const uint64_t before_count = before ? before->max_message_count() : 0;
  const uint64_t after_count = after ? after->max_message_count() : 0;

  // Only growth is checked: a shrink gives capacity back and never fails.
  // A validator pushes each transaction once, with its final count, so it
  // refuses only a block whose committed counts exceed the limit.
  const uint64_t limit = after_count > before_count
                             ? limit_of(ctx)
                             : std::numeric_limits<uint64_t>::max();
  if (after_count > limit) {
    return ctx.conflict(DbConflictCode::CapacityExceeded);
  }

  std::scoped_lock lock(mtx_);
  CHECK_LE(before_count, held_count_);
  const uint64_t count = held_count_ - before_count + after_count;
  if (count > limit) {
    return ctx.conflict(DbConflictCode::CapacityExceeded);
  }

  held_count_ = count;
  return 0;
}

int128_t
OutboxLock::commit_change(bool /*did_finalize*/, int128_t snapshot_cost,
                          OutboxIt &change, const LockContext & /*ctx*/)
{
  // Outbox items have no DB row, so there is never a snapshot item to price.
  CHECK_EQ(snapshot_cost, 0);

  std::scoped_lock lock(mtx_);
  CHECK_LE(change.message_count(), change.max_message_count());
  committed_count_ += change.message_count();

  // Release the part of the high-water mark the transaction did not commit.
  // Every committed message stays counted in held_count_ for the rest of the
  // block.
  const uint64_t excess = change.max_message_count() - change.message_count();
  CHECK_LE(excess, held_count_);
  held_count_ -= excess;
  CHECK_LE(committed_count_, held_count_);
  return 0;
}

HogDbStatus<void>
OutboxLock::stage_committed_changes(const LockContext &ctx,
                                    ChangeSet & /*changes*/) const
{
  CHECK(ctx.key.is_outbox());

  // Every lock that grew the count was checked against the limit.
  CHECK_LE(committed_message_count(), limit_of(ctx));

  // Outboxes are never written to the DB; the event service records the
  // messages themselves.
  return {};
}

uint64_t
OutboxLock::held_message_count() const
{
  std::scoped_lock lock(mtx_);
  return held_count_;
}

uint64_t
OutboxLock::committed_message_count() const
{
  std::scoped_lock lock(mtx_);
  return committed_count_;
}

} // namespace hogd
