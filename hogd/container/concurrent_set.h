#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <functional>
#include <memory>

#include "hogd/base/compiler.h"
#include "hogd/base/log.h"
#include "hogd/base/types.h"

namespace hogd {

// This should require std::atomic<T>::is_always_lock_free but g++ gives back
// false for uint128_t, which is our main use case.
template<typename T>
concept concurrent_set_element =
    std::unsigned_integral<T> && requires(const T &a) {
      { std::hash<T>{}(a) } -> std::convertible_to<std::size_t>;
    };

// Careful here. While these seem to be tunable, kEmpty must match whatever the
// default constructor of T does since that is what we use to initialize the
// hash set arrays. kInserting marks a slot that an insert has claimed but not
// yet published; see ConcurrentSet::try_insert.
template<typename T> struct DefaultConcurrentSetTraits {
  static constexpr T kEmpty = T{};
  static constexpr T kTombstone = ~T{};
  static constexpr T kInserting = ~T{} - T{1};
  static size_t hash(const T &v) { return std::hash<T>{}(v); }
};

// Why an insert did not add the value. A caller feeding a set untrusted values
// needs to tell these apart without knowing how the set represents empty and
// erased slots: kValueReserved says the set can never store this value, which
// is a property of the input rather than of the set's contents.
enum class InsertResult {
  kInserted,       // this call added the value
  kAlreadyPresent, // the value was already in the set
  kValueReserved,  // the set reserves this value to mark slot state
};

template<concurrent_set_element T,
         typename TraitsT = DefaultConcurrentSetTraits<T>,
         typename Allocator = std::allocator<std::atomic<T>>>
class alignas(alignof(T)) ConcurrentSet {
public:
  using Traits = TraitsT;
  using allocator_type = Allocator;

  static_assert(Traits::kEmpty != Traits::kTombstone &&
                    Traits::kEmpty != Traits::kInserting &&
                    Traits::kTombstone != Traits::kInserting,
                "The three reserved slot markers must be distinct");

  explicit ConcurrentSet(const Allocator &alloc = Allocator())
    : initial_level_{Traits::kEmpty}, alloc_(alloc), capacity_{kInitialCapacity}
  {}

  ConcurrentSet(const ConcurrentSet &other) = delete;
  ConcurrentSet &operator=(const ConcurrentSet &other) = delete;

  ~ConcurrentSet()
  {
    ChunkTableAllocator table_alloc(alloc_);
    size_t n_levels = levels();
    for (size_t level = 1; level < n_levels; level++) {
      auto **chunks = extra_levels_[level - 1].load(std::memory_order_relaxed);
      size_t n_chunks = chunks_for_level(level);
      for (size_t c = 0; c < n_chunks; c++) {
        alloc_.deallocate(chunks[c], entries_per_chunk(level));
      }
      table_alloc.deallocate(chunks, n_chunks);
    }
  }

  // Return the number of live elements in the set. Since inserts
  // and erases are tracked separately and the count fields are not
  // the linearization point, the returned value isn't precise under
  // concurrent inserts and erases.
  size_t size() const
  {
    return inserts_.load(std::memory_order_relaxed) -
           erases_.load(std::memory_order_relaxed);
  }

  InsertResult try_insert(const T &value)
  {
    if (is_reserved(value)) {
      return InsertResult::kValueReserved;
    }

    size_t hash = Traits::hash(value);

    size_t level = -1;
    while (true) {
    outer:
      ++level;
      size_t level_capacity = entries_for_level(level);
      assert((level_capacity & (level_capacity - 1)) == 0);

      for (size_t i = 0; i < level_capacity; i++) {
        size_t index = (hash + i) & (level_capacity - 1);
        auto l = get_level(level);

        T v = l[index].load(std::memory_order_acquire);
        if (v == Traits::kInserting) {
          v = cancel_claim(l[index]);
        }
        if (v == value) {
          return InsertResult::kAlreadyPresent;
        }
        if (v != Traits::kEmpty) {
          continue;
        }
        // if we found an empty slot, we can only insert to it if it is the
        // deepest level, otherwise we need to move down to the next level.
        if (level < levels() - 1) {
          // Re-read the slot. Between our original load (which saw kEmpty) and
          // the levels() check above, a concurrent thread may have CAS'd our
          // value into this slot and then triggered try_resize(), adding a
          // deeper level. Without this re-read, we would skip to the new
          // deeper level without ever seeing the concurrent insert, and could
          // insert a duplicate there. The remaining TOCTOU (value inserted
          // after this re-read) is covered by the stale-level check below.
          //
          // The fence pairs with the one after a successful claim: a claim
          // whose stale-level recheck did not observe the level this thread
          // is about to descend past must be observed by this re-read
          // ([atomics.order] p4.4 through the resizer's level-count store),
          // so one of the two inserts always sees the other. Without it this
          // load/claim pair is store-buffering that RCpc arm64 reorders.
          std::atomic_thread_fence(std::memory_order_seq_cst);
          v = l[index].load(std::memory_order_acquire);
          if (v == Traits::kInserting) {
            v = cancel_claim(l[index]);
          }
          if (v == value) {
            return InsertResult::kAlreadyPresent;
          }
          if (v != Traits::kEmpty) {
            continue;
          }
          goto outer;
        }

        // We are at the deepest level, so claim the slot. A claim reserves the
        // slot without publishing a value. erase() never matches kInserting, so
        // an erase can no longer consume its tombstone on an insert that has
        // not committed to publishing yet, which is what let a stale copy
        // survive in a level that a resize had displaced.
        if (l[index].compare_exchange_strong(v, Traits::kInserting,
                                             std::memory_order_release,
                                             std::memory_order_relaxed)) {
          // Count the claim, not the publication: the slot is consumed either
          // way, and try_resize() derives the load factor from inserts_.
          inserts_.fetch_add(1, std::memory_order_relaxed);

          // The claim store must be globally visible before we sample the
          // level count below, or a same-value insert that probed this slot
          // while it was still empty can publish into a deeper level while
          // our stale recheck lets us publish here (store-buffering: claim
          // CAS release + level-count acquire load order nothing). Pairs
          // with the fence before the descend-path re-read above; seq_cst
          // on the claim CAS alone would not do it, since no other
          // participating operation is seq_cst. x86 RMWs are full fences so
          // this only changes arm64 RCpc behavior.
          std::atomic_thread_fence(std::memory_order_seq_cst);

          // A resize may have added a deeper level between our levels() check
          // and the claim. If so, a concurrent inserter of the same value could
          // have placed it in the new level, so give up this claim instead of
          // publishing a second copy, and retry from level 0.
          if (level < levels() - 1) {
            cancel_claim(l[index]);
            level = static_cast<size_t>(-1);
            goto outer;
          }

          T claimed = Traits::kInserting;
          if (!l[index].compare_exchange_strong(claimed, value,
                                                std::memory_order_release,
                                                std::memory_order_relaxed)) {
            // A concurrent insert cancelled our claim, so this slot is now a
            // tombstone and that thread already accounted for the erase. Start
            // over: the value may have been published in another slot since.
            level = static_cast<size_t>(-1);
            goto outer;
          }

          // It might have been the case that there was sufficient capacity when
          // we started try_insert, but we don't know that our insert didn't
          // raise the load further. So, resize if necessary before retrying.
          try_resize();
          return InsertResult::kInserted;
        }
        // Another thread took the slot first.
        if (v == Traits::kInserting) {
          v = cancel_claim(l[index]);
        }
        if (v == value) {
          return InsertResult::kAlreadyPresent;
        }
      }

      // this should *almost* never happen. the one place we can run into this
      // is if lots of concurrent inserts start but don't complete and there
      // isn't sufficient space in the level they started in for them all to
      // complete. If this does happen, first check to see if any levels have
      // been added, and restart there. Otherwise, try to add a level.
      if (level < levels() - 1) {
        goto outer;
      }
      else {
        try_resize();
        --level; // Retry this level: ++level at outer restores it.
                 // Concurrent inserts will eventually update inserts_,
                 // allowing try_resize to add a level, or free up slots.
      }
    }
  }

  bool contains(T value) { return do_contains(value, false); }
  bool erase(T value) { return do_contains(value, true); }

  // Iterates the live values while inserts, erases and growth run
  // concurrently. *it returns the value its slot held when the iterator
  // reached it. A value present for the whole walk is returned exactly once;
  // one erased and re-inserted during the walk may be returned twice.
  class Iterator {
    ConcurrentSet *set_;
    size_t index_{0};
    size_t level_{0};
    // Level count when the walk began. Levels added later hold only values
    // inserted after begin(), which the walk need not return.
    size_t n_levels_;
    T value_{};

    Iterator(ConcurrentSet *set, size_t n_levels)
      : set_(set), n_levels_(n_levels)
    {}

    T load() const
    {
      return set_->get_level(level_)[index_].load(std::memory_order_acquire);
    }
    bool at_end() const { return level_ == n_levels_; }

    friend class ConcurrentSet;

  public:
    T operator*() const { return value_; }

    Iterator &operator++()
    {
      do {
        index_++;
        if (index_ == entries_for_level(level_)) {
          level_++;
          index_ = 0;
        }
      } while (!at_end() && is_reserved(value_ = load()));
      return *this;
    }

    // end() is a sentinel: any iterator that has finished its walk equals it.
    bool operator==(const Iterator &other) const
    {
      if (at_end() || other.at_end()) {
        return at_end() == other.at_end();
      }
      return index_ == other.index_ && level_ == other.level_;
    }
    bool operator!=(const Iterator &other) const { return !(*this == other); }
  };

  Iterator begin()
  {
    auto it = Iterator(this, levels());
    it.value_ = it.load();
    if (is_reserved(it.value_)) {
      ++it;
    }
    return it;
  }

  Iterator end() { return Iterator(this, 0); }

private:
  // The values the set reserves to mark slot state, which it therefore cannot
  // store. Kept internal: callers learn about them from try_insert's result
  // rather than by asking, so the set's slot encoding stays its own business.
  static bool is_reserved(const T &v)
  {
    return v == Traits::kEmpty || v == Traits::kTombstone ||
           v == Traits::kInserting;
  }

  // Tombstone a slot that holds an in-flight claim. The claim's owner calls
  // this to give up a claim it can no longer publish, and another insert calls
  // it to cancel a claim it must not walk past. Returns what the slot holds
  // afterwards: kTombstone if this call or a racing one cancelled the claim, or
  // the value the owner published just before we got here. No thread ever waits
  // on a claim, so try_insert keeps the progress guarantee it had before: a
  // cancelled owner retries, and the thread that cancelled it moves on.
  T cancel_claim(std::atomic<T> &slot)
  {
    T expected = Traits::kInserting;
    if (slot.compare_exchange_strong(expected, Traits::kTombstone,
                                     std::memory_order_release,
                                     std::memory_order_relaxed)) {
      erases_.fetch_add(1, std::memory_order_relaxed);
      return Traits::kTombstone;
    }
    return expected;
  }

  constexpr static size_t entries_for_level(size_t level)
  {
    return kInitialCapacity * (size_t{1} << level);
  }

  // A level's slots, kept in chunks of at most kChunkEntries so that no
  // allocation exceeds 32 KiB.
  class Level {
  public:
    explicit Level(std::atomic<T> *const *chunks) : chunks_(chunks) {}
    std::atomic<T> &operator[](size_t index) const
    {
      return chunks_[index / kChunkEntries][index % kChunkEntries];
    }

  private:
    std::atomic<T> *const *chunks_;
  };

  Level get_level(size_t level)
  {
    if (level == 0) {
      return Level(initial_chunks_.data());
    }
    return Level(extra_levels_[level - 1].load(std::memory_order_acquire));
  }

  size_t levels() const
  {
    return extra_level_count_.load(std::memory_order_acquire) + 1;
  }

  static constexpr size_t entries_per_chunk(size_t level)
  {
    return std::min(entries_for_level(level), kChunkEntries);
  }
  static constexpr size_t chunks_for_level(size_t level)
  {
    return entries_for_level(level) / entries_per_chunk(level);
  }

  std::atomic<T> **allocate_level(size_t level)
  {
    ChunkTableAllocator table_alloc(alloc_);
    size_t n_chunks = chunks_for_level(level);
    auto **chunks = table_alloc.allocate(n_chunks);
    for (size_t c = 0; c < n_chunks; c++) {
      chunks[c] = alloc_.allocate(entries_per_chunk(level));
      std::uninitialized_value_construct_n(chunks[c], entries_per_chunk(level));
    }
    return chunks;
  }

  // If the number of inserts hasn't exceeded the load factor of the set,
  // do nothing, otherwise, add a new level to the set.
  void try_resize()
  {
    size_t capacity;
    while ((capacity = capacity_.load(std::memory_order_acquire)) ==
           kCapacityResizeLock) {
      cpu_relax();
    }

    size_t inserts = inserts_.load(std::memory_order_relaxed);
    if (inserts < capacity * kResizeLoadFactor) {
      // resize not needed.
      return;
    }

    size_t cap = capacity;
    while (cap != kCapacityResizeLock) {
      if (capacity_.compare_exchange_strong(cap, kCapacityResizeLock)) {
        // we are the ones who are going to resize, but first check to make sure
        // someone else didn't already acquire/release the resize lock to do the
        // resize.
        size_t inserts = inserts_.load(std::memory_order_relaxed);
        if (inserts < cap * kResizeLoadFactor) {
          // resize not needed, release and return.
          capacity_.store(cap, std::memory_order_release);
          return;
        }

        size_t n_levels = levels();
        CHECK_LE(n_levels, kMaxExtraLevels);
        size_t added_cap = entries_for_level(n_levels);
        // Publish the level before the count that makes it visible.
        extra_levels_[n_levels - 1].store(allocate_level(n_levels),
                                          std::memory_order_release);
        extra_level_count_.store(n_levels, std::memory_order_release);
        capacity_.store(cap + added_cap, std::memory_order_release);
        break;
      }
    }

    while (capacity_.load(std::memory_order_acquire) == kCapacityResizeLock) {
      cpu_relax();
    }
  }

  // Search for a value in the set. If erase is true, erase it.
  // Returns true if the value was found (and erased if erase is true).
  bool do_contains(T value, bool erase)
  {
    // A reserved value can never have been stored, so it is definitively
    // absent and there is nothing to erase. Answering instead of panicking is
    // what keeps callers from having to pre-screen untrusted values.
    if (is_reserved(value)) {
      return false;
    }

    size_t hash = Traits::hash(value);

    size_t level = -1;
    while (true) {
    outer:
      size_t level_capacity = entries_for_level(++level);
      assert((level_capacity & (level_capacity - 1)) == 0);

      for (size_t i = 0; i < level_capacity; i++) {
        size_t index = (hash + i) & (level_capacity - 1);
        auto l = get_level(level);

        T v = l[index].load(std::memory_order_acquire);
        if (v == value) {
          bool r = true;
          if (erase) {
            // This is subtle. Note here the only overwrites allowed on an entry
            // are for ones that are non-empty and non-tombstone. Hence, if we
            // see CAS failure, it must be because another thread erased the
            // entry, so there is no need to retry.
            r = l[index].compare_exchange_strong(v, Traits::kTombstone,
                                                 std::memory_order_release,
                                                 std::memory_order_relaxed);
            if (r) {
              erases_.fetch_add(1, std::memory_order_relaxed);
            }
          }
          return r;
        }
        // Anything else keeps the probe going, including a slot claimed by an
        // in-flight insert. Unlike try_insert we neither wait on nor cancel a
        // claim: cancelling one would destroy an insert of some unrelated
        // value, and if the claim does settle into value then that insert is
        // concurrent with this call, so ordering it after us is a valid
        // linearization. Walking past a claim cannot hide an already-published
        // copy, since the probe continues to the end of the sequence.
        if (v != Traits::kEmpty) {
          continue;
        }

        if (level < levels() - 1) {
          goto outer;
        }

        return false;
      }

      // in case a level was added since we started looking for a value in the
      // current level, restart the search in the new level.
      if (level < levels() - 1) {
        goto outer;
      }

      return false;
    }

    // Shouldn't happen: the hash table should always resize before there
    // are no empty slots left in it.
    panic("ConcurrentSet::contains should never get here");
  }

  static constexpr size_t kCapacityResizeLock = ~0;

  // Initial capacity of the hash table. Must be a power of two.
  static constexpr size_t kInitialCapacity = 8;
  static_assert((kInitialCapacity & (kInitialCapacity - 1)) == 0,
                "Initial capacity must be a power of two");
  // This container does not rehash when it grows, so needs to resize well
  // before it runs out of space. Numbers much above 0.5 cause large sets
  // to get very slow.
  static constexpr double kResizeLoadFactor = 0.5;

  static constexpr size_t kChunkEntries = (32 * 1024) / sizeof(std::atomic<T>);
  // Far more than any set reaches: level 32 alone would hold 2^35 entries.
  static constexpr size_t kMaxExtraLevels = 32;

  using ChunkTableAllocator = typename std::allocator_traits<
      Allocator>::template rebind_alloc<std::atomic<T> *>;

  std::atomic<T> initial_level_[kInitialCapacity];
  std::array<std::atomic<T> *, 1> initial_chunks_{initial_level_};
  Allocator alloc_;
  // Each level is an array of entries_for_level(level) entries. Once more than
  // kResizeLoadFactor of the entries are filled for the whole structure, a new
  // level is added which is twice as large as the previous level.
  std::array<std::atomic<std::atomic<T> **>, kMaxExtraLevels> extra_levels_{};
  std::atomic<size_t> extra_level_count_{0};

  // Number of insertions over all time to the structure. Used to give back
  // approximate size for the structure and to decide on resizing.
  std::atomic<size_t> inserts_{0};
  // Number of erasures over all time to the structure. Used in size() to
  // account for erasures.
  std::atomic<size_t> erases_{0};

  // Amount of total space in all levels of the hash table.
  std::atomic<size_t> capacity_{kInitialCapacity};

  friend class ConcurrentSetHelper;
};

} // namespace hogd
