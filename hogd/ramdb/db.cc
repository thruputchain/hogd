#include "hogd/ramdb/db.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono> // NOLINT(misc-include-cleaner)
#include <format>
#include <future>
#include <latch>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "hogd/base/bits.h"
#include "hogd/base/cleanup.h"
#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/os.h"
#include "hogd/base/perthread.h"
#include "hogd/base/status.h"
#include "hogd/base/string.h"
#include "hogd/base/time.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/metrics/metrics.h"
#include "hogd/metrics/shared.h"
#include "hogd/ramdb/constants.h"
#include "hogd/ramdb/db_status.h"
#include "hogd/ramdb/disk_reader.h"
#include "hogd/ramdb/disk_writer.h"
#include "hogd/ramdb/loglet.h"

namespace hogd {

namespace {

// Snapshot of a large ramdb can stall for multiple seconds. The top bucket
// is 120 s; anything longer lands in +Inf.
constexpr std::array<double, 12> kSnapshotDurationBounds = {0.01, 0.05, 0.1,
                                                            0.25, 0.5,  1,
                                                            2,    5,    10,
                                                            30,   60,   120};

constexpr size_t
active_cores(const WorkerPool &pool)
{
  return std::max(pool.worker_count() / kActiveBGCoreFraction, 1UL);
}

DBStatus<std::unique_ptr<Database>>
create_db(std::string_view path, size_t heap_size, int bucket_order)
{
  // NOTE: all variables with the _order suffix means they are log2(n).

  // the heap size must be in increments of loglet size.
  heap_size = align_up(heap_size, kLogletRegionSize);

  // calculate the number of locks based on the available cores.
  int lock_order = scalable_shard_order(kBaseLockOrder);

  // the starting bucket order must be at least as large as the lock order.
  bucket_order = std::max(lock_order, bucket_order);

  // calculate the number of write heads based on the available cores.
  int write_head_order = scalable_shard_order(kBaseWriteHeadOrder);

  // print configuration for debugging.
  debug("opening DB at '{}':", path);
  debug("...heap_size {}, cores {}", print_iec_bytes(heap_size),
        available_parallelism());
  debug("...locks {}, buckets {}, write_heads {}", (1UL << lock_order),
        (1UL << bucket_order), (1ULL << write_head_order));

  // open the database directory.
  ErrnoStatus<Directory> dir = Directory::open(path);
  if (!dir) {
    error("couldn't create directory: {}", dir.error());
    return to_db_error(dir.error());
  }

  // create the database.
  return std::make_unique<Database>(*dir, heap_size, lock_order, bucket_order,
                                    write_head_order);
}

} // namespace

DBStatus<uint64_t>
Database::check(std::string_view path, size_t heap_size)
{
  DBStatus<std::unique_ptr<Database>> ret = create_db(path, heap_size, 0);
  if (!ret)
    return ret.error();
  std::unique_ptr<Database> db = std::move(ret.value());

  // Check the integrity of the database.
  DiskReader r(*db->loglet_allocator_, db->map_);
  DBStatus<uint64_t> valid_lsn = r.verify(db->dir_);
  if (!valid_lsn) {
    error("failed to check database: {}", valid_lsn.error());
    return valid_lsn.error();
  }
  return *valid_lsn;
}

void
Database::set_active(bool yes)
{
  // update active state and notify bg worker.
  {
    std::scoped_lock g(lock_);
    active_ = yes;
    if (!active_) {
      run_expand_ = true;
      cv_.notify_one();
    }
  }

  // set the worker pool limit.
  size_t cores = yes ? active_cores(pool_) : pool_.worker_count();
  pool_.adjust_workers(cores);
}

void
Database::register_metrics()
{
  Metrics &registry = Metrics::instance();
  constexpr Metrics::ComponentName kComponent = Metrics::ComponentName::kDb;
  metrics_.snap_bytes_out_metric = registry.gauge(
      kComponent, "ramdb_snap_bytes_out",
      "Number of bytes written to all snapshot files since the last database "
      "recovery.");
  metrics_.uncovered_wal_bytes =
      registry.gauge(kComponent, "ramdb_uncovered_wal_bytes",
                     "WAL bytes not yet covered by a completed snapshot.");
  metrics_.last_snapshot_bytes =
      registry.gauge(kComponent, "ramdb_last_snapshot_bytes",
                     "On-disk size in bytes of the last completed snapshot.");
  metrics_.snapshot_in_progress =
      registry.gauge(kComponent, "ramdb_snapshot_in_progress",
                     "1 while a snapshot is admitted or running, otherwise 0.");
  metrics_.snapshot_duration_seconds = registry.histogram(
      kComponent, "ramdb_snapshot_duration_seconds",
      "Seconds from snapshot start through durable rename, including failed "
      "attempts.",
      {kSnapshotDurationBounds.begin(), kSnapshotDurationBounds.end()});
  metrics_.loglet_region_bytes =
      registry.gauge(kComponent, "ramdb_loglet_region_bytes",
                     "Bytes in the loglet mapping.");
  metrics_.loglet_memory_items =
      registry.gauge(kComponent, "ramdb_loglet_memory_items",
                     "Loglets holding in-memory items.");
  metrics_.loglet_disk_buffering =
      registry.gauge(kComponent, "ramdb_loglet_disk_buffering",
                     "Loglets buffering writes to disk.");
  metrics_.loglet_free = registry.gauge(kComponent, "ramdb_loglet_free",
                                        "Loglets on the free list.");
  metrics_.log_queued_bytes =
      registry.gauge(kComponent, "ramdb_log_queued_bytes",
                     "Bytes handed to the log writer and not yet written.");
  disk_writer_.register_metrics();
  register_resident_bytes(kComponent);
  registry.mark_done_with_init(kComponent);
  metrics_registered_.store(true, std::memory_order_release);

  record_metrics();
}

void
Database::record_metrics()
{
  if (!metrics_registered_.load(std::memory_order_acquire)) {
    return;
  }
  metrics_.snap_bytes_out_metric.record(
      metrics_.snap_bytes_out_.load(std::memory_order_relaxed));
  disk_writer_.record_metrics();

  const size_t total = wal_bytes_at_open_ + disk_writer_.get_bytes_out();
  const size_t covered = covered_wal_bytes_.load(std::memory_order_relaxed);
  const size_t uncovered = total >= covered ? total - covered : 0;
  metrics_.uncovered_wal_bytes.record(saturating_gauge_value(uncovered));
  metrics_.last_snapshot_bytes.record(saturating_gauge_value(
      last_snapshot_bytes_.load(std::memory_order_relaxed)));
  metrics_.snapshot_in_progress.record(
      snapshot_running_.load(std::memory_order_acquire) ? 1 : 0);

  const LogletUsageStats loglets = loglet_allocator_->usage_stats();
  metrics_.loglet_region_bytes.record(
      saturating_gauge_value(loglets.region_bytes));
  metrics_.loglet_memory_items.record(
      saturating_gauge_value(loglets.memory_items));
  metrics_.loglet_disk_buffering.record(
      saturating_gauge_value(loglets.disk_buffering));
  metrics_.loglet_free.record(saturating_gauge_value(loglets.free));
  metrics_.log_queued_bytes.record(
      saturating_gauge_value(disk_writer_.bytes_buffered()));
}

void
Database::notify_low_mem()
{
  std::scoped_lock g(lock_);
  run_compact_ = true;
  cv_.notify_one();
}

void
Database::notify_wal_grew()
{
  std::scoped_lock g(lock_);
  run_disk_cleanup_ = true;
  cv_.notify_one();
}

void
Database::background_worker(const std::stop_token &stoken)
{
  // NOTE: This thread is needed to synchronize compaction and expansion.
  // prepare_expand() cannot be called while compaction is active.

  while (true) {
    bool expand = false;
    bool compact, disk_cleanup;
    {
      // wait for change in status or timeout.
      std::scoped_lock g(lock_);
      using namespace std::chrono_literals;
      // NOLINTNEXTLINE(misc-include-cleaner)
      cv_.wait_for(lock_, stoken, 1s,
                   [this] { return run_expand_ || run_compact_; });
      if (stoken.stop_requested())
        break;

      compact = std::exchange(run_compact_, false);
      run_expand_ = false;

      // check if the buckets need to be expanded.
      if (!active_ && map_.prepare_expand())
        expand = true;

      disk_cleanup = std::exchange(run_disk_cleanup_, false);
    }

    // run item compactor if needed.
    if (compact) {
      size_t freed_bytes = item_allocator_.compact(kMinCompactUtilization);
      if (freed_bytes == 0) {
        // compact all loglets if threshold didn't work.
        warn("still out of memory; compacting all loglets (no threshold)");
        freed_bytes = item_allocator_.compact(1.0F);
      }
      bool not_oom = freed_bytes > 0 || disk_writer_.bytes_buffered() > 0;
      loglet_allocator_->low_mem_done(not_oom);
    }

    // run bucket expansion if needed.
    if (expand)
      map_.do_expand();

    // return idle memory to the OS.
    loglet_allocator_->reclaim_idle_memory();

    // print_stats() repeats the metrics as debug log lines; release builds
    // compile them out, so skip the work of gathering them.
    if constexpr (should_log(LogLevel::kDebug)) {
      if (!compact && !expand) {
        loglet_allocator_->print_stats();
        disk_writer_.print_stats();
      }
    }

    if (disk_cleanup) {
      debug("checking to see if disk cleanup is needed");

      // determine how much wal data there is, see if it's "too much".
      size_t log_bytes = DiskReader::log_bytes(dir_);
      bool needed = log_bytes >= (kDiskLogCleanupRatio *
                                  disk_writer_.get_file_size_threshold());
      info("disk logs occupy {}; cleanup {}needed",
           print_iec_bytes(log_bytes, true), needed ? "" : "not ");

      if (needed)
        DiskReader::cleanup(dir_);
    }

    record_metrics();
  }
}

size_t
Database::estimate_heap_size(size_t n, size_t key_size, size_t value_size)
{
  // calculate size per item.
  size_t item_size = sizeof(ItemHeader) + key_size + value_size;
  assert(item_size < kBigItemThreshold);
  item_size = align_up(item_size, alignof(ItemHeader));

  // determine how much heap is needed to store the items, including
  // fragmentation at the end of each loglet.
  size_t heap_size = align_up(n * item_size, kLogletRegionSize);
  heap_size += ((heap_size / kLogletRegionSize) + 1) * kBigItemThreshold;
  heap_size = align_up(heap_size, kLogletRegionSize);

  // round up to include per-thread and disk buffering overheads.
  return estimate_heap_size(heap_size);
}

size_t
Database::estimate_heap_size(size_t bytes)
{
  size_t heap_size = align_up(bytes, kLogletRegionSize);

  // need two loglets per compactor thread and one loglet per worker thread.
  heap_size += available_parallelism() * kLogletRegionSize * 3;

  // add disk buffering overhead.
  heap_size +=
      (1UL << scalable_shard_order(kBaseWriteHeadOrder)) * kLogletRegionSize;

  return heap_size;
}

DBStatus<std::pair<uint64_t, std::future<DBStatus<void>>>>
Database::sync_and_snapshot(uint64_t begin_lsn)
{
  // The map's mutation callback is a single slot, so at most one snapshot
  // may run at a time. The exchange claims the slot atomically: when calls
  // race, exactly one proceeds and the rest return kBusy without reaching
  // sync(). The acquire pairs with the release in the snapshot thread,
  // ordering its max_snapshot_end_lsn_ update before the begin_lsn check
  // below; every bail-out until the thread is spawned must release the
  // claim.
  if (snapshot_running_.exchange(true, std::memory_order_acq_rel)) {
    warn("rejecting snapshot from lsn {}: a snapshot is already in flight",
         begin_lsn);
    return DBError{DBCode::kBusy};
  }

  DBStatus<uint64_t> ret = sync();
  if (!ret) [[unlikely]] {
    snapshot_running_.store(false, std::memory_order_release);
    return ret.error();
  }

  notify_wal_grew();

  uint64_t end_lsn = *ret;
  std::string path = std::format(kSnapshotFileFormat, begin_lsn, end_lsn);
  info("begin snapshot from lsn {} -> lsn {} to {}", begin_lsn, end_lsn, path);

  if (begin_lsn > end_lsn) {
    warn("bad snapshot begin and end lsns {} to {}", begin_lsn, end_lsn);
    snapshot_running_.store(false, std::memory_order_release);
    return DBError{DBCode::kTooBig};
  }

  // Reject incremental snapshots that would create a gap in snapshot coverage.
  // Recovery processes snapshots before WAL files, so a gap between the prior
  // snapshot's end_lsn and this snapshot's begin_lsn would cause recovery to
  // stop at the gap, losing all data after it.
  if (begin_lsn != 0 && begin_lsn > max_snapshot_end_lsn_) {
    error("snapshot begin_lsn {} exceeds max snapshot coverage {}; "
          "this would create an unrecoverable gap",
          begin_lsn, max_snapshot_end_lsn_);
    snapshot_running_.store(false, std::memory_order_release);
    return DBError{DBCode::kTooBig};
  }

  // Everything written so far is durable after the sync() above, so a
  // completed snapshot extends coverage over exactly this many WAL bytes.
  size_t wal_bytes_at_sync = wal_bytes_at_open_ + disk_writer_.get_bytes_out();

  std::latch setup_latch{1};
  auto promise = std::promise<DBStatus<void>>();
  std::future<DBStatus<void>> future = promise.get_future();

  // Assignment joins the previous snapshot thread; it has already finished
  // (it released the snapshot_running_ claim we now hold), so the join is
  // immediate.
  snapshot_thread_ = std::jthread([this, path = std::move(path), begin_lsn,
                                   end_lsn, wal_bytes_at_sync, &setup_latch,
                                   promise = std::move(promise)]() mutable {
    DBStatus<void> result = write_snapshot(path, begin_lsn, end_lsn,
                                           wal_bytes_at_sync, setup_latch);
    if (result) {
      snapshot_failures_.store(0, std::memory_order_relaxed);
    }
    else {
      failed_snapshot_wal_bytes_.store(wal_bytes_at_open_ +
                                           disk_writer_.get_bytes_out(),
                                       std::memory_order_relaxed);
      snapshot_failures_.fetch_add(1, std::memory_order_relaxed);
    }
    // Clear the flag before publishing the result: a caller that waits
    // on the future may start the next snapshot immediately.
    snapshot_running_.store(false, std::memory_order_release);
    promise.set_value(std::move(result));
  });

  // wait for snapshotter thread to get writer initialized and map informed of
  // snapshot; after that the user can resume db operations.
  setup_latch.wait();

  return std::make_pair(end_lsn, std::move(future));
}

bool
Database::snapshot_recommended() const
{
  if (snapshot_running_.load(std::memory_order_acquire))
    return false;

  size_t total = wal_bytes_at_open_ + disk_writer_.get_bytes_out();
  size_t uncovered = total - covered_wal_bytes_.load(std::memory_order_relaxed);
  size_t threshold =
      std::max(kDiskLogCleanupRatio * disk_writer_.get_file_size_threshold(),
               last_snapshot_bytes_.load(std::memory_order_relaxed));
  if (uncovered < threshold)
    return false;

  // After n failures in a row, wait for 2^(n-1) WAL files' worth of new WAL,
  // up to threshold.
  size_t failures = snapshot_failures_.load(std::memory_order_relaxed);
  if (failures == 0)
    return true;
  size_t since_failure =
      total - failed_snapshot_wal_bytes_.load(std::memory_order_relaxed);
  size_t shift = std::min<size_t>(failures - 1, 63);
  return since_failure >= threshold ||
         (since_failure >> shift) >= disk_writer_.get_file_size_threshold();
}

DBStatus<void>
Database::write_snapshot(const std::string &path, uint64_t begin_lsn,
                         uint64_t end_lsn, size_t wal_bytes_at_sync,
                         std::latch &setup_latch)
{
  debug("snapshot starting in background");
  // Records on every return, including the failure paths below. A null handle
  // means register_metrics() has not run; tests snapshot without it.
  struct SnapshotDuration {
    std::atomic<bool> &ready;
    Metrics::Histogram &histogram;
    ElapsedTimer timer;
    ~SnapshotDuration()
    {
      if (ready.load(std::memory_order_acquire) && histogram) {
        histogram.record(timer.elapsed());
      }
    }
  } snapshot_duration{.ready = metrics_registered_,
                      .histogram = metrics_.snapshot_duration_seconds};
  ElapsedTimer timer{};

  struct Stats {
    size_t items;
    size_t bytes;

    Stats &operator+=(const Stats &stats)
    {
      items += stats.items;
      bytes += stats.bytes;
      return *this;
    }
  };

  PerThread<Stats> perthread_stats{};

  constexpr bool kChunkedSnapshot = false;
  constexpr size_t kMaxFileSize = kChunkedSnapshot
                                      ? kDiskLogFileThreshold
                                      : std::numeric_limits<size_t>::max();

  // only allocate one head for this writer since snapshotting is
  // single-threaded anyway.
  std::string tmp_path =
      std::format("{}{}{}", kSnapshotTmpPrefix, path, kSnapshotTmpSuffix);
  // Declared before snap_writer so it runs after the writer has closed the
  // file.
  Defer remove_tmp{[this, &tmp_path] {
    if (ErrnoStatus<void> r = dir_.unlink(tmp_path); !r && r.error() != ENOENT)
      warn("failed to remove failed snapshot's {}", tmp_path);
  }};
  DiskWriter snap_writer{*loglet_allocator_, dir_, 0};
  // start snap writer bg thread; this also configures writer so that
  // sync() at end of snapshotting writes a commit record for end_lsn - 1.
  snap_writer.init(end_lsn - 1, tmp_path, kMaxFileSize);

  // Atomic: the mutation callback runs on concurrent put()/remove() threads.
  std::atomic<bool> copy_failed{false};

  auto add_item_to_snapshot = [&snap_writer, &begin_lsn, &end_lsn, &copy_failed,
                               &stats = perthread_stats](ItemHeader *item) {
    if (item->lsn < begin_lsn || item->lsn >= end_lsn)
      return;

    constexpr size_t kHash = 0; // irrelevant; there is only one head
    ScopedDiskWrite record = snap_writer.write_record(kHash);
    // add item to snapshot file using the lsn indicated by item->lsn.
    DBStatus<uint64_t> ret = record.modify(item, true);
    if (!ret) [[unlikely]] {
      copy_failed.store(true, std::memory_order_release);
      return;
    }
    // ret LSN ignored; it is meaningless outside of redo log.

    record.reset();

    stats->items++;
    stats->bytes += item->total_bytes();
  };

  // tell map that a snapshot is ongoing.
  // if put()/remove() runs into an item that is about to be
  // overwritten that should be part of the snapshot, it triggers
  // this callback to stuff a copy of the item in the snapshot's
  // disk-bound loglets.
  map_.register_mutation_cb(add_item_to_snapshot);

  // disk writer and map are now set up, so unblock sync_and_snapshot()
  // so it can return to the user and they can resume db operations,
  // while the snapshot runs in the background.
  // after line below setup_latch access is undefined behavior.
  setup_latch.count_down();

  map_.for_each(add_item_to_snapshot);

  // snapshot is done, so we don't care about future put()/remove ops.
  map_.register_mutation_cb(nullptr);

  // A failed pre-mutation copy leaves the snapshot missing a committed row;
  // abort before publishing rather than advertise an incomplete snapshot.
  // Live data is safe -- still in the WAL (#2198).
  if (copy_failed.load(std::memory_order_acquire)) [[unlikely]] {
    warn("snapshot aborted: a pre-mutation item copy failed (out of memory)");
    return DBError(DBCode::kNoMemory);
  }

  Stats stats{};
  {
    std::unique_lock ul = perthread_stats.lock_threads();
    perthread_stats.for_each(ul, [&stats](Stats &s) { stats += s; });
  }

  double seconds = timer.elapsed();
  info("snapshot took {:.3f} s (not including disk sync)", seconds);
  info("...total items snapshot {}", stats.items);
  info("...total bytes snapshot {}", print_iec_bytes(stats.bytes, true));
  info("...snapshot rate {}/s", print_iec_rate(stats.bytes, seconds, true));

  ElapsedTimer snap_sync_timer{};

  DBStatus<uint64_t> ret = snap_writer.sync();
  if (!ret) [[unlikely]] {
    warn("snapshot sync failed");
    return ret.error();
  }

  // atomically rename snapshot files to prevent recovery from trying to
  // recover partially written snapshots.
  ErrnoStatus<void> r = dir_.rename(tmp_path, path);
  if (!r) {
    warn("snapshot atomic rename from {} to {} failed", tmp_path, path);
    return to_db_error(r.error());
  }
  remove_tmp.release();
  // sync the dir to avoid losing the updated dentry (thanks abelay!).
  DBStatus<void> dirsync_ret = dir_.sync().transform_error(to_db_error);
  if (!dirsync_ret) {
    return dirsync_ret.error();
  }

  size_t bytes_out = snap_writer.get_bytes_out();
  seconds = timer.elapsed();
  info("snapshot wrote {} to storage took {:.3f} s, {}/s",
       print_iec_bytes(bytes_out, true), snap_sync_timer.elapsed(),
       print_iec_rate(bytes_out, seconds, true));
  metrics_.snap_bytes_out_.fetch_add(bytes_out, std::memory_order_relaxed);

  // completing a snapshot may make some files redundant, so trigger cleanup.
  notify_wal_grew();

  // Update snapshot coverage only after the snapshot is fully durable.
  // The caller must check the future before using end_lsn as begin_lsn
  // for a subsequent incremental snapshot.
  max_snapshot_end_lsn_ = std::max(max_snapshot_end_lsn_, end_lsn);
  covered_wal_bytes_.store(wal_bytes_at_sync, std::memory_order_relaxed);
  last_snapshot_bytes_.store(bytes_out, std::memory_order_relaxed);

  return {};
}

DBStatus<std::unique_ptr<Database>>
Database::open_internal(std::string_view path, std::optional<uint64_t> lsn,
                        bool truncate, size_t heap_size, int bucket_order,
                        size_t log_file_size_threshold,
                        SyncStatsMode sync_stats)
{
  CHECK(!truncate || lsn.has_value());
  DBStatus<std::unique_ptr<Database>> ret =
      create_db(path, heap_size, bucket_order);
  if (!ret)
    return ret.error();
  std::unique_ptr<Database> db = std::move(ret.value());
  db->pool_.adjust_workers(active_cores(db->pool_));

  DiskReader r(*db->loglet_allocator_, db->map_);
  // load up to a specific LSN or everything if no lsn limit given.
  uint64_t snap_end = 0;
  DBStatus<uint64_t> load_ret = r.load(db->dir_, lsn, &snap_end);
  if (!load_ret) {
    error("failed to load database: {}", load_ret.error());
    return load_ret.error();
  }

  if (lsn && *load_ret != *lsn) {
    error("failed to recover up through specified lsn");
    return DBError{DBCode::kCorruption};
  }

  // Without this, the next open() would replay the commits after lsn and then
  // skip the new commits that reuse their LSNs. It must run before the disk
  // writer creates its first log file. *load_ret equals *lsn here.
  if (truncate) {
    if (DBStatus<void> ret = DiskReader::discard_from(db->dir_, *load_ret);
        !ret) {
      error("failed to delete commits at or after LSN {}: {}", *load_ret,
            ret.error());
      return ret.error();
    }
  }

  if (*load_ret == 0) {
    info("no existing database found; creating a new database.");
  }
  else {
    info("loaded up to LSN {}, {} items", *load_ret, db->map_.size());
  }
  // Remove temp files left by snapshots that failed or were interrupted.
  ErrnoStatus<std::vector<std::string>> files = db->dir_.list();
  if (!files)
    return to_db_error(files.error());
  for (const std::string &f : *files) {
    if (!f.starts_with(kSnapshotTmpPrefix) || !f.ends_with(kSnapshotTmpSuffix))
      continue;
    if (ErrnoStatus<void> removed = db->dir_.unlink(f); !removed)
      warn("failed to remove leftover snapshot temp file {}", f);
  }

  db->disk_writer_.init(*load_ret, "{}.log", log_file_size_threshold,
                        sync_stats);
  db->max_snapshot_end_lsn_ = snap_end;
  db->wal_bytes_at_open_ = DiskReader::log_bytes(db->dir_);
  return db;
}

} // namespace hogd
