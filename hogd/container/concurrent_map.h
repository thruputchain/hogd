#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <type_traits>
#include <utility>
#include <vector>

#include <x23/nodestroy.h>
#include <x23/threadpool.h>

#include "hogd/base/bits.h"
#include "hogd/base/cleanup.h"
#include "hogd/base/compiler.h"
#include "hogd/base/coropoll.h"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/container/merkle/allocator.h"

namespace hogd {

// A lockfree map designed for heavily contended accesses.
// This map does not support deletion, and does not garbage collect internal
// state. Nor does it rebalance the map, if nodes are inserted in a skewed
// distribution. This means that this map is best used for e.g. one block, and
// then discarded entirely.
//
// The tradeoff is that insertions are lockfree, and that writes are only
// performed if the key is not present. Looking up an entry already in the map
// only performs atomic read operations (i.e. no shared locks).

namespace detail {

// Linked list of values, to resolve hash collisions.
// These are kept in an unsorted (arbitrary) order.  Items are appended to the
// end.
template<typename KeyType, typename Value,
         typename KeyEqual = std::equal_to<KeyType>>
class alignas(kCacheLineSize) ValueBucket {
public:
  template<typename... Args> requires std::constructible_from<Value, Args...>
  ValueBucket(KeyType key, Args &&...args)
    : key_(std::move(key)), next_ptr_(nullptr),
      value_(std::forward<Args>(args)...)
  {}

  using value_bucket_t = ValueBucket<KeyType, Value, KeyEqual>;

  ValueBucket(const ValueBucket &) = delete;
  ValueBucket &operator=(const ValueBucket &) = delete;
  ValueBucket(ValueBucket &&) noexcept = delete;
  ValueBucket &operator=(ValueBucket &&) noexcept = delete;

  const KeyType key_;
  // Does not own the next_ptr_.  Memory is freed when the bump allocator is
  // destroyed.
  std::atomic<value_bucket_t *> next_ptr_;
  // Hardcoded to 64 (x86 cache line) rather than kCacheLineSize, which can
  // be 256 on aarch64 and would waste too much padding.
  alignas(64) Value value_;

  // You almost certainly do not want to do an insert concurrent with a
  // for_each. In such a situation, the insert() might or might not get picked
  // up the the for_each.
  template<typename Func>
  requires std::invocable<Func, std::pair<const KeyType &, Value &>>
  static void for_each(std::atomic<value_bucket_t *> *scan_ptr, Func &f)
  {
    while (auto *next_value_bucket =
               scan_ptr->load(std::memory_order_acquire)) {
      f(std::make_pair(std::cref(next_value_bucket->key_),
                       std::ref(next_value_bucket->value_)));
      scan_ptr = &next_value_bucket->next_ptr_;
    }
  }

  // DO NOT insert concurrent with a for_each_destructive.
  template<typename Func>
  requires std::invocable<Func, std::pair<const KeyType &, Value &>>
  static void for_each_destructive(value_bucket_t *value_bucket, Func &f)
  {
    while (value_bucket != nullptr) {
      auto *next_bucket =
          value_bucket->next_ptr_.load(std::memory_order_acquire);
      try {
        f(std::make_pair(std::cref(value_bucket->key_),
                         std::ref(value_bucket->value_)));
      } catch (...) {
        value_bucket->~value_bucket_t();
        clear(next_bucket);
        throw;
      }
      value_bucket->~value_bucket_t();
      value_bucket = next_bucket;
    }
  }

  static Value *get(std::atomic<value_bucket_t *> *scan_ptr, const KeyType &key)
  {
    // acquire to synchronize with the last insertion.
    while (auto *next_value_bucket =
               scan_ptr->load(std::memory_order_acquire)) {
      if (KeyEqual{}(next_value_bucket->key_, key)) {
        return &next_value_bucket->value_;
      }
      scan_ptr = &next_value_bucket->next_ptr_;
    }
    return nullptr;
  }

  static void clear(value_bucket_t *value_bucket)
  {
    while (value_bucket != nullptr) {
      value_bucket_t *next_value_bucket =
          value_bucket->next_ptr_.load(std::memory_order_acquire);
      value_bucket->~value_bucket_t();
      value_bucket = next_value_bucket;
    }
  }

  // Adds one to group_size if this call inserts the entry.
  template<typename Allocator, typename... Args>
  requires std::constructible_from<Value, Args...>
  static Value *insert(std::atomic<value_bucket_t *> *scan_ptr,
                       Allocator &allocator, std::atomic<uint32_t> &group_size,
                       const KeyType &key, Args &&...args)
  {
    // The value bucket that we might create in this iteration of insert.
    // Starts as nullptr, instantiated if we try to insert.
    value_bucket_t *new_value_bucket = nullptr;

    value_bucket_t *next_value_bucket =
        scan_ptr->load(std::memory_order_acquire);

    while (true) {
      // If we're at the end of the list, try to insert.
      if (next_value_bucket == nullptr) {

        if (!new_value_bucket) {
          // This call to construct new_value_bucket only happens at most once.
          // NOLINTBEGIN(bugprone-use-after-move)
          new_value_bucket = allocator.alloc();
          CHECK_PTR(new_value_bucket);
          new (new_value_bucket)
              value_bucket_t{key, std::forward<Args>(args)...};
          // NOLINTEND(bugprone-use-after-move)
        }
        assert(KeyEqual{}(new_value_bucket->key_, key));

        if (scan_ptr->compare_exchange_strong(next_value_bucket,
                                              new_value_bucket,
                                              std::memory_order_release,
                                              std::memory_order_acquire)) {
          group_size.fetch_add(1, std::memory_order_relaxed);
          return &new_value_bucket->value_;
        }

        // Insertion failed; next_value_bucket now contains the value of
        // scan_ptr.load() from the compare_exchange_strong.
        cpu_relax();
        continue;
      }

      assert(next_value_bucket != nullptr);

      // Not at a nullptr, so try scanning the current object for a match
      if (KeyEqual{}(next_value_bucket->key_, key)) {
        if (new_value_bucket) {
          new_value_bucket->~value_bucket_t();
        }
        return &next_value_bucket->value_;
      }

      // Continue scanning the list
      scan_ptr = &next_value_bucket->next_ptr_;
      next_value_bucket = scan_ptr->load(std::memory_order_acquire);
    }
  }
};

} // namespace detail

// How a ConcurrentMap disposes of its values once it is cleared or destroyed.
enum class ValueDisposal {
  // Destroy every value.
  kDestroy,
  // Never destroy values; disposal only leaves every head nullptr. The owner
  // guarantees no value in the map owns anything outside the map's storage,
  // value_arena() included. Keys must be trivially destructible.
  kSkipDestructors,
};

// BucketAllocator allocates the bucket-head array; it exists so tests can
// account for those allocations.
template<typename KeyType, typename Value, typename Hasher = std::hash<KeyType>,
         ValueDisposal Disposal = ValueDisposal::kDestroy,
         typename BucketAllocator =
             std::allocator<std::atomic<detail::ValueBucket<KeyType, Value> *>>>
class ConcurrentMap {
public:
  using shortkey_t = uint16_t;
  using value_bucket_t = detail::ValueBucket<KeyType, Value>;
  using bucket_array_t =
      std::vector<std::atomic<value_bucket_t *>, BucketAllocator>;
  using value_allocator_t = BumpAllocator<value_bucket_t, 8192>;

  // Consecutive bucket heads that share one entry count.
  static constexpr size_t kHeadsPerGroup = 256;

  static constexpr bool kSkipsDestructors =
      Disposal == ValueDisposal::kSkipDestructors;
  static_assert(!kSkipsDestructors || std::is_trivially_destructible_v<KeyType>,
                "kSkipDestructors never destroys keys either");

  // Upper bound on the cleared storages (bucket array + value allocator)
  // retained for reuse by maps of this type; see StoragePool below.
  static constexpr size_t kMaxPooledStorages = 4;

  ConcurrentMap(size_t n_buckets = 1'048'576, Hasher hasher = Hasher())
    : ConcurrentMap(acquire_storage(n_buckets), hasher)
  {
    assert(std::has_single_bit(n_buckets));
  }

  ~ConcurrentMap()
  {
    Storage storage{std::move(buckets_), std::move(group_sizes_),
                    std::move(value_allocator_), std::move(value_arena_)};
    if (cleared_) {
      recycle(std::move(storage));
      return;
    }
    // Clearing walks every bucket head (1M by default), so a pool worker hands
    // it to another worker via spawn() rather than stalling; any other thread
    // clears inline, which keeps static teardown synchronous.
    if (x23::ThreadPool::get_thread_pool() == nullptr) {
      dispose_heads(storage.buckets);
      recycle(std::move(storage));
      return;
    }
    default_threadpool().spawn([storage = std::move(storage)]() mutable {
      dispose_heads(storage.buckets);
      recycle(std::move(storage));
    });
  }

  // Blocks until storage handed to the pool by earlier destructors has been
  // cleared and returned to the storage pool. For tests; must not be called
  // from a pool worker.
  static void wait_for_background_recycling() { default_threadpool().drain(); }

  static_assert(
      std::unsigned_integral<decltype(Hasher()(std::declval<KeyType>()))>);
  static_assert(sizeof(decltype(Hasher()(std::declval<KeyType>()))) >=
                    sizeof(uint64_t),
                "insufficient entropy otherwise");

  Value *get(const KeyType &key)
  {
    assert(!cleared_);
    uint64_t overall_shortkey = hasher_(key);
    size_t bucket_index = overall_shortkey & (buckets_.size() - 1);

    assert(buckets_.size() > bucket_index);

    auto *bucket = &buckets_[bucket_index];
    return value_bucket_t::get(bucket, key);
  }

  template<typename... Args> requires std::constructible_from<Value, Args...>
  Value *insert_or_get(const KeyType &key, Args &&...args)
  {
    assert(!cleared_);
    uint64_t overall_shortkey = hasher_(key);
    size_t bucket_index = overall_shortkey & (buckets_.size() - 1);

    assert(buckets_.size() > bucket_index);

    auto *bucket = &buckets_[bucket_index];
    return value_bucket_t::insert(bucket, *value_allocator_,
                                  group_sizes_[bucket_index / kHeadsPerGroup],
                                  key, std::forward<Args>(args)...);
  }

  // The number of entries. Do not call concurrently with an insert.
  size_t size() const
  {
    assert(!cleared_);
    size_t total = 0;
    for (const auto &group_size : group_sizes_) {
      total += group_size.load(std::memory_order_relaxed);
    }
    return total;
  }

  // Submits jobs to scope that together run f on every entry, each job but the
  // last taking at least entries_per_job. f and the map must outlive the jobs,
  // and nothing may insert until they finish.
  template<typename Func>
  requires std::invocable<Func &, std::pair<const KeyType &, Value &>>
  void submit_for_each(WorkerPool::JobScope &scope, Func &f,
                       size_t entries_per_job)
  {
    assert(!cleared_);
    size_t begin = 0;
    size_t entries = 0;
    for (size_t end = 1; end <= group_sizes_.size(); ++end) {
      entries += group_sizes_[end - 1].load(std::memory_order_relaxed);
      if (entries == 0 ||
          (entries < entries_per_job && end < group_sizes_.size())) {
        continue;
      }
      scope.submit(
          [this, &f, begin, end] { for_each_in_groups(begin, end, f); });
      begin = end;
      entries = 0;
    }
  }

  template<typename Func>
  requires std::invocable<Func, std::pair<const KeyType &, Value &>>
  void for_each_parallel(Func f, size_t width = 1024,
                         WorkerPool &pool = WorkerPool::get_default_pool())
  {
    assert(!cleared_);
    pool.for_each_parallel(
        buckets_,
        [&f](std::atomic<value_bucket_t *> &bucket) {
          value_bucket_t::for_each(&bucket, f);
        },
        width);
  }

  // This variant clears the associated value buckets in the map as
  // it performs the iteration. With kSkipDestructors it destroys nothing and
  // only nulls each non-empty head once it has visited it.
  template<typename Func>
  requires std::invocable<Func, std::pair<const KeyType &, Value &>>
  void for_each_parallel_destructive(
      Func f, size_t width = 1024,
      WorkerPool &pool = WorkerPool::get_default_pool())
  {
    assert(!cleared_);
    std::atomic<size_t> cleared_count = 0;
    std::vector<std::future<void>> futures;
    futures.reserve(pool.worker_count());
    Defer drain{[&futures] {
      for (auto &f : futures)
        f.wait();
    }};
    for (size_t i = 0; i < pool.worker_count(); i++) {
      futures.push_back(pool.submit([&] {
        while (true) {
          size_t start =
              cleared_count.fetch_add(width, std::memory_order_relaxed);
          size_t end = std::min<size_t>(start + width, buckets_.size());
          for (size_t i = start; i < end; i++) {
            if constexpr (kSkipsDestructors) {
              // No concurrent inserts, so a load and store replace exchange().
              auto &head = buckets_[i];
              if (head.load(std::memory_order_relaxed) != nullptr) {
                value_bucket_t::for_each(&head, f);
                head.store(nullptr, std::memory_order_relaxed);
              }
            }
            else {
              value_bucket_t *bucket =
                  buckets_[i].exchange(nullptr, std::memory_order_acquire);
              value_bucket_t::for_each_destructive(bucket, f);
            }
          }
          if (start + width >= buckets_.size()) {
            return;
          }
        }
      }));
    }
    drain.reset();
    for (auto &future : futures) {
      // Rethrows the exception, if it exists.
      future.get();
    }
    cleared_ = true;
  }

  // Like for_each_parallel_destructive but computes width to produce roughly
  // worker_count() jobs, avoiding excessive dispatch overhead when
  // scanning the full bucket array.
  template<typename Func>
  requires std::invocable<Func, std::pair<const KeyType &, Value &>>
  void for_each_parallel_destructive_among_workers(
      Func f, WorkerPool &pool = WorkerPool::get_default_pool())
  {
    for_each_parallel_destructive(std::move(f), worker_width(pool), pool);
  }

  // Memory for state the map's values own. It stays valid until the map's
  // storage is recycled, after every value is destroyed or abandoned.
  ValueArena &value_arena() { return *value_arena_; }

  // With kSkipDestructors this only zeroes the heads, on the calling thread.
  void clear(WorkerPool &pool = WorkerPool::get_default_pool(),
             size_t width = 1024)
  {
    assert(!cleared_);
    if constexpr (kSkipsDestructors) {
      zero_heads(buckets_);
      cleared_ = true;
      return;
    }
    pool.for_each_parallel(
        buckets_,
        [](std::atomic<value_bucket_t *> &bucket) {
          value_bucket_t::clear(
              bucket.exchange(nullptr, std::memory_order_acquire));
        },
        width);
    cleared_ = true;
  }

private:
  using group_sizes_t = std::vector<std::atomic<uint32_t>>;

  // The memory behind a map: the bucket-head array, its entry counts, the
  // bump allocator that owns every value bucket, and the arena for what the
  // values own.
  struct Storage {
    bucket_array_t buckets;
    group_sizes_t group_sizes;
    std::unique_ptr<value_allocator_t> value_allocator;
    std::unique_ptr<ValueArena> value_arena;
  };

  ConcurrentMap(Storage storage, Hasher hasher)
    : buckets_(std::move(storage.buckets)),
      group_sizes_(std::move(storage.group_sizes)),
      value_allocator_(std::move(storage.value_allocator)),
      value_arena_(std::move(storage.value_arena)), hasher_(hasher)
  {}

  // Cleared storages are recycled through a small bounded per-map-type pool,
  // so a block-scoped map (e.g. BlockTX's lock maps) does not allocate and
  // zero a fresh 8MB head array, nor mmap, page-fault and munmap the value
  // regions, on every block. A pooled storage keeps the value regions its
  // last map needed (64MB each), so the pool retains at most
  // kMaxPooledStorages times a large map's footprint.
  struct StoragePool {
    StoragePool() { storages.reserve(kMaxPooledStorages); }

    std::mutex mutex;
    // Never grows past kMaxPooledStorages, so with the reserve() above
    // release_storage()'s push_back cannot allocate.
    std::vector<Storage> storages;
  };

  static StoragePool &storage_pool()
  {
    // Never destroyed: a map owned by a static initialized before the pool
    // is destroyed after it, and must still be able to return its storage.
    static x23::NoDestroy<StoragePool> pool;
    return *pool;
  }

  static Storage acquire_storage(size_t n_buckets)
  {
    {
      StoragePool &pool = storage_pool();
      std::scoped_lock g(pool.mutex);
      for (auto it = pool.storages.begin(); it != pool.storages.end(); ++it) {
        if (it->buckets.size() == n_buckets) {
          Storage storage = std::move(*it);
          pool.storages.erase(it);
          return storage;
        }
      }
    }
    // The vectors value-initialize every head to nullptr and every count to 0.
    return Storage{bucket_array_t(n_buckets),
                   group_sizes_t(divide_up(n_buckets, kHeadsPerGroup)),
                   std::make_unique<value_allocator_t>(),
                   std::make_unique<ValueArena>()};
  }

  // Requires null heads, zeroed counts and a reset allocator.
  // Takes the storage by value so that it is freed here if the pool is full.
  //
  // Every storage released here was handed out by acquire_storage(), which
  // constructs the pool first, so the reserve() in StoragePool's constructor
  // never runs on this path and nothing here can throw. clang-tidy cannot see
  // that ordering through the function-local static.
  // NOLINTNEXTLINE(bugprone-exception-escape)
  static void release_storage(Storage storage) noexcept
  {
    StoragePool &pool = storage_pool();
    std::scoped_lock g(pool.mutex);
    if (pool.storages.size() < kMaxPooledStorages) {
      pool.storages.push_back(std::move(storage));
    }
  }

  template<typename Func>
  void for_each_in_groups(size_t begin, size_t end, Func &f)
  {
    for (size_t group = begin; group < end; ++group) {
      if (group_sizes_[group].load(std::memory_order_relaxed) == 0) {
        continue;
      }
      const size_t first = group * kHeadsPerGroup;
      const size_t last = std::min(first + kHeadsPerGroup, buckets_.size());
      for (size_t i = first; i < last; ++i) {
        value_bucket_t::for_each(&buckets_[i], f);
      }
    }
  }

  size_t worker_width(WorkerPool &pool) const
  {
    return std::max<size_t>(1, buckets_.size() / pool.worker_count());
  }

  // Recycles storage whose heads are all nullptr and whose values have all
  // been destroyed (or, with kSkipDestructors, abandoned): the bucket array
  // can be reused as-is and the allocator's regions can be handed out again
  // from the start.
  static void recycle(Storage storage) noexcept
  {
    for (auto &group_size : storage.group_sizes) {
      group_size.store(0, std::memory_order_relaxed);
    }
    storage.value_allocator->reset_all_regions();
    storage.value_arena->reset_all_regions();
    release_storage(std::move(storage));
  }

  // Leaves every head nullptr, destroying values unless kSkipDestructors.
  static void dispose_heads(bucket_array_t &buckets) noexcept
  {
    if constexpr (kSkipsDestructors) {
      zero_heads(buckets);
    }
    else {
      clear_heads(buckets);
    }
  }

  static void clear_heads(bucket_array_t &buckets) noexcept
  {
    for (auto &bucket : buckets) {
      // exchange() rather than load(): the destructor recycles the array, so
      // every head must be nullptr afterwards.
      value_bucket_t::clear(
          bucket.exchange(nullptr, std::memory_order_acquire));
    }
  }

  // Nulls every head without following it; the storage pool's mutex publishes
  // the stores.
  static void zero_heads(bucket_array_t &buckets) noexcept
  {
    for (auto &bucket : buckets) {
      bucket.store(nullptr, std::memory_order_relaxed);
    }
  }

  bucket_array_t buckets_;
  // Entries under each kHeadsPerGroup heads, so that a scan can skip empty
  // stretches and size its jobs.
  group_sizes_t group_sizes_;
  std::unique_ptr<value_allocator_t> value_allocator_;
  std::unique_ptr<ValueArena> value_arena_;
  Hasher hasher_;
  bool cleared_ = false;
};

} // namespace hogd
