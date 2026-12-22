// db.h - the main interface to the database

#pragma once

#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <future>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string_view>
#include <thread>
#include <utility>

#include "hogd/base/io.h"
#include "hogd/base/os.h"
#include "hogd/base/span.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/metrics/metrics.h"
#include "hogd/ramdb/constants.h"
#include "hogd/ramdb/db_status.h"
#include "hogd/ramdb/disk_writer.h"
#include "hogd/ramdb/item_allocator.h"
#include "hogd/ramdb/loglet.h"
#include "hogd/ramdb/scalable_map.h"

namespace hogd {

// GetEachCallback is used by get_each(). Arguments are key, type, and value.
using GetEachCallback = std::function<void(std::span<const std::byte>, uint8_t,
                                           std::span<const std::byte>)>;

// Database provides the interface for using ramdb. Normally, you should only
// interact with this class.
class Database {
public:
  //
  // Factory methods: Use these to initialize a database.
  //

  // open opens a database at path.
  static DBStatus<std::unique_ptr<Database>>
  open(std::string_view path, size_t heap_size, int bucket_order = 0,
       size_t log_file_size_threshold = kDiskLogFileThreshold,
       SyncStatsMode sync_stats = SyncStatsMode::kDisabled);

  // open_lsn opens a database at path and loads only up to a specific LSN.
  // Cleanup keeps enough files for open_truncate to undo any of the newest
  // recovery_window commits.
  static DBStatus<std::unique_ptr<Database>>
  open_lsn(std::string_view path, uint64_t lsn, size_t heap_size,
           int bucket_order = 0,
           size_t log_file_size_threshold = kDiskLogFileThreshold,
           uint64_t recovery_window = 0);

  // open_truncate opens a database at path, loads it up to lsn, and deletes
  // every later commit from disk before it accepts writes. A later open()
  // recovers the database up to lsn and then the new commits. It fails, and
  // deletes no commit, if the files on disk cannot recover the database up to
  // lsn.
  static DBStatus<std::unique_ptr<Database>>
  open_truncate(std::string_view path, uint64_t lsn, size_t heap_size,
                int bucket_order = 0,
                size_t log_file_size_threshold = kDiskLogFileThreshold);

  // check checks the integrity of a database. It returns the highest valid LSN.
  static DBStatus<uint64_t> check(std::string_view path, size_t heap_size);

  Database(Directory dir, size_t heap_size, int lock_order, int bucket_order,
           int write_head_order)
    : dir_(std::move(dir)),
      loglet_allocator_(LogletAllocator::create(heap_size,
                                                available_parallelism(),
                                                [this] { notify_low_mem(); })),
      pool_(available_parallelism()),
      item_allocator_(*loglet_allocator_, pool_, &map_),
      disk_writer_(*loglet_allocator_, dir_, write_head_order,
                   [this] { notify_wal_grew(); }),
      map_(item_allocator_, disk_writer_, lock_order, bucket_order),
      bg_th_(
          [this](const std::stop_token &stoken) { background_worker(stoken); })
  {}
  ~Database() = default;

  // Disable move and copy.
  Database(Database &&db) = delete;
  Database &operator=(Database &&db) = delete;
  Database(const Database &db) = delete;
  Database &operator=(const Database &db) = delete;

  // get finds an item for a given key.
  //
  // Read-only: safe to call concurrently with put()/remove() and with sync().
  DBStatus<DBItem> get(std::span<const std::byte> key);

  // get_if_type finds an item of a specific type for a given key. If the type
  // does not match, it will return DBCode::kTypeMismatch.
  DBStatus<OwningSpan<const std::byte>>
  get_if_type(std::span<const std::byte> key, uint8_t type);

  // get_if_type finds an item of a specific type for a given key. If the
  // type or the size of val_out do not match exactly, it will return
  // DBCode::kTypeMismatch.
  DBStatus<void> get_if_type(std::span<const std::byte> key, uint8_t type,
                             std::span<std::byte> val_out);

  // get_size returns the size of the item (if it exists).
  DBStatus<size_t> get_size(std::span<const std::byte> key);

  // get_type returns the type of the item (if it exists).
  DBStatus<uint8_t> get_type(std::span<const std::byte> key);

  // item_fits reports whether an item with the given key and value lengths is
  // within the storage limits put() enforces (otherwise put() returns
  // DBCode::kTooBig). Lets callers pre-validate a write before it lands.
  static constexpr bool item_fits(size_t key_len, size_t value_len)
  {
    return ScalableMap::item_fits(key_len, value_len);
  }

  // put inserts an item.
  //
  // Concurrent put()/remove() calls are safe, but a put() must never overlap a
  // sync(): doing so is a data race / undefined behavior. See sync().
  DBStatus<void> put(std::span<const std::byte> key, uint8_t type,
                     std::span<const std::byte> val);

  // remove deletes an item. It is not considered an error if the item does not
  // exist.
  //
  // Same concurrency rules as put(): concurrent put()/remove() are safe, but a
  // remove() must never overlap a sync() (data race / undefined behavior). See
  // sync().
  DBStatus<void> remove(std::span<const std::byte> key);

  // get_each reads every item and provides its key, type, and value to a
  // callback.
  void get_each(GetEachCallback fn);

  // get_each_parallel reads every item and provides its key, type, and value to
  // a callback that runs in parallel on a worker pool.
  void get_each_parallel(GetEachCallback fn,
                         size_t width = kDefaultParallelRangeWidth,
                         WorkerPool &pool = WorkerPool::get_default_pool());

  // sync writes pending items to disk. Any calls to put() or remove() performed
  // before this call are guaranteed to be recoverable after a failure.
  // returns an lsn that can be passed to snapshot() to indicate which
  // items should be included in a snapshot.
  //
  // PRECONDITION: no put() or remove() may overlap a sync(); each must return
  // and happen-before this call. An overlapping write is a data race (sync()
  // moves the per-head write buffers it mutates), and it would be unclear which
  // sync() holds it. get(), get_if_type(), get_each(), ... are safe during
  // sync().
  //
  // Only one sync() may run at a time. It must not overlap sync_and_snapshot().
  //
  // Production code must use commit(). With only sync(), the log never shrinks.
  DBStatus<uint64_t> sync();

  // commit does a sync(), and also starts a full snapshot if one is due. It
  // does not wait for the snapshot. If the snapshot fails, a later commit()
  // tries again. The same rules as for sync() apply.
  DBStatus<uint64_t> commit();

  // write all of the state changes that happened after begin_lsn.
  // begin_lsn must be 0 (full snapshot) or an end_lsn returned by a prior
  // call to sync_and_snapshot() on this Database instance (or loaded from
  // disk during recovery). Using an LSN from sync() that exceeds the
  // snapshot coverage will be rejected to prevent unrecoverable gaps.
  //
  // Same precondition as sync(): no put() or remove() may overlap this call.
  // At most one snapshot may run at a time; admission is atomic, so when
  // calls race, one proceeds (and alone bears sync()'s precondition) and
  // the rest return DBCode::kBusy without syncing. The snapshot runs on a
  // thread owned by this Database; destroying the Database awaits it.
  DBStatus<std::pair<uint64_t, std::future<DBStatus<void>>>>
  sync_and_snapshot(uint64_t begin_lsn);

  // set_active indicates to the database that it is in a state of activity (if
  // yes is true) or inactivity (if yes is false).  When inactive, items should
  // not be accessed (e.g., get(), put(), etc.); this allows the database to
  // run background activities that could disrupt performance and may not be
  // thread safe.
  void set_active(bool yes);

  void register_metrics();
  void record_metrics();

  // disk_bytes_written returns the total bytes written to WAL log files since
  // the last database recovery.
  size_t disk_bytes_written() const { return disk_writer_.get_bytes_out(); }

  // Returns the last successful sync's timing and byte counts if collection
  // was enabled when opening the database.
  std::optional<SyncStats> last_sync_stats()
  {
    return disk_writer_.last_sync_stats();
  }

  // snapshot_bytes_written returns the total bytes written to snapshot files
  // since the last database recovery.
  size_t snapshot_bytes_written() const
  {
    return metrics_.snap_bytes_out_.load(std::memory_order_relaxed);
  }

  // estimate_heap_size returns the heap size needed to store n items,
  // including overheads for compacting and buffering to disk.
  //
  // This is especially useful for benchmarks and test cases, where OOM should
  // be avoided.
  static size_t estimate_heap_size(size_t n, size_t key_size,
                                   size_t value_size);

  // estimate_heap_size returns the heap size needed to store a heap of size
  // bytes, rounding up to include overheads for compacting and buffering to
  // disk. This is important because these costs vary with the number of cores.
  //
  // This is especially useful for benchmarks and test cases, where OOM should
  // be avoided.
  static size_t estimate_heap_size(size_t bytes);

private:
  friend class DatabaseTest;

  // snapshot_recommended returns true when the WAL beyond snapshot coverage
  // has grown enough that a full snapshot would let cleanup reclaim it, and
  // false while a snapshot is in flight. The threshold scales with the live
  // set, estimated by the last completed snapshot's size: one snapshot per
  // live-set's-worth of WAL bounds snapshot write amplification at ~2x and
  // recovery reads at ~2x the live set. A floor of kDiskLogCleanupRatio WAL
  // files keeps small databases from snapshotting continually. It also
  // returns false until the newest snapshot is older than the recovery window,
  // which limits how many snapshots are on disk.
  bool snapshot_recommended() const;

  // the directory that stores this database.
  Directory dir_;

  // protects cv_, active_, run_expand_, run_compact_, run_disk_cleanup_, and
  // recover_from_lsn_.
  std::mutex lock_;
  std::condition_variable_any cv_;
  bool active_{true};
  bool run_expand_{false};
  bool run_compact_{false};
  bool run_disk_cleanup_{false};
  // cleanup keeps the files needed to recover to this LSN or any later one.
  uint64_t recover_from_lsn_{0};

  // the modules of the database. Each has a shared lifetime with this object.
  std::unique_ptr<LogletAllocator> loglet_allocator_;
  WorkerPool pool_;
  ItemAllocator item_allocator_;
  DiskWriter disk_writer_;
  ScalableMap map_;

  // These members precede bg_th_ so they are constructed before it starts
  // and outlive it at destruction (it joins first). metrics_registered_ is
  // published after every handle is assigned.
  struct DbMetrics {
    std::atomic<size_t> snap_bytes_out_;
    Metrics::Gauge snap_bytes_out_metric;
    Metrics::Gauge uncovered_wal_bytes;
    Metrics::Gauge last_snapshot_bytes;
    Metrics::Gauge snapshot_in_progress;
    Metrics::Histogram snapshot_duration_seconds;
    Metrics::Gauge loglet_region_bytes;
    Metrics::Gauge loglet_memory_items;
    Metrics::Gauge loglet_disk_buffering;
    Metrics::Gauge loglet_free;
    Metrics::Gauge log_queued_bytes;
  };
  DbMetrics metrics_{};
  std::atomic<bool> metrics_registered_{false};

  // True while a snapshot is admitted or in flight: the map's mutation
  // callback is a single slot. sync_and_snapshot() claims it with an atomic
  // exchange, so racing calls admit exactly one. The snapshot thread (or an
  // admitted call that bails out early) clears it with release ordering
  // before publishing its result, so a caller that claims it (acquire) also
  // observes the thread's max_snapshot_end_lsn_ update.
  std::atomic<bool> snapshot_running_{false};

  // Only the thread that calls sync() uses the next three members.
  //
  // How many of the newest commits open_truncate must be able to undo.
  uint64_t recovery_window_{0};
  // The LSN that the next commit will get.
  uint64_t next_lsn_{0};
  // True until sync() requests the cleanup that can delete the snapshot before
  // the newest one.
  bool window_cleanup_pending_{true};

  // WAL bytes already on disk when the database was opened. Counted as
  // uncovered until a snapshot completes; cleanup may not yet have removed
  // files an earlier snapshot covers, so this can overcount, which only
  // makes the first snapshot happen sooner.
  size_t wal_bytes_at_open_{0};

  // Total WAL bytes (wal_bytes_at_open_ plus disk_bytes_written()) that
  // snapshot coverage extends over, sampled at the covering snapshot's
  // sync() point and published on its completion. Written by the snapshot
  // thread; ordered by snapshot_running_.
  std::atomic<size_t> covered_wal_bytes_{0};

  // On-disk size of the last completed snapshot; estimates the live set for
  // snapshot_recommended(). Written by the snapshot thread; ordered by
  // snapshot_running_.
  std::atomic<size_t> last_snapshot_bytes_{0};

  // runs background_worker().
  std::jthread bg_th_;

  // The highest end_lsn_exclusive of any snapshot loaded during recovery or
  // created by sync_and_snapshot(). Used to validate begin_lsn in
  // sync_and_snapshot(): begin_lsn must be 0 or <= this value to avoid
  // creating snapshot gaps that recovery cannot bridge.
  uint64_t max_snapshot_end_lsn_{0};

  // called when memory is low.
  void notify_low_mem();

  // called when a new wal file is created; may trigger snapshots/cleanup.
  void notify_wal_grew();

  // background_worker performs periodic background work.
  void background_worker(const std::stop_token &stoken);

  // write_snapshot writes every item with lsn in [begin_lsn, end_lsn) to a
  // durable snapshot file at path. Runs on snapshot_thread_. Counts
  // setup_latch down once the map's mutation callback is registered, after
  // which the caller may resume writes; the latch must not be touched later.
  // On success, records that coverage now extends over wal_bytes_at_sync
  // WAL bytes (the total at the sync() that began this snapshot).
  DBStatus<void> write_snapshot(const std::string &path, uint64_t begin_lsn,
                                uint64_t end_lsn, size_t wal_bytes_at_sync,
                                std::latch &setup_latch);

  // open_internal loads the database up to lsn, or to its end if lsn is
  // empty. With truncate it then deletes the commits after lsn from disk.
  static DBStatus<std::unique_ptr<Database>>
  open_internal(std::string_view path, std::optional<uint64_t> lsn,
                bool truncate, size_t heap_size, int bucket_order,
                size_t log_file_size_threshold, SyncStatsMode sync_stats,
                uint64_t recovery_window = 0);

  // The in-flight snapshot thread, if any. Assigning a new thread joins the
  // previous, already-finished one. Declared last so destruction joins it
  // (awaiting an in-flight snapshot) before the modules it uses are torn
  // down.
  std::jthread snapshot_thread_;
};

inline DBStatus<std::unique_ptr<Database>>
Database::open(std::string_view path, size_t heap_size, int bucket_order,
               size_t log_file_size_threshold, SyncStatsMode sync_stats)
{
  return open_internal(path, std::nullopt, /*truncate=*/false, heap_size,
                       bucket_order, log_file_size_threshold, sync_stats);
}

inline DBStatus<std::unique_ptr<Database>>
Database::open_lsn(std::string_view path, uint64_t lsn, size_t heap_size,
                   int bucket_order, size_t log_file_size_threshold,
                   uint64_t recovery_window)
{
  return open_internal(path, {lsn}, /*truncate=*/false, heap_size, bucket_order,
                       log_file_size_threshold, SyncStatsMode::kDisabled,
                       recovery_window);
}

inline DBStatus<std::unique_ptr<Database>>
Database::open_truncate(std::string_view path, uint64_t lsn, size_t heap_size,
                        int bucket_order, size_t log_file_size_threshold)
{
  return open_internal(path, {lsn}, /*truncate=*/true, heap_size, bucket_order,
                       log_file_size_threshold, SyncStatsMode::kDisabled);
}

inline DBStatus<DBItem>
Database::get(std::span<const std::byte> key)
{
  assert(active_);
  return map_.get(key);
}

inline DBStatus<OwningSpan<const std::byte>>
Database::get_if_type(std::span<const std::byte> key, uint8_t type)
{
  assert(active_);
  return map_.get_if_type(key, type);
}

inline DBStatus<void>
Database::get_if_type(std::span<const std::byte> key, uint8_t type,
                      std::span<std::byte> val_out)
{
  assert(active_);
  return map_.get_if_type(key, type, val_out);
}

inline DBStatus<size_t>
Database::get_size(std::span<const std::byte> key)
{
  assert(active_);
  return map_.get_size(key);
}

inline DBStatus<uint8_t>
Database::get_type(std::span<const std::byte> key)
{
  assert(active_);
  return map_.get_type(key);
}

inline DBStatus<void>
Database::put(std::span<const std::byte> key, uint8_t type,
              std::span<const std::byte> val)
{
  assert(active_);
  return map_.put(key, type, val);
}

inline DBStatus<void>
Database::remove(std::span<const std::byte> key)
{
  assert(active_);
  return map_.remove(key);
}

inline void
Database::get_each(GetEachCallback fn)
{
  assert(active_);
  map_.for_each([&fn](ItemHeader *hdr) {
    fn(hdr->get_key(), hdr->type, hdr->get_value());
  });
}

inline void
Database::get_each_parallel(GetEachCallback fn, size_t width, WorkerPool &pool)
{
  assert(active_);
  map_.for_each_parallel(
      [&fn](ItemHeader *hdr) {
        fn(hdr->get_key(), hdr->type, hdr->get_value());
      },
      width, pool);
}

} // namespace hogd
