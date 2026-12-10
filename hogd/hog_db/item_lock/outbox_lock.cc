#include "hogd/hog_db/item_lock/outbox_lock.h"

#include <algorithm>
#include <mutex>
#include <vector>

#include "db_conflict.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "outbound_queue.hh"

namespace hogd {

HogDbStatus<int128_t>
OutboxLock::try_atomic_change_lock(const OutboxIt *before,
                                   const OutboxIt *after,
                                   const LockContext &ctx)
{
  const uint64_t limit = ctx.max_outbox_block_messages;
  const uint64_t before_count = before ? before->message_count() : 0;
  const uint64_t after_count = after ? after->message_count() : 0;
  const bool grows = after_count > before_count;

  if (ctx.reserve_outbox_messages && grows && after_count > limit) {
    return ctx.conflict(DbConflictCode::CapacityExceeded);
  }

  std::scoped_lock lock(mtx_);
  CHECK_LE(before_count, held_count_);

  // Only growth is checked against the limit. A shrink (a release, or a
  // rollback to a savepoint) gives capacity back and never fails, whatever
  // its context carries: BlockTX::unlock carries no limit. No sum here
  // overflows: every message count is bounded by what fits in memory.
  const uint64_t count = held_count_ - before_count + after_count;
  if (ctx.reserve_outbox_messages && grows && count > limit) {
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

  committed_ids_.insert(committed_ids_.end(), change.message_ids_.begin(),
                        change.message_ids_.end());
  change.message_ids_.clear();

  // Every committed message is still counted in held_count_, which keeps it
  // for the rest of the block.
  CHECK_LE(committed_ids_.size(), held_count_);
  return 0;
}

HogDbStatus<void>
OutboxLock::stage_committed_changes(const LockContext &ctx,
                                    ChangeSet & /*changes*/) const
{
  CHECK(ctx.key.is_outbox());

  // A block over the sender's limit is invalid. A proposer never builds one:
  // it reserves its messages when it locks.
  if (committed_message_count() > ctx.max_outbox_block_messages) {
    return HogDbError(HogDbCode::kInvalidExecutorBehavior);
  }

  // Nothing goes into the ChangeSet: outboxes are never written to the DB and
  // do not enter the DB hash.
  //
  // TODO(geoff): hash sorted_committed_message_ids() into this outbox's own
  // hash. Each outbox is hashed on its own; how the block commits to its
  // outboxes' hashes (ProposalHeader::outbound_hash) is decided separately.
  return {};
}

std::vector<OutboundMessageId>
OutboxLock::sorted_committed_message_ids() const
{
  std::vector<OutboundMessageId> out;
  {
    std::scoped_lock lock(mtx_);
    out = committed_ids_;
  }
  std::ranges::sort(out);
  return out;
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
  return committed_ids_.size();
}

} // namespace hogd
