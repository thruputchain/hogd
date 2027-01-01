#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "hogd/base/types.h"
#include "hogd/container/merkle/allocator.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/item_lock/pointer_lock.h"
#include "hogd/hog_db/status.h"
#include "retrocausal_queue.hh"
#include "x23/testlock.h"
#include "x23/vec.h"

namespace hogd {

// No new inserts are admitted once a retrocausal queue's committed
// (block-start) size has reached this bound; see
// RetrocausalQueueLock::try_atomic_change_lock.
inline constexpr uint64_t kMaxRetrocausalQueueLiveEntries =
    static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) -
    kRetrocausalQueueBlockEntriesMaxLen;

// Within a single block, live_entries may overshoot the bound above by at
// most one block of inserts (per-block growth is capped at
// kRetrocausalQueueBlockEntriesMaxLen), giving this hard ceiling on any
// legitimately persisted value. HogDbDAO CHECKs it on every metadata load.
// live_entries is persisted as an unsigned XDR hyper, but storage-cost
// accounting (StorageCostModel::get_retrocausal_queue_cost and the int64_t
// arithmetic in RetrocausalQueueLock) is signed 64-bit; the static_assert
// keeps every admissible count inside the signed domain (issue #2917).
inline constexpr uint64_t kRetrocausalQueueLiveEntriesHardCap =
    kMaxRetrocausalQueueLiveEntries + kRetrocausalQueueBlockEntriesMaxLen;

static_assert(kRetrocausalQueueLiveEntriesHardCap <=
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max()));

class RetrocausalQueueLock {
public:
  using change_type = RetrocausalQueueIt;

  // Committed entries go in [arena]; a pending lock has none.
  explicit RetrocausalQueueLock(ValueArena *arena = nullptr)
    : added_entries_(ArenaAllocator<EntryBytes>(arena)),
      entry_tracking_(
          ArenaAllocator<std::pair<const EntryBytes, EntryTracking>>(arena))
  {}

  static RetrocausalQueueLock *make_in(ValueArena &arena);
  RetrocausalQueueLock *copy_into(ValueArena &arena) const;

  HogDbStatus<int128_t> try_atomic_change_lock(const change_type *before,
                                               const change_type *after,
                                               const LockContext &ctx);

  int128_t commit_change(bool did_finalize, int128_t snapshot_cost,
                         change_type &change, const LockContext &ctx);

  HogDbStatus<void> stage_committed_changes(const LockContext &ctx,
                                            ChangeSet &changes) const;

  // A view of the entry a transaction in the current block inserted at
  // [index], or nullopt past the end.  Valid for this lock's lifetime, so
  // callers must keep the owning BlockTX alive.
  std::optional<x23::BufView> get_concurrent_entry(uint32_t index) const;

  HogDbStatus<RetrocausalQueueMetadata *>
  get_meta(const LockContext *ctx) const;

  // Whether [change] makes its transaction the block's consumer: it holds the
  // slot once it has consumed, and a replace consumes the committed queue
  // described by [meta], so even a kRcqReplace takes the slot whenever that
  // queue still has live entries.
  static bool claims_consumer(const change_type &change,
                              const RetrocausalQueueMetadata &meta)
  {
    return change.holds_consumer_slot() ||
           (change.delta().consume.status() ==
                RetrocausalQueueConsume::kRcqReplace &&
            meta.live_entries > 0);
  }

  static uint64_t live_block_count(const RetrocausalQueueMetadata &meta)
  {
    return meta.max_live_block_num -
           meta.consume_state.max_fully_consumed_block_number;
  }

  // Cleanup all RCQ-specific storage (blocks and metadata) when an RCQ is
  // deleted. Stages removals into the given ChangeSet. When
  // keep_metadata is true, only block entries are removed (used during
  // type changes where the caller overwrites the metadata key).
  static HogDbStatus<void> cleanup_on_deletion(const LockContext &ctx,
                                               ChangeSet &changes,
                                               bool keep_metadata = false);

private:
  // A queue entry's bytes, kept in the block's arena.
  using EntryBytes = std::span<const std::byte>;

  // Uses the process-wide random-keyed SipHash24 to defend against adversarial
  // hash collision attacks on entry_tracking_.
  struct EntryBytesHasher {
    size_t operator()(EntryBytes bytes) const
    {
      return SipHash24::get_default()(bytes);
    }
  };
  struct EntryBytesEqual {
    bool operator()(EntryBytes a, EntryBytes b) const
    {
      return std::ranges::equal(a, b);
    }
  };

  struct EntryTracking {
    uint32_t insert_count = 0;
    uint32_t consume_count = 0;
    uint32_t observe_count = 0;
  };

  struct CommittedConsume {
    RetrocausalQueuePastBlockConsumeDelta past_block_consume;
    std::span<const EntryBytes> current_block_consumed;
  };

  static EntryBytes bytes_of(const QueueEntry &entry);
  static QueueEntry to_entry(EntryBytes bytes);

  // [entry]'s bytes in the arena and its tracking, inserting it if new. The
  // tracking is null once too many distinct entries make the block invalid.
  std::pair<EntryBytes, EntryTracking *>
  track(EntryBytes entry, ValueArena &arena,
        const std::unique_lock<x23::TestLock> & /*held*/);

  // Base metadata loaded from DAO at prepare_lock_contents time.
  // Contains consume_state (head), max_live_block_num (tail), live_entries.
  mutable std::atomic<RetrocausalQueueMetadata *> meta_;
  mutable std::optional<RetrocausalQueueMetadata> meta_cell_;
  mutable x23::TestLock meta_init_mtx_;

  // Set to true when get_meta() encounters a kTypeMismatch error, indicating
  // the key exists in the DAO as a different type (e.g. bytestring). Used by
  // stage_committed_changes to know it must remove the old item even when
  // no RCQ metadata existed in the snapshot.
  mutable bool base_was_different_type_{false};

  // Used in try_atomic_change_lock to ensure MPSC semantics;
  // ensures no two transactions both lock a consume in the same block.
  std::atomic<bool> consumed_{false};

  // Tracks the number of entries reserved by transactions in the current
  // block. This allows try_atomic_change_lock to account for concurrent
  // insertions when checking the block size limit.
  std::atomic<size_t> reserved_entry_count_{0};

  // Used in commit_change to calculate the cost of the change and
  // stage all changes for writing. Not accessed concurrently, since
  // access is limited to commit_change and stage_committed_changes.
  std::vector<EntryBytes, ArenaAllocator<EntryBytes>> added_entries_;
  std::optional<CommittedConsume> consume_delta_;
  // Change in entry count in the whole queue over the set of committed deltas.
  // This is used when calculating marginal storage costs for a committing delta
  // in commit_change.
  ssize_t committed_element_count_delta_{0};
  // Set by the first commit_change on this lock, under mtx_.
  bool has_committed_{false};

  // Tracks per-entry insert, consume, and observe counts across all committed
  // TXs in the current block. insert_count and consume_count are summed across
  // TXs; observe_count is the max per-TX demand (consumes + observations),
  // since a consumed entry cannot also cover an observation within the same TX.
  // At block close, every entry must have insert_count >= consume_count and
  // insert_count >= observe_count.
  std::unordered_map<EntryBytes, EntryTracking, EntryBytesHasher,
                     EntryBytesEqual,
                     ArenaAllocator<std::pair<const EntryBytes, EntryTracking>>>
      entry_tracking_;
  // A block commits at most kRetrocausalQueueBlockEntriesMaxLen inserts on a
  // queue, so an entry past that many distinct ones has no insert to match.
  bool too_many_tracked_entries_{false};

  // Returns true if any consumed current-block entry was not matched by an
  // insert, or any observed entry was never inserted. Called by
  // stage_committed_changes() at block close time.
  bool has_unmatched_entries() const;

  mutable x23::TestLock mtx_;
};

static_assert(item_lock<RetrocausalQueueLock>);

} // namespace hogd
