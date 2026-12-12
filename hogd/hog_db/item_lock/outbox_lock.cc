#include "hogd/hog_db/item_lock/outbox_lock.h"

#include <algorithm>
#include <limits>
#include <mutex>
#include <vector>

#include "db_conflict.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "outbound_queue.hh"
#include "rpc_types.hh"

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
  const uint64_t before_count = before ? before->message_count() : 0;
  const uint64_t after_count = after ? after->message_count() : 0;

  // Only a proposer's growth is checked: a shrink gives capacity back and
  // never fails, and a validator checks the total at close instead.
  const bool check =
      after_count > before_count &&
      ctx.mode == BlockExecutionMode::kBlockExecutionModeProposal;
  const uint64_t limit =
      check ? limit_of(ctx) : std::numeric_limits<uint64_t>::max();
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

  // A block over the sender's limit is invalid.
  if (committed_message_count() > limit_of(ctx)) {
    return HogDbError(HogDbCode::kInvalidExecutorBehavior);
  }

  // Outboxes are never written to the DB.
  // TODO(geoff): hash sorted_committed_message_ids() into this outbox's hash.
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
