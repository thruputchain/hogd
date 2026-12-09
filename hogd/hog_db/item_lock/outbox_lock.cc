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
#include "types.hh"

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
                          OutboxIt &change, const LockContext &ctx)
{
  // Outbox items have no DB row, so there is never a snapshot item to price.
  CHECK_EQ(snapshot_cost, 0);

  const ContractAddress sender = ctx.key.to_contract_address();

  std::scoped_lock lock(mtx_);

  committed_messages_.reserve(committed_messages_.size() +
                              change.message_ids_.size());
  for (auto const &message_id : change.message_ids_) {
    committed_messages_.push_back(
        OutboundMessage{.sender = sender, .message_id = message_id});
  }
  change.message_ids_.clear();

  // Every committed message is still counted in held_count_, which keeps it
  // for the rest of the block.
  CHECK_LE(committed_messages_.size(), held_count_);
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
  // TODO(geoff): add committed_messages_in_tree_order() as leaves of the
  // block's tree of outbound messages, whose root is
  // ProposalHeader::outbound_hash. BlockTX::close() stages locks in parallel
  // across workers, so either collect each outbox's leaves here and build the
  // tree after staging, or make the insert safe to call concurrently.
  return {};
}

std::vector<OutboundMessage const *>
OutboxLock::committed_messages_in_tree_order() const
{
  std::scoped_lock lock(mtx_);

  std::vector<OutboundMessage const *> out;
  out.reserve(committed_messages_.size());
  for (auto const &message : committed_messages_) {
    out.push_back(&message);
  }
  // OutboundMessage orders by its fields in declaration order: sender, then
  // message_id. Every message here has the same sender.
  std::ranges::sort(out, [](OutboundMessage const *a,
                            OutboundMessage const *b) { return *a < *b; });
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
  return committed_messages_.size();
}

} // namespace hogd
