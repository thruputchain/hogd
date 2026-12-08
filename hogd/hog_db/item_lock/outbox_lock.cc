#include "hogd/hog_db/item_lock/outbox_lock.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <mutex>
#include <span>
#include <vector>

#include "db_conflict.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"

namespace hogd {

HogDbStatus<int128_t>
OutboxLock::try_atomic_change_lock(const OutboxIt *before,
                                   const OutboxIt *after,
                                   const LockContext &ctx)
{
  const uint64_t limit = ctx.max_outbox_block_messages;
  const uint64_t before_count = before ? before->message_count() : 0;
  const uint64_t after_count = after ? after->message_count() : 0;

  if (after_count > before_count && after_count > limit) {
    return ctx.conflict(DbConflictCode::CapacityExceeded);
  }

  std::scoped_lock lock(mtx_);
  CHECK_LE(before_count, reserved_count_);

  // Only growth is checked against the limit. A shrink (a release, or a
  // rollback to a savepoint) gives capacity back and never fails, whatever
  // limit its context carries: BlockTX::unlock passes none. No sum here
  // overflows: the reservation and every message count are bounded by what
  // fits in memory, far below 2^64.
  const uint64_t count = reserved_count_ - before_count + after_count;
  if (count > reserved_count_ && count > limit) {
    return ctx.conflict(DbConflictCode::CapacityExceeded);
  }

  reserved_count_ = count;
  return 0;
}

int128_t
OutboxLock::commit_change(bool /*did_finalize*/, int128_t snapshot_cost,
                          OutboxIt &change, const LockContext & /*ctx*/)
{
  // Outbox items have no DB row, so there is never a snapshot item to price.
  CHECK_EQ(snapshot_cost, 0);

  std::scoped_lock lock(mtx_);

  committed_messages_.insert(committed_messages_.end(),
                             std::make_move_iterator(change.messages_.begin()),
                             std::make_move_iterator(change.messages_.end()));
  change.messages_.clear();

  // Every committed message is still covered by its transaction's
  // reservation, which stays held for the rest of the block.
  CHECK_LE(committed_messages_.size(), reserved_count_);
  return 0;
}

// NOLINTBEGIN(readability-convert-member-functions-to-static)
HogDbStatus<void>
OutboxLock::stage_committed_changes(const LockContext &ctx,
                                    ChangeSet & /*changes*/) const
{
  CHECK(ctx.key.is_outbox());

  // Nothing goes into the ChangeSet: outboxes are never written to the DB and
  // do not enter the DB hash.
  //
  // TODO(geoff): insert committed_messages_in_trie_order() into the block's
  // outbox merkle trie under ctx.key. BlockTX::close() stages locks in parallel
  // across workers, so the trie insert must be safe to call concurrently for
  // different outboxes (or be collected here and built after staging).
  return {};
}
// NOLINTEND(readability-convert-member-functions-to-static)

std::vector<std::span<const std::byte>>
OutboxLock::committed_messages_in_trie_order() const
{
  std::scoped_lock lock(mtx_);

  std::vector<std::span<const std::byte>> out;
  out.reserve(committed_messages_.size());
  for (auto const &message : committed_messages_) {
    out.emplace_back(message);
  }
  std::ranges::sort(out, [](auto const &a, auto const &b) {
    return std::ranges::lexicographical_compare(a, b);
  });
  return out;
}

uint64_t
OutboxLock::reserved_message_count() const
{
  std::scoped_lock lock(mtx_);
  return reserved_count_;
}

} // namespace hogd
