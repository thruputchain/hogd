#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <format>
#include <future>
#include <latch>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "hogd/base/bits.h"
#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/random_bytes.h"
#include "hogd/base/span.h"
#include "hogd/base/status.h"
#include "hogd/base/time.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/crypto/crypto.h"
#include "hogd/init.h"
#include "hogd/metrics/metrics.h"
#include "hogd/ramdb/constants.h"
#include "hogd/ramdb/db.h"
#include "hogd/ramdb/db_status.h"
#include "hogd/ramdb/disk_reader.h"
#include "hogd/ramdb/disk_writer.h"
#include "hogd/ramdb/item_allocator.h"
#include "hogd/ramdb/loglet.h"
#include "hogd/ramdb/scalable_map.h"
#include "x23/tests/death_test.h"

namespace hogd {

namespace {

// the number of buckets in log2(n)
constexpr int kBucketOrder = 7; // 128 buckets
// the size of each key to be inserted
constexpr size_t kKeySize = 256;
// the size of each value to be inserted
constexpr size_t kValueSize = 64;
// the maximum size value that can be inserted.
constexpr size_t kMaxValueSize =
    kBigItemThreshold - sizeof(ItemHeader) - kKeySize;
// the number of items to insert
constexpr size_t kInsertions = 32'768;
// the number of times to force a compaction
constexpr int kCompactionIterations = 8;

constexpr std::string
to_string(std::span<const std::byte> bytes)
{
  return std::string(reinterpret_cast<const char *>(bytes.data()),
                     bytes.size());
}

// A few compaction threads is plenty to race recovery; using the full machine
// would add pool-coordination overhead without improving coverage.
constexpr size_t kCompactionThreads = 4;

// MapStack mirrors Database's module wiring (loglet allocator, worker pool,
// item allocator, disk writer, map) so the ScalableMap recovery-vs-compaction
// tests below can drive recovery-style map mutations against
// ItemAllocator::compact() directly, with explicit small mutex/bucket orders.
// Member declaration order matches the init order the circular
// item_allocator<->map references require.
struct MapStack {
  Directory dir;
  std::unique_ptr<LogletAllocator> la;
  WorkerPool pool;
  ItemAllocator ia;
  DiskWriter dw;
  ScalableMap map;

  // compaction_threads sizes both the worker pool and the loglet reserve, as
  // Database does with available_parallelism().
  MapStack(Directory d, size_t heap, int mutex_order, int bucket_order,
           size_t compaction_threads = kCompactionThreads)
    : dir(std::move(d)),
      la(LogletAllocator::create(heap, compaction_threads, [] {})),
      pool(static_cast<int>(compaction_threads)), ia(*la, pool, &map),
      dw(*la, dir, 0, [] {}), map(ia, dw, mutex_order, bucket_order)
  {}
};

std::string
make_value(uint64_t seed, size_t len)
{
  std::string v(len, '\0');
  for (size_t i = 0; i < len; ++i)
    v[i] = static_cast<char>(((seed * 1103515245U) + (i * 12345U)) & 0xFFU);
  return v;
}

// CompactionUnderPressure builds the state a compaction pass sees under memory
// pressure: half-dead compactable loglets and nothing free beyond the reserve.
class CompactionUnderPressure {
public:
  // Sources that are half live hold four loglets' worth of live data, more
  // than the reserve for the thread counts used here.
  static constexpr size_t kSourceLoglets = 8;
  static constexpr size_t kHeapLoglets = 24;
  static constexpr size_t kValueLen = 1400;

  CompactionUnderPressure(Directory d, size_t threads)
    : threads_(threads),
      s_(std::move(d), kHeapLoglets * kLogletRegionSize, /*mutex_order=*/6,
         /*bucket_order=*/12, threads)
  {}

  MapStack &stack() { return s_; }
  size_t free_loglets() const { return s_.la->usage_stats().free; }

  // fill inserts items until kSourceLoglets loglets are full, removes every
  // other one, and then takes every loglet that an ordinary allocation can
  // get, leaving exactly the reserve free.
  void fill()
  {
    using enum ItemStorage;
    const size_t before = free_loglets();
    std::vector<std::string> keys;
    // The thread's head loglet is not compactable, so fill one more.
    for (uint64_t i = 0; before - free_loglets() < kSourceLoglets + 1; ++i) {
      std::string key = std::format("key-{:08}", i);
      std::string val = make_value(i, kValueLen);
      ASSERT_NO_FATAL_FAILURE(apply(kNormal, key, val));
      oracle_.emplace(key, std::move(val));
      keys.push_back(std::move(key));
    }
    for (size_t i = 0; i < keys.size(); i += 2) {
      ASSERT_NO_FATAL_FAILURE(apply(kTombstone, keys[i], {}));
      oracle_.erase(keys[i]);
    }

    // An ordinary allocation waits unless a loglet beyond the reserve is free.
    while (free_loglets() > threads_) {
      ballast_.push_back(make_unique_loglet(*s_.la, LogletMode::kMemoryItems));
      ASSERT_TRUE(static_cast<bool>(ballast_.back()));
    }
  }

  // check_contents expects the map to hold exactly the live items.
  void check_contents()
  {
    std::unordered_map<std::string, std::string> found;
    s_.map.for_each([&](ItemHeader *h) {
      auto [it, inserted] =
          found.emplace(to_string(h->get_key()), to_string(h->get_value()));
      EXPECT_TRUE(inserted) << "duplicate key in map";
    });
    EXPECT_EQ(found, oracle_);
  }

private:
  size_t threads_;
  MapStack s_;
  std::vector<UniqueLoglet> ballast_;
  std::unordered_map<std::string, std::string> oracle_;
  uint64_t lsn_{0};

  void apply(ItemStorage storage, const std::string &key,
             const std::string &val)
  {
    // A WAL-style record for apply_change, which copies it into the map.
    alignas(ItemHeader) std::array<std::byte, 2048> buf;
    ASSERT_LE(sizeof(ItemHeader) + key.size() + val.size(), buf.size());
    auto *rec = new (buf.data())
        ItemHeader(storage, /*type=*/0, static_cast<uint16_t>(key.size()),
                   static_cast<uint32_t>(val.size()));
    ASSERT_NE(rec, nullptr);
    std::ranges::copy(std::as_bytes(std::span(key)), rec->get_key().begin());
    std::ranges::copy(std::as_bytes(std::span(val)), rec->get_value().begin());
    rec->lsn = ++lsn_;
    ASSERT_TRUE(static_cast<bool>(s_.map.apply_change(rec)));
  }
};

// Rewrites the LSN in a snapshot's trailing commit record to new_lsn and
// recomputes the same unkeyed CRC32C recovery verifies, so only the LSN is out
// of range.
void
tamper_snapshot_commit_lsn(Directory &dir, std::string_view path,
                           uint64_t new_lsn)
{
  ErrnoStatus<struct stat> st = dir.stat(path);
  ASSERT_TRUE(st);
  ErrnoStatus<File> f = dir.openat(path, O_RDWR);
  ASSERT_TRUE(f);
  std::vector<std::byte> bytes(static_cast<size_t>(st->st_size));
  ASSERT_TRUE(read_full(*f, bytes));

  // The commit record is the trailing ItemHeader plus its CRC32C.
  const size_t commit_offset =
      bytes.size() - sizeof(ItemHeader) - sizeof(uint32_t);
  ItemHeader commit;
  std::memcpy(&commit, bytes.data() + commit_offset, sizeof(commit));
  ASSERT_EQ(commit.storage, ItemStorage::kCommit);
  commit.lsn = new_lsn;
  commit.clear_next();
  std::memcpy(bytes.data() + commit_offset, &commit, sizeof(commit));

  uint32_t crc =
      crc32c_append(0, std::span<const std::byte>(bytes).first(commit_offset));
  crc = crc32c_append(crc, byte_view(commit));
  crc = cpu_to_le(crc);
  std::memcpy(bytes.data() + commit_offset + sizeof(commit), &crc, sizeof(crc));

  ASSERT_TRUE(
      static_cast<bool>(f->lseek(0, SEEK_SET))); // NOLINT(misc-include-cleaner)
  ASSERT_TRUE(write_full(*f, bytes));
  ASSERT_TRUE(f->sync());
}

} // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage)
class DatabaseTest : public testing::Test {
protected:
  DatabaseTest() = default;
  ~DatabaseTest() override = default;

  void SetUp() override
  {
    ErrnoStatus<Directory> dir = Directory::open_temporary();
    ASSERT_TRUE(static_cast<bool>(dir));
    dir_ = *dir;
    info("creating database at '{}'", dir_.get_path());
    DBStatus<void> ret = open_db();
    ASSERT_TRUE(static_cast<bool>(ret));
  }

  using Oracle = std::unordered_map<std::string, std::string>;

  DBStatus<void>
  open_db(uint64_t target_lsn = std::numeric_limits<uint64_t>::max(),
          size_t log_file_size_threshold = kDiskLogFileThreshold,
          SyncStatsMode sync_stats = SyncStatsMode::kDisabled);
  DBStatus<void>
  truncate_db(uint64_t lsn,
              size_t log_file_size_threshold = kDiskLogFileThreshold);
  void truncate_then_commit(size_t log_file_size_threshold);
  void commit_snapshot_history(std::vector<Oracle> &history);
  void insert_n(size_t count);
  DBError insert_until_failure();
  void remove_every_n(int n);
  void check_integrity();
  void sync_n(uint64_t end_lsn_exclusive, uint64_t &lsn);
  void check_file_exists(std::string_view filename);
  void wait_for_deletion(std::string_view path);
  ErrnoStatus<off_t> log_size();   // NOLINT(misc-include-cleaner)
  void flip_length_bit(off_t off); // NOLINT(misc-include-cleaner)

  Directory dir_;
  std::unique_ptr<Database> db_;
  Oracle oracle_;
  RandomBytes rand_;
};

DBStatus<void>
DatabaseTest::open_db(uint64_t target_lsn, size_t log_file_size_threshold,
                      SyncStatsMode sync_stats)
{
  size_t heap_size =
      Database::estimate_heap_size(kInsertions * 2, kKeySize, kValueSize);
  DBStatus<std::unique_ptr<Database>> ret =
      target_lsn == std::numeric_limits<uint64_t>::max()
          ? Database::open(dir_.get_path(), heap_size, kBucketOrder,
                           log_file_size_threshold, sync_stats)
          : Database::open_lsn(dir_.get_path(), target_lsn, heap_size,
                               kBucketOrder, log_file_size_threshold);
  if (!ret)
    return ret.error();
  db_ = std::move(*ret);
  return {};
}

DBStatus<void>
DatabaseTest::truncate_db(uint64_t lsn, size_t log_file_size_threshold)
{
  size_t heap_size =
      Database::estimate_heap_size(kInsertions * 2, kKeySize, kValueSize);
  DBStatus<std::unique_ptr<Database>> ret =
      Database::open_truncate(dir_.get_path(), lsn, heap_size, kBucketOrder,
                              log_file_size_threshold);
  if (!ret)
    return ret.error();
  db_ = std::move(*ret);
  return {};
}

// truncate_then_commit commits LSNs 0-3, truncates to LSN 2, and commits new
// LSNs 2-3. A later open() must recover the new LSNs 2-3. Before
// open_truncate existed, open_lsn(2) left the old LSNs 2-3 on disk, and the
// next open() recovered them and skipped the new ones.
void
DatabaseTest::truncate_then_commit(size_t log_file_size_threshold)
{
  constexpr uint64_t kLatest = std::numeric_limits<uint64_t>::max();
  db_.reset();
  ASSERT_TRUE(dir_.unlink_all());
  ASSERT_TRUE(open_db(kLatest, log_file_size_threshold));

  uint64_t lsn = 0;
  ASSERT_NO_FATAL_FAILURE(sync_n(2, lsn));
  const Oracle kept = oracle_;
  ASSERT_NO_FATAL_FAILURE(sync_n(4, lsn));
  db_.reset();

  ASSERT_TRUE(truncate_db(2, log_file_size_threshold));
  oracle_ = kept;
  ASSERT_NO_FATAL_FAILURE(check_integrity());
  // Check before the new commits: with one log file per commit, the writer
  // recreates 3.log and 4.log with O_TRUNC, which would hide a file that the
  // truncation failed to delete.
  EXPECT_FALSE(dir_.access("3.log"));
  EXPECT_FALSE(dir_.access("4.log"));
  lsn = 2;
  ASSERT_NO_FATAL_FAILURE(sync_n(4, lsn));
  db_.reset();

  ASSERT_TRUE(open_db(kLatest, log_file_size_threshold));
  ASSERT_NO_FATAL_FAILURE(check_integrity());
}

// commit_snapshot_history commits LSNs 0-4 to 0.log, and writes 0-2.snap (LSNs
// 0-1) and 2-3.snap (LSN 2). history[n] is the oracle after the first n
// commits.
void
DatabaseTest::commit_snapshot_history(std::vector<Oracle> &history)
{
  history = {oracle_};
  uint64_t lsn = 0;
  ASSERT_NO_FATAL_FAILURE(sync_n(1, lsn));
  history.push_back(oracle_);

  for (const uint64_t begin_lsn : {0, 2}) {
    insert_n(1);
    auto snapshot = db_->sync_and_snapshot(begin_lsn);
    ASSERT_TRUE(snapshot);
    ASSERT_EQ(snapshot->first, history.size());
    ASSERT_TRUE(snapshot->second.get());
    lsn = snapshot->first;
    history.push_back(oracle_);
  }
  ASSERT_NO_FATAL_FAILURE(check_file_exists("0-2.snap"));
  ASSERT_NO_FATAL_FAILURE(check_file_exists("2-3.snap"));

  while (lsn < 5) {
    ASSERT_NO_FATAL_FAILURE(sync_n(lsn + 1, lsn));
    history.push_back(oracle_);
  }
}

void
DatabaseTest::insert_n(size_t count)
{
  using KVPair = std::pair<std::string, std::string>;
  std::vector<KVPair> inserts;
  inserts.reserve(count);

  // generate random data to insert
  for (size_t i = 0; i < count; ++i) {
    std::string key(kKeySize, '0');
    rand_(std::span(key));
    std::string value(kValueSize, '0');
    rand_(std::span(value));
    inserts.emplace_back(std::move(key), std::move(value));
  }

  // perform concurrent insertions
  WorkerPool::get_default_pool().for_each_parallel(
      inserts, [this](const std::pair<const std::string, std::string> &val) {
        DBStatus<void> ret = db_->put(std::as_bytes(std::span(val.first)), 0,
                                      std::as_bytes(std::span(val.second)));
        EXPECT_TRUE(ret);
      });

  // update the oracle
  for (auto &[key, value] : inserts) {
    oracle_.emplace(std::move(key), std::move(value));
  }
}

DBError
DatabaseTest::insert_until_failure()
{
  std::string key(kKeySize, '0');
  std::string value(kMaxValueSize, '0');

  while (true) {
    rand_(std::span(key));
    rand_(std::span(value));
    DBStatus<void> ret = db_->put(std::as_bytes(std::span(key)), 0,
                                  std::as_bytes(std::span(value)));
    if (!ret)
      return ret.error();
  }
  std::unreachable();
}

void
DatabaseTest::remove_every_n(int n)
{
  size_t pos = 0;
  for (auto it = oracle_.begin(); it != oracle_.end();) {
    if (pos++ % n != 0) {
      ++it;
      continue;
    }

    DBStatus<void> ret = db_->remove(std::as_bytes(std::span(it->first)));
    EXPECT_TRUE(ret);
    it = oracle_.erase(it);
  }
}

namespace {
template<typename T>
T
subtract(const T &left, const T &right)
{
  auto diff = left;
  for (const auto &kvpair : right) {
    if (diff.find(kvpair.first) != diff.end())
      diff.erase(kvpair.first);
  }
  return diff;
}
} // namespace

void
DatabaseTest::check_integrity()
{
  std::unordered_map<std::string, std::string> tmp;
  db_->get_each([&tmp](std::span<const std::byte> key, int type,
                       std::span<const std::byte> val) {
    auto [it, inserted] = tmp.insert({to_string(key), to_string(val)});
    ASSERT_TRUE(inserted); // checks for duplicates
    ASSERT_EQ(type, 0);    // type should always be 0
  });

  if (tmp != oracle_) {
    auto missing = subtract(oracle_, tmp);
    if (!missing.empty()) {
      FAIL() << std::format(
          "db missing {} values in oracle, db size {}, oracle size {}",
          missing.size(), tmp.size(), oracle_.size());
    }
    auto extra = subtract(tmp, oracle_);
    if (!extra.empty()) {
      FAIL() << std::format(
          "db has {} extra values not in oracle, db size {}, oracle size {}",
          missing.size(), tmp.size(), oracle_.size());
    }
  }

  ASSERT_EQ(tmp, oracle_) << "db doesn't match oracle";
}

void
DatabaseTest::sync_n(uint64_t end_lsn_exclusive, uint64_t &lsn)
{
  while (lsn < end_lsn_exclusive) {
    insert_n(1);
    DBStatus<uint64_t> r = db_->sync();
    ASSERT_TRUE(r);
    ASSERT_EQ(*r, lsn + 1);
    lsn = *r;
  }
  check_integrity();
}

void
DatabaseTest::check_file_exists(std::string_view filename)
{
  ErrnoStatus<File> f = dir_.openat(filename, O_RDONLY);
  if (!f)
    FAIL() << "file does not exist: " << filename;
}

void
DatabaseTest::wait_for_deletion(std::string_view path)
{
  ElapsedTimer timer{};
  // Cleanup runs on the database's background worker, which polls once a
  // second, so a healthy run returns from here within about a second and
  // never approaches this ceiling. The ceiling is far above that on purpose:
  // it is a wall-clock budget, and CI runners stall. A 10-second machine-wide
  // freeze on a Namespace runner (C++ CI run 8068) blew through a 2-second
  // deadline here while three unrelated tests stalled in the same window, so
  // the budget is twice that stall. Only a genuine cleanup failure pays the
  // full wait, and DiskCleanup's two calls at 20s stay well inside the
  // tightest ctest --timeout the schedules use (100s).
  constexpr double kTimeout = 20.0;

  while (timer.elapsed() < kTimeout) {
    ErrnoStatus<File> f = dir_.openat(path, O_RDONLY);
    if (!f)
      return;

    using namespace std::chrono_literals;
    std::this_thread::sleep_for(10ms); // NOLINT(misc-include-cleaner)
  }

  FAIL() << "file did not get deleted as expected: " << path;
}

TEST_F(DatabaseTest, SimpleInsertions)
{
  insert_n(kInsertions);
  check_integrity();
}

TEST_F(DatabaseTest, InsertUntilOOM)
{
  DBError err = insert_until_failure();
  EXPECT_EQ(err, DBCode::kNoMemory);
}

TEST_F(DatabaseTest, ConcurrentInsertions)
{
  insert_n(kInsertions);
  check_integrity();
}

TEST_F(DatabaseTest, InsertionsAndRemovals)
{
  insert_n(kInsertions);
  check_integrity();
  remove_every_n(2);
  check_integrity();
}

// A small batch stays in the heads until sync() drains and writes it.
TEST_F(DatabaseTest, SyncStats)
{
  db_.reset();
  ASSERT_TRUE(open_db(std::numeric_limits<uint64_t>::max(),
                      kDiskLogFileThreshold, SyncStatsMode::kEnabled));
  EXPECT_FALSE(db_->last_sync_stats().has_value());

  size_t out = db_->disk_bytes_written();
  insert_n(64);
  DBStatus<uint64_t> lsn = db_->sync();
  ASSERT_TRUE(lsn);
  auto stats = db_->last_sync_stats();
  if (!stats)
    FAIL() << "missing WAL sync stats";
  const SyncStats &st = *stats;
  EXPECT_EQ(st.lsn, *lsn);
  EXPECT_GT(st.dirty_heads, 0U);
  EXPECT_LE(st.dirty_heads, 64U);
  EXPECT_EQ(st.loglets_synced, st.dirty_heads);
  EXPECT_GT(st.bytes_drained, 0U);
  EXPECT_EQ(st.bytes_synced, st.bytes_drained);
  EXPECT_EQ(st.bytes_early, 0U);
  EXPECT_EQ(db_->disk_bytes_written() - out, st.bytes_synced);
  // A fast phase may complete within one tick of the steady clock.
  EXPECT_LE(st.inflight + st.crc + st.write + st.flush + st.fdatasync,
            st.total);
  EXPECT_LE(st.drain, st.total);
}

// Full loglets the writer wrote before sync() count as early; sync() writes
// only the partial loglet left in the head.
TEST(DiskWriterTest, SyncStatsEarlyLoglets)
{
  ErrnoStatus<Directory> dir = Directory::open_temporary();
  ASSERT_TRUE(static_cast<bool>(dir));
  std::unique_ptr<LogletAllocator> la =
      LogletAllocator::create(16 * kLogletRegionSize, kCompactionThreads,
                              [] {});
  DiskWriter dw(*la, *dir, 0, [] {}); // one head
  dw.init(0, "{}.log", std::numeric_limits<size_t>::max(),
          SyncStatsMode::kEnabled);

  // ~1,000 of these tombstones fill a loglet, so this queues two full
  // loglets and leaves a partial one in the head.
  std::vector<std::byte> key(2048);
  for (int i = 0; i < 2'500; ++i) {
    std::ranges::copy(byte_view(static_cast<uint64_t>(i)), key.begin());
    ASSERT_TRUE(static_cast<bool>(dw.write_record(0).remove(key)));
  }
  for (int i = 0; i < 10'000 && dw.bytes_buffered() > 0; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  ASSERT_EQ(dw.bytes_buffered(), 0U);
  size_t early = dw.get_bytes_out();
  ASSERT_GE(early, (2 * kLogletRegionSize) - (2 * (sizeof(ItemHeader) + 2048)));

  DBStatus<uint64_t> lsn = dw.sync();
  ASSERT_TRUE(lsn);
  auto stats = dw.last_sync_stats();
  if (!stats)
    FAIL() << "missing WAL sync stats";
  SyncStats st = *stats;
  EXPECT_EQ(st.lsn, *lsn);
  EXPECT_EQ(st.bytes_early, early);
  EXPECT_EQ(st.dirty_heads, 1U);
  EXPECT_EQ(st.loglets_synced, 1U);
  EXPECT_GT(st.bytes_drained, 0U);
  EXPECT_EQ(st.bytes_synced, st.bytes_drained);
  EXPECT_EQ(st.bytes_early + st.bytes_synced, dw.get_bytes_out());
  EXPECT_EQ(st.inflight.count(), 0);

  // A sync with nothing written reports no bytes.
  lsn = dw.sync();
  ASSERT_TRUE(lsn);
  stats = dw.last_sync_stats();
  if (!stats)
    FAIL() << "missing WAL sync stats for empty sync";
  st = *stats;
  EXPECT_EQ(st.lsn, *lsn);
  EXPECT_EQ(st.dirty_heads, 0U);
  EXPECT_EQ(st.bytes_early + st.bytes_synced, 0U);
  EXPECT_EQ(st.loglets_synced, 0U);
}

TEST_F(DatabaseTest, SyncAndLoad)
{
  // make changes to items.
  insert_n(kInsertions);
  check_integrity();
  remove_every_n(3);
  check_integrity();

  // sync to disk.
  DBStatus<uint64_t> lsn = db_->sync();
  EXPECT_TRUE(lsn);
  EXPECT_FALSE(db_->last_sync_stats().has_value());
  if (lsn.has_value()) {
    EXPECT_EQ(*lsn, 1);
  }

  // destroy DB.
  db_.reset();

  // restore DB from disk and check integrity.
  DBStatus<void> ret = open_db();
  EXPECT_TRUE(static_cast<bool>(ret));
  check_integrity();
  db_.reset();

  // corrupt the DB.
  ErrnoStatus<File> f = dir_.openat("0.log", O_WRONLY);
  ASSERT_TRUE(static_cast<bool>(f));
  std::string garbage(kKeySize, '0');
  rand_(std::span(garbage));
  ASSERT_TRUE(
      static_cast<bool>(write_full(*f, std::as_bytes(std::span(garbage)))));

  // now the DB should fail when we restore from disk.
  ret = open_db();
  EXPECT_FALSE(static_cast<bool>(ret));
  if (!ret) {
    EXPECT_EQ(ret.error(), DBCode::kCorruption);
  }
}

// Readers check every item while sync() writes. Counts get() calls that ran
// inside sync(), so a run with no overlap fails.
TEST_F(DatabaseTest, ReadsDuringSync)
{
  constexpr int kRounds = 4;
  constexpr size_t kReaders = 4;
  size_t overlapped = 0;

  for (int round = 0; round < kRounds; ++round) {
    // every put() returns before sync() starts.
    insert_n(kInsertions / kRounds);

    std::atomic<bool> syncing{false};
    std::atomic<bool> done{false};
    std::atomic<size_t> overlap{0};
    std::atomic<size_t> errors{0};
    std::latch ready(kReaders + 1);
    {
      std::vector<std::jthread> readers;
      readers.reserve(kReaders);
      for (size_t r = 0; r < kReaders; ++r) {
        readers.emplace_back([&, r] {
          ready.arrive_and_wait();
          while (!done.load()) {
            if (r == 0) {
              // one reader walks the whole map.
              size_t n = 0;
              db_->get_each([&](std::span<const std::byte> key, int,
                                std::span<const std::byte> val) {
                auto it = oracle_.find(to_string(key));
                if (it == oracle_.end() || it->second != to_string(val))
                  errors.fetch_add(1);
                ++n;
              });
              if (n != oracle_.size())
                errors.fetch_add(1);
              continue;
            }
            for (const auto &[key, value] : oracle_) {
              bool before = syncing.load();
              DBStatus<DBItem> got = db_->get(std::as_bytes(std::span(key)));
              if (before && syncing.load())
                overlap.fetch_add(1);
              if (!got || to_string(got->value) != value)
                errors.fetch_add(1);
              if (done.load())
                break;
            }
          }
        });
      }
      ready.arrive_and_wait();
      syncing.store(true);
      DBStatus<uint64_t> lsn = db_->sync();
      syncing.store(false);
      done.store(true);
      readers.clear(); // joins
      ASSERT_TRUE(lsn);
      EXPECT_EQ(*lsn, static_cast<uint64_t>(round + 1));
    }
    EXPECT_EQ(errors.load(), 0U) << "round " << round;
    overlapped += overlap.load();
  }

  EXPECT_GT(overlapped, 0U) << "no get() ran inside sync()";
  info("ReadsDuringSync: {} get() calls inside sync()", overlapped);

  // the synced state recovers.
  db_.reset();
  ASSERT_TRUE(static_cast<bool>(open_db()));
  check_integrity();
}

// A crash mid-append can leave zeros past the last commit. Recovery treats a
// zero header in the last file, followed only by zeros, as the torn tail and
// truncates the file back to the last commit.
TEST_F(DatabaseTest, RecoveryTruncatesZeroFilledTail)
{
  insert_n(kInsertions);
  DBStatus<uint64_t> lsn = db_->sync();
  ASSERT_TRUE(lsn);
  db_.reset();

  off_t committed_size = 0; // NOLINT(misc-include-cleaner)
  {
    ErrnoStatus<File> f = dir_.openat("0.log", O_WRONLY | O_APPEND);
    ASSERT_TRUE(static_cast<bool>(f));
    ErrnoStatus<off_t> size =
        f->lseek(0, SEEK_END); // NOLINT(misc-include-cleaner)
    ASSERT_TRUE(static_cast<bool>(size));
    committed_size = *size;
    std::array<std::byte, 2 * sizeof(ItemHeader)> zeros{};
    ASSERT_TRUE(static_cast<bool>(write_full(*f, zeros)));
  }

  ASSERT_TRUE(static_cast<bool>(open_db()));
  check_integrity();

  ErrnoStatus<File> f = dir_.openat("0.log", O_RDONLY);
  ASSERT_TRUE(static_cast<bool>(f));
  ErrnoStatus<off_t> size =
      f->lseek(0, SEEK_END); // NOLINT(misc-include-cleaner)
  ASSERT_TRUE(static_cast<bool>(size));
  EXPECT_EQ(*size, committed_size);
}

// A zeroed header with committed records after it is corruption, not a torn
// tail; recovery must not truncate the later commits away.
TEST_F(DatabaseTest, RecoveryRejectsInteriorZeros)
{
  uint64_t lsn = 0;
  sync_n(1, lsn);
  off_t first_commit_end = 0; // NOLINT(misc-include-cleaner)
  {
    ErrnoStatus<File> f = dir_.openat("0.log", O_RDONLY);
    ASSERT_TRUE(static_cast<bool>(f));
    ErrnoStatus<off_t> size =
        f->lseek(0, SEEK_END); // NOLINT(misc-include-cleaner)
    ASSERT_TRUE(static_cast<bool>(size));
    first_commit_end = *size;
  }
  sync_n(2, lsn);
  db_.reset();

  {
    ErrnoStatus<File> f = dir_.openat("0.log", O_WRONLY);
    ASSERT_TRUE(static_cast<bool>(f));
    ASSERT_TRUE(static_cast<bool>(
        f->lseek(first_commit_end, SEEK_SET))); // NOLINT(misc-include-cleaner)
    std::array<std::byte, sizeof(ItemHeader)> zeros{};
    ASSERT_TRUE(static_cast<bool>(write_full(*f, zeros)));
  }

  DBStatus<void> ret = open_db();
  ASSERT_FALSE(static_cast<bool>(ret));
  EXPECT_EQ(ret.error(), DBCode::kCorruption);
}

// Any other invalid header after the last commit is corruption, and recovery
// does not fall back to the committed prefix.
TEST_F(DatabaseTest, RecoveryRejectsGarbageTail)
{
  insert_n(kInsertions);
  DBStatus<uint64_t> lsn = db_->sync();
  ASSERT_TRUE(lsn);
  db_.reset();

  {
    ErrnoStatus<File> f = dir_.openat("0.log", O_WRONLY | O_APPEND);
    ASSERT_TRUE(static_cast<bool>(f));
    std::array<std::byte, sizeof(ItemHeader)> garbage{};
    garbage.fill(std::byte{0xff});
    ASSERT_TRUE(static_cast<bool>(write_full(*f, garbage)));
  }

  DBStatus<void> ret = open_db();
  ASSERT_FALSE(static_cast<bool>(ret));
  EXPECT_EQ(ret.error(), DBCode::kCorruption);
}

ErrnoStatus<off_t> // NOLINT(misc-include-cleaner)
DatabaseTest::log_size()
{
  ErrnoStatus<File> f = dir_.openat("0.log", O_RDONLY);
  if (!f)
    return f.error();
  return f->lseek(0, SEEK_END); // NOLINT(misc-include-cleaner)
}

// flip_length_bit sets bit 14 of the value length of the record at off, which
// makes a short record run past the end of a short log.
void
DatabaseTest::flip_length_bit(off_t off) // NOLINT(misc-include-cleaner)
{
  ErrnoStatus<File> f = dir_.openat("0.log", O_RDWR);
  ASSERT_TRUE(static_cast<bool>(f));
  const off_t at = // NOLINT(misc-include-cleaner)
      off + static_cast<off_t>(offsetof(ItemHeader, value_len) + 1);
  std::byte b{};
  ASSERT_TRUE(static_cast<bool>(f->lseek(at, SEEK_SET)));
  ASSERT_TRUE(static_cast<bool>(read_full(*f, std::span(&b, 1))));
  b ^= std::byte{0x40};
  ASSERT_TRUE(static_cast<bool>(f->lseek(at, SEEK_SET)));
  ASSERT_TRUE(static_cast<bool>(write_full(*f, std::span(&b, 1))));
}

// A corrupt record length that runs past the end of the last log must not
// pass for a torn tail when it hides the record's own commit.
TEST_F(DatabaseTest, RecoveryRejectsLengthHidingItsCommit)
{
  const std::string safe = "safe", later = "later", value = "value";
  ASSERT_TRUE(db_->put(std::as_bytes(std::span(safe)), 0,
                       std::as_bytes(std::span(value))));
  ASSERT_TRUE(db_->sync());
  ErrnoStatus<off_t> later_off = // NOLINT(misc-include-cleaner)
      log_size();
  ASSERT_TRUE(static_cast<bool>(later_off));
  ASSERT_TRUE(db_->put(std::as_bytes(std::span(later)), 0,
                       std::as_bytes(std::span(value))));
  ASSERT_TRUE(db_->sync());
  db_.reset();
  ErrnoStatus<off_t> size = log_size(); // NOLINT(misc-include-cleaner)
  ASSERT_TRUE(static_cast<bool>(size));
  ASSERT_NO_FATAL_FAILURE(flip_length_bit(*later_off));

  const size_t heap_size =
      Database::estimate_heap_size(kInsertions * 2, kKeySize, kValueSize);
  DBStatus<uint64_t> checked = Database::check(dir_.get_path(), heap_size);
  ASSERT_FALSE(static_cast<bool>(checked));
  EXPECT_EQ(checked.error(), DBCode::kCorruption);
  DBStatus<void> ret = open_db();
  ASSERT_FALSE(static_cast<bool>(ret));
  EXPECT_EQ(ret.error(), DBCode::kCorruption);
  EXPECT_EQ(log_size(), *size);
}

// A deletion that removes the end of a record and its commit leaves the next
// batch inside the record's length; recovery must not truncate it away.
TEST_F(DatabaseTest, RecoveryRejectsExcisedCommit)
{
  const std::string safe = "safe", later = "later", value = "value";
  const std::string middle(512, 'm');
  ASSERT_TRUE(db_->put(std::as_bytes(std::span(safe)), 0,
                       std::as_bytes(std::span(value))));
  ASSERT_TRUE(db_->sync());
  ASSERT_TRUE(db_->put(std::as_bytes(std::span(middle)), 0,
                       std::as_bytes(std::span(middle))));
  ASSERT_TRUE(db_->sync());
  ErrnoStatus<off_t> middle_end = // NOLINT(misc-include-cleaner)
      log_size();
  ASSERT_TRUE(static_cast<bool>(middle_end));
  ASSERT_TRUE(db_->put(std::as_bytes(std::span(later)), 0,
                       std::as_bytes(std::span(value))));
  ASSERT_TRUE(db_->sync());
  db_.reset();
  ErrnoStatus<off_t> size = log_size(); // NOLINT(misc-include-cleaner)
  ASSERT_TRUE(static_cast<bool>(size));

  // Delete the middle commit and as many payload bytes before it as the last
  // batch holds, so the last batch ends where the middle record's length does.
  {
    ErrnoStatus<File> f = dir_.openat("0.log", O_RDWR);
    ASSERT_TRUE(static_cast<bool>(f));
    std::vector<std::byte> wal(static_cast<size_t>(*size));
    ASSERT_TRUE(static_cast<bool>(read_full(*f, std::span(wal))));
    const auto commit_bytes =
        static_cast<off_t>(sizeof(ItemHeader) + sizeof(uint32_t));
    const off_t cut = // NOLINT(misc-include-cleaner)
        *middle_end - commit_bytes - (*size - *middle_end);
    wal.erase(wal.begin() + cut, wal.begin() + *middle_end);
    ASSERT_TRUE(static_cast<bool>(f->lseek(0, SEEK_SET)));
    ASSERT_TRUE(static_cast<bool>(write_full(*f, std::span(wal))));
    ASSERT_TRUE(
        static_cast<bool>(f->ftruncate(static_cast<off_t>(wal.size()))));
  }
  ErrnoStatus<off_t> excised = log_size(); // NOLINT(misc-include-cleaner)
  ASSERT_TRUE(static_cast<bool>(excised));

  DBStatus<void> ret = open_db();
  ASSERT_FALSE(static_cast<bool>(ret));
  EXPECT_EQ(ret.error(), DBCode::kCorruption);
  EXPECT_EQ(log_size(), *excised);
}

// The same, for a corrupt record that a snapshot covers, so recovery skips it.
TEST_F(DatabaseTest, RecoveryRejectsSkippedLengthHidingLaterCommits)
{
  const std::string safe = "safe", later = "later", value = "value";
  const std::string middle(512, 'm');
  ASSERT_TRUE(db_->put(std::as_bytes(std::span(safe)), 0,
                       std::as_bytes(std::span(value))));
  ASSERT_TRUE(db_->sync());
  ErrnoStatus<off_t> middle_off = // NOLINT(misc-include-cleaner)
      log_size();
  ASSERT_TRUE(static_cast<bool>(middle_off));
  ASSERT_TRUE(db_->put(std::as_bytes(std::span(middle)), 0,
                       std::as_bytes(std::span(middle))));
  auto snapshot = db_->sync_and_snapshot(0);
  ASSERT_TRUE(snapshot);
  ASSERT_TRUE(snapshot->second.get());
  ASSERT_TRUE(db_->put(std::as_bytes(std::span(later)), 0,
                       std::as_bytes(std::span(value))));
  ASSERT_TRUE(db_->sync());
  db_.reset();
  ErrnoStatus<off_t> size = log_size(); // NOLINT(misc-include-cleaner)
  ASSERT_TRUE(static_cast<bool>(size));
  ASSERT_NO_FATAL_FAILURE(flip_length_bit(*middle_off));

  DBStatus<void> ret = open_db();
  ASSERT_FALSE(static_cast<bool>(ret));
  EXPECT_EQ(ret.error(), DBCode::kCorruption);
  EXPECT_EQ(log_size(), *size);
}

// Database::check must not modify the files it checks: it reports the last
// committed LSN and leaves an uncommitted tail for open() to truncate.
TEST_F(DatabaseTest, CheckLeavesUncommittedTailInPlace)
{
  insert_n(kInsertions);
  DBStatus<uint64_t> lsn = db_->sync();
  ASSERT_TRUE(lsn);
  db_.reset();

  off_t committed_size = 0; // NOLINT(misc-include-cleaner)
  {
    ErrnoStatus<File> f = dir_.openat("0.log", O_WRONLY | O_APPEND);
    ASSERT_TRUE(static_cast<bool>(f));
    ErrnoStatus<off_t> size =
        f->lseek(0, SEEK_END); // NOLINT(misc-include-cleaner)
    ASSERT_TRUE(static_cast<bool>(size));
    committed_size = *size;
    std::array<std::byte, 2 * sizeof(ItemHeader)> zeros{};
    ASSERT_TRUE(static_cast<bool>(write_full(*f, zeros)));
  }
  const off_t appended_size = // NOLINT(misc-include-cleaner)
      committed_size + static_cast<off_t>(2 * sizeof(ItemHeader));

  auto file_size = [this] {
    ErrnoStatus<File> f = dir_.openat("0.log", O_RDONLY);
    EXPECT_TRUE(static_cast<bool>(f));
    ErrnoStatus<off_t> size =
        f->lseek(0, SEEK_END); // NOLINT(misc-include-cleaner)
    EXPECT_TRUE(static_cast<bool>(size));
    return size.value_or(-1);
  };

  size_t heap_size =
      Database::estimate_heap_size(kInsertions * 2, kKeySize, kValueSize);
  DBStatus<uint64_t> checked = Database::check(dir_.get_path(), heap_size);
  ASSERT_TRUE(checked);
  EXPECT_EQ(*checked, *lsn);
  EXPECT_EQ(file_size(), appended_size);

  ASSERT_TRUE(static_cast<bool>(open_db()));
  check_integrity();
  EXPECT_EQ(file_size(), committed_size);
}

// Recovery must reject a WAL whose final commit marker's LSN was tampered below
// cur_lsn to skip (and silently drop) its buffered durable batch (#4320).
TEST_F(DatabaseTest, RecoveryRejectsSkippedWalCommitMarker)
{
  const std::string key = "rollback-key";
  const std::string snapshot_value = "snapshot-value";
  const std::string wal_value = "later-wal-value";

  ASSERT_TRUE(db_->put(std::as_bytes(std::span(key)), 0,
                       std::as_bytes(std::span(snapshot_value))));

  auto snapshot = db_->sync_and_snapshot(0);
  ASSERT_TRUE(snapshot);
  const uint64_t snapshot_lsn = snapshot->first;
  ASSERT_EQ(snapshot_lsn, 1);
  ASSERT_TRUE(snapshot->second.get());

  ASSERT_TRUE(db_->put(std::as_bytes(std::span(key)), 0,
                       std::as_bytes(std::span(wal_value))));
  DBStatus<uint64_t> synced_lsn = db_->sync();
  ASSERT_TRUE(synced_lsn);
  ASSERT_EQ(*synced_lsn, snapshot_lsn + 1);
  db_.reset();

  // Rewrite only the final WAL commit marker's LSN to one the snapshot already
  // covers, leaving its stored CRC untouched; the skip path never validated it.
  {
    ErrnoStatus<File> wal = dir_.openat("0.log", O_RDWR);
    ASSERT_TRUE(wal);
    ErrnoStatus<off_t> end =
        wal->lseek(0, SEEK_END); // NOLINT(misc-include-cleaner)
    ASSERT_TRUE(end);
    const off_t commit_offset = // NOLINT(misc-include-cleaner)
        *end - static_cast<off_t>(sizeof(ItemHeader) + sizeof(uint32_t));
    ASSERT_TRUE(wal->lseek(commit_offset, SEEK_SET));

    ItemHeader commit;
    ASSERT_TRUE(read_full(*wal, writable_byte_view(commit)));
    ASSERT_EQ(commit.storage, ItemStorage::kCommit);
    ASSERT_EQ(commit.lsn, snapshot_lsn);

    commit.lsn = snapshot_lsn - 1;
    ASSERT_TRUE(wal->lseek(commit_offset, SEEK_SET));
    ASSERT_TRUE(write_full(*wal, byte_view(commit)));
    ASSERT_TRUE(wal->sync());
  }

  const size_t heap_size =
      Database::estimate_heap_size(kInsertions * 2, kKeySize, kValueSize);
  DBStatus<uint64_t> checked = Database::check(dir_.get_path(), heap_size);
  ASSERT_FALSE(static_cast<bool>(checked));
  EXPECT_EQ(checked.error(), DBCode::kCorruption);
}

// Restoring to an LSN inside a snapshot's range is legitimate (the snapshot's
// commit is skipped as >= target_lsn); the #4320 guard must not reject it.
TEST_F(DatabaseTest, RestoreToLsnInsideSnapshotRange)
{
  const std::string key_a = "key-a";
  const std::string key_b = "key-b";
  const std::string value_a = "value-a";
  const std::string value_b = "value-b";

  // LSN 0: key_a. LSN 1: key_b. The snapshot below spans both (0-2.snap, commit
  // at LSN 1), while 0.log keeps a separate commit per LSN.
  ASSERT_TRUE(db_->put(std::as_bytes(std::span(key_a)), 0,
                       std::as_bytes(std::span(value_a))));
  DBStatus<uint64_t> lsn0 = db_->sync();
  ASSERT_TRUE(lsn0);
  ASSERT_EQ(*lsn0, 1);

  ASSERT_TRUE(db_->put(std::as_bytes(std::span(key_b)), 0,
                       std::as_bytes(std::span(value_b))));
  auto snapshot = db_->sync_and_snapshot(0);
  ASSERT_TRUE(snapshot);
  ASSERT_EQ(snapshot->first, 2);
  ASSERT_TRUE(snapshot->second.get());
  check_file_exists("0-2.snap");
  db_.reset();

  // Restore through LSN 0 only. Recovery must succeed with key_a present at its
  // LSN-0 value and key_b (LSN 1) absent.
  ASSERT_TRUE(static_cast<bool>(open_db(1)));
  DBStatus<DBItem> got_a = db_->get(std::as_bytes(std::span(key_a)));
  ASSERT_TRUE(got_a);
  EXPECT_EQ(to_string(got_a->value), value_a);
  EXPECT_FALSE(static_cast<bool>(db_->get(std::as_bytes(std::span(key_b)))));
}

TEST_F(DatabaseTest, TruncateThenCommitInOneLogFile)
{
  truncate_then_commit(kDiskLogFileThreshold);
}

// With a 1-byte threshold every commit starts a new log file, so the
// truncation deletes whole files: 2.log, 3.log, and the empty 4.log. The
// writer then creates a new, empty 2.log.
TEST_F(DatabaseTest, TruncateThenCommitAcrossLogFiles)
{
  truncate_then_commit(1);
}

// The target is the end of 0-2.snap, so the load reads no record of 0.log.
// The truncation must still cut LSNs 2-4 from 0.log and delete 2-3.snap.
TEST_F(DatabaseTest, TruncateAtSnapshotEnd)
{
  std::vector<Oracle> history;
  ASSERT_NO_FATAL_FAILURE(commit_snapshot_history(history));
  db_.reset();

  ASSERT_TRUE(truncate_db(2));
  oracle_ = history[2];
  ASSERT_NO_FATAL_FAILURE(check_integrity());
  ASSERT_NO_FATAL_FAILURE(check_file_exists("0-2.snap"));
  EXPECT_FALSE(dir_.access("2-3.snap"));
  db_.reset();

  ASSERT_TRUE(open_db());
  ASSERT_NO_FATAL_FAILURE(check_integrity());
}

// Both snapshots end past the target, so the load takes LSN 0 from 0.log. A
// snapshot that starts past the loaded LSN must not count as a gap.
TEST_F(DatabaseTest, TruncateBelowSnapshots)
{
  std::vector<Oracle> history;
  ASSERT_NO_FATAL_FAILURE(commit_snapshot_history(history));
  db_.reset();

  ASSERT_TRUE(truncate_db(1));
  oracle_ = history[1];
  ASSERT_NO_FATAL_FAILURE(check_integrity());
  EXPECT_FALSE(dir_.access("0-2.snap"));
  EXPECT_FALSE(dir_.access("2-3.snap"));
  db_.reset();

  ASSERT_TRUE(open_db());
  ASSERT_NO_FATAL_FAILURE(check_integrity());
}

// When no file holds the commits below the target, open_truncate fails and
// deletes nothing.
TEST_F(DatabaseTest, TruncateFailsWithoutLogForTarget)
{
  std::vector<Oracle> history;
  ASSERT_NO_FATAL_FAILURE(commit_snapshot_history(history));
  db_.reset();
  // Delete 0.log, as WAL cleanup can once the snapshots cover it. Then only
  // the snapshots remain, and both end past LSN 1.
  ASSERT_TRUE(dir_.unlink("0.log"));

  auto sorted_files = [this] {
    ErrnoStatus<std::vector<std::string>> files = dir_.list();
    if (!files) {
      ADD_FAILURE() << "couldn't list " << dir_.get_path();
      return std::vector<std::string>{};
    }
    std::ranges::sort(*files);
    return *files;
  };
  const std::vector<std::string> before = sorted_files();
  EXPECT_FALSE(truncate_db(1));
  EXPECT_EQ(sorted_files(), before);

  ASSERT_TRUE(open_db());
  oracle_ = history[3];
  ASSERT_NO_FATAL_FAILURE(check_integrity());
}

// The log writer's backlog is published as a gauge and drains to zero once
// sync() returns.
TEST_F(DatabaseTest, MetricsTrackLogQueuedBytes)
{
  Metrics::instance().clear();
  db_->register_metrics();

  auto value = [](std::string_view name) -> int64_t {
    const std::string dump = Metrics::instance().dump_to_prometheus_string();
    // Match the sample line, not the "# TYPE <name> ..." line above it.
    const std::string line = "\n" + std::string(name) + " ";
    const size_t pos = dump.find(line);
    EXPECT_NE(pos, std::string::npos) << "missing metric " << name;
    if (pos == std::string::npos)
      return -1;
    return static_cast<int64_t>(std::stoll(dump.substr(pos + line.size())));
  };

  insert_n(kInsertions);
  ASSERT_TRUE(db_->sync());
  db_->record_metrics();
  // sync() returns once everything handed to the log writer is on disk.
  EXPECT_EQ(value("db_ramdb_log_queued_bytes"), 0);
  EXPECT_GT(value("db_ramdb_disk_writer_bytes_out"), 0);
}

TEST_F(DatabaseTest, Compact)
{
  insert_n(kInsertions);
  check_integrity();
  for (int i = 0; i < kCompactionIterations; i++) {
    remove_every_n(2);
    insert_n(kInsertions / 2);
    check_integrity();
  }
}

TEST_F(DatabaseTest, Active)
{
  insert_n(kInsertions);
  check_integrity();
  db_->set_active(false);
  using namespace std::chrono_literals;
  std::this_thread::sleep_for(10ms); // NOLINT(misc-include-cleaner)
  db_->set_active(true);
  check_integrity();
  insert_n(kInsertions / 2);
  check_integrity();
}

TEST_F(DatabaseTest, Snapshot)
{
  insert_n(kInsertions);
  remove_every_n(3);

  auto sync_ret = db_->sync_and_snapshot(0);
  ASSERT_TRUE(sync_ret);
  auto &[lsn, snapshot_future] = *sync_ret;
  EXPECT_EQ(lsn, 1);
  DBStatus<void> ret = snapshot_future.get();
  EXPECT_TRUE(ret);
  check_integrity();

  // ensure the checkpoint file exists and has stuff in it
  const std::string path = "0-1.snap";
  ErrnoStatus<struct stat> s = dir_.stat(path);
  ASSERT_TRUE(static_cast<bool>(s));
  ASSERT_GT(s.value().st_size, 10000);

  // replace the recovery log with the snapshot to see if it recovers...
  ErrnoStatus<void> r = dir_.rename(path, "0.log");
  ASSERT_TRUE(static_cast<bool>(r));

  // the DB should succeed when we restore from disk.
  ret = open_db();
  EXPECT_TRUE(static_cast<bool>(ret));
  check_integrity();
}

// A snapshot filename that is not in the canonical "{begin}-{end}.snap" form --
// here the leading-zero alias "00-01.snap" -- parses to the same LSN range as
// "0-1.snap" but may hold different content. Recovery must ignore such aliases
// so that startup state selection cannot depend on directory enumeration order
// (#1049). With only the alias on disk, recovery must therefore restore
// nothing rather than load it.
TEST_F(DatabaseTest, IgnoresNonCanonicalSnapshotAlias)
{
  insert_n(kInsertions);
  remove_every_n(3);

  auto sync_ret = db_->sync_and_snapshot(0);
  ASSERT_TRUE(sync_ret);
  auto &[lsn, snapshot_future] = *sync_ret;
  ASSERT_EQ(lsn, 1);
  ASSERT_TRUE(snapshot_future.get());
  check_file_exists("0-1.snap");

  // Leave only a non-canonical alias of the snapshot on disk.
  ASSERT_TRUE(static_cast<bool>(dir_.rename("0-1.snap", "00-01.snap")));
  ASSERT_TRUE(static_cast<bool>(dir_.unlink("0.log")));

  ASSERT_TRUE(static_cast<bool>(open_db()));
  size_t count = 0;
  db_->get_each([&count](std::span<const std::byte>, int,
                         std::span<const std::byte>) { ++count; });
  EXPECT_EQ(count, 0U);
}

TEST_F(DatabaseTest, SnapshotRepeatable)
{
  // check to make sure that if we take multiple full snapshots with
  // the last one spanning lsns that we can still recover properly.

  insert_n(kInsertions);
  remove_every_n(3);

  {
    auto sync_ret = db_->sync_and_snapshot(0);
    ASSERT_TRUE(sync_ret);
    auto &[lsn, snapshot_future] = *sync_ret;
    ASSERT_EQ(lsn, 1);
    DBStatus<void> ret = snapshot_future.get();
    ASSERT_TRUE(ret);
  }
  check_integrity();
  check_file_exists("0-1.snap");

  remove_every_n(1);
  insert_n(kInsertions);

  {
    auto sync_ret = db_->sync_and_snapshot(0);
    ASSERT_TRUE(sync_ret);
    auto &[lsn, snapshot_future] = *sync_ret;
    ASSERT_EQ(lsn, 2);
    DBStatus<void> ret = snapshot_future.get();
    ASSERT_TRUE(ret);
  }
  check_integrity();

  auto _ = dir_.unlink("0.log");
  _ = dir_.unlink("1.log");

  auto ret = open_db(2);
  ASSERT_TRUE(static_cast<bool>(ret));
  check_integrity();

  ret = open_db();
  ASSERT_TRUE(static_cast<bool>(ret));
  check_integrity();
}

TEST_F(DatabaseTest, SnapshotIncremental)
{
  insert_n(kInsertions);
  remove_every_n(3);

  {
    auto sync_ret = db_->sync_and_snapshot(0);
    ASSERT_TRUE(sync_ret);
    auto &[lsn, snapshot_future] = *sync_ret;
    EXPECT_EQ(lsn, 1);
    DBStatus<void> ret = snapshot_future.get();
    EXPECT_TRUE(ret);
  }

  using namespace std::chrono_literals;
  std::this_thread::sleep_for(10ms); // NOLINT(misc-include-cleaner)

  check_integrity();

  // ensure the checkpoint file exists
  check_file_exists("0-1.snap");

  // snapshot 0-1 okay, add more and sync, do incremental snapshot
  insert_n(kInsertions / 2);
  {
    auto sync_ret = db_->sync_and_snapshot(1);
    ASSERT_TRUE(sync_ret);
    auto &[lsn, snapshot_future] = *sync_ret;
    EXPECT_EQ(lsn, 2);
    DBStatus<void> ret = snapshot_future.get();
    EXPECT_TRUE(ret);
  }
  check_integrity();

  // ensure the checkpoint file exists
  check_file_exists("1-2.snap");
  // ensure we can recover from just snapshot files.
  ASSERT_TRUE(dir_.unlink("0.log"));

  // the DB should succeed when we restore from disk.
  auto ret = open_db();
  ASSERT_TRUE(static_cast<bool>(ret));

  check_integrity();
}

// Destroying the database with a snapshot in flight must await it: the
// snapshot thread reads the map and allocates loglets, so tearing those down
// under it is a use-after-free. The join also makes the snapshot durable.
TEST_F(DatabaseTest, SnapshotDestructorAwaitsCompletion)
{
  insert_n(kInsertions);

  auto sync_ret = db_->sync_and_snapshot(0);
  ASSERT_TRUE(sync_ret);

  // drop the database without waiting on the snapshot future.
  db_.reset();

  check_file_exists("0-1.snap");
  ASSERT_TRUE(static_cast<bool>(open_db()));
  check_integrity();
}

// Only one snapshot may run at a time (the map's mutation callback is a
// single slot); a second request while one is in flight returns kBusy, and a
// request after completion is admitted again.
TEST_F(DatabaseTest, SnapshotRejectsOverlapping)
{
  insert_n(kInsertions);

  auto first = db_->sync_and_snapshot(0);
  ASSERT_TRUE(first);
  auto &[lsn, snapshot_future] = *first;

  auto second = db_->sync_and_snapshot(0);
  if (second) {
    // Only admissible if the first snapshot had already finished.
    EXPECT_EQ(snapshot_future.wait_for(std::chrono::seconds::zero()),
              std::future_status::ready);
    EXPECT_TRUE(second->second.get());
  }
  else {
    EXPECT_EQ(second.error(), DBCode::kBusy);
  }

  EXPECT_TRUE(snapshot_future.get());

  // after completion the next snapshot is admitted.
  auto third = db_->sync_and_snapshot(0);
  ASSERT_TRUE(third);
  EXPECT_TRUE(third->second.get());
  check_integrity();
}

// Racing sync_and_snapshot() calls admit at most one snapshot at a time:
// losers return kBusy without syncing, and every admitted snapshot
// completes.
TEST_F(DatabaseTest, SnapshotConcurrentAdmission)
{
  insert_n(kInsertions);

  constexpr int kThreads = 8;
  std::atomic<int> busy{0};
  std::vector<std::future<DBStatus<void>>> futures;
  std::mutex futures_mutex;

  {
    std::vector<std::jthread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
      threads.emplace_back([this, &busy, &futures, &futures_mutex] {
        auto ret = db_->sync_and_snapshot(0);
        if (!ret) {
          EXPECT_EQ(ret.error(), DBCode::kBusy);
          busy.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        std::scoped_lock lk(futures_mutex);
        futures.push_back(std::move(ret->second));
      });
    }
  }

  EXPECT_EQ(busy.load() + futures.size(), kThreads);
  EXPECT_GE(futures.size(), 1U);
  for (auto &f : futures)
    EXPECT_TRUE(f.get());
  check_integrity();
}

// snapshot_recommended turns on once the WAL beyond snapshot coverage passes
// the floor, off when a snapshot covers it, and on again after another
// live-set's-worth of WAL accumulates.
TEST_F(DatabaseTest, SnapshotRecommendedTracksCoverage)
{
  // small WAL files so the floor (kDiskLogCleanupRatio files) is small.
  constexpr size_t kSmallFileThreshold = 64 * 1024;
  db_.reset();
  ASSERT_TRUE(dir_.unlink_all());
  ASSERT_TRUE(static_cast<bool>(
      open_db(std::numeric_limits<uint64_t>::max(), kSmallFileThreshold)));

  EXPECT_FALSE(db_->snapshot_recommended());

  // ~10 MiB of inserts, far past the 256 KiB floor.
  insert_n(kInsertions);
  ASSERT_TRUE(db_->sync());
  EXPECT_TRUE(db_->snapshot_recommended());

  // false whether the snapshot is still in flight or already covering.
  auto snap = db_->sync_and_snapshot(0);
  ASSERT_TRUE(snap);
  EXPECT_FALSE(db_->snapshot_recommended());
  ASSERT_TRUE(snap->second.get());
  EXPECT_FALSE(db_->snapshot_recommended());

  // a fresh live-set's-worth of WAL is not enough by itself: the threshold
  // is now the last snapshot's size, so overwrite the live set twice for a
  // deterministic margin.
  for (int round = 0; round < 2; ++round) {
    for (const auto &[key, value] : oracle_) {
      ASSERT_TRUE(db_->put(std::as_bytes(std::span(key)), 0,
                           std::as_bytes(std::span(value))));
    }
  }
  ASSERT_TRUE(db_->sync());
  EXPECT_TRUE(db_->snapshot_recommended());
}

// snapshot_recommended counts WAL that predates this process: after a
// restart with no snapshot on disk, the recovered WAL alone recommends one.
TEST_F(DatabaseTest, SnapshotRecommendedCountsRecoveredWal)
{
  constexpr size_t kSmallFileThreshold = 64 * 1024;
  db_.reset();
  ASSERT_TRUE(dir_.unlink_all());
  ASSERT_TRUE(static_cast<bool>(
      open_db(std::numeric_limits<uint64_t>::max(), kSmallFileThreshold)));

  insert_n(kInsertions);
  ASSERT_TRUE(db_->sync());

  // reopen: nothing has been written this incarnation, but the WAL on disk
  // is far past the floor and no snapshot covers it.
  ASSERT_TRUE(static_cast<bool>(
      open_db(std::numeric_limits<uint64_t>::max(), kSmallFileThreshold)));
  EXPECT_TRUE(db_->snapshot_recommended());

  auto snap = db_->sync_and_snapshot(0);
  ASSERT_TRUE(snap);
  ASSERT_TRUE(snap->second.get());
  EXPECT_FALSE(db_->snapshot_recommended());
  check_integrity();
}

TEST_F(DatabaseTest, SnapshotOngoingPuts)
{
  auto rand = rand_; // snapshot rng state.
  insert_n(kInsertions);
  check_integrity();

  // Take a snapshot of the oracle.
  std::unordered_map<std::string, std::string> backup(oracle_);
  auto sync_ret = db_->sync_and_snapshot(0);
  ASSERT_TRUE(sync_ret);
  auto &[_, snapshot_future] = *sync_ret;

  rand_ = rand; // restore rng state to try to get overwrites.
  std::jthread bg{[this] { insert_n(kInsertions); }};

  DBStatus<void> r = snapshot_future.get();
  ASSERT_TRUE(r);

  bg.join();
  check_integrity();

  EXPECT_TRUE(dir_.unlink("0.log"));

  auto ret = open_db();
  EXPECT_TRUE(static_cast<bool>(ret));

  // Restore oracle to the moment before the snapshot start.
  std::exchange(oracle_, backup);
  check_integrity();
}

TEST_F(DatabaseTest, SnapshotOngoingRemoves)
{
  insert_n(kInsertions);
  check_integrity();

  // Take a snapshot of the oracle.
  std::unordered_map<std::string, std::string> backup{oracle_};
  auto sync_ret = db_->sync_and_snapshot(0);
  ASSERT_TRUE(sync_ret);
  auto &[_, snapshot_future] = *sync_ret;

  std::jthread bg{[this] { remove_every_n(1); }};

  DBStatus<void> r = snapshot_future.get();
  ASSERT_TRUE(r);

  bg.join();
  check_integrity();

  EXPECT_TRUE(dir_.unlink("0.log"));

  auto ret = open_db();
  EXPECT_TRUE(static_cast<bool>(ret));

  // Restore oracle to the moment before the snapshot start.
  std::exchange(oracle_, backup);
  check_integrity();
}

// ensure that recovery uses both snapshots and wal files together to recover.
TEST_F(DatabaseTest, RecoverFromSnapshotAndLog)
{
  uint64_t lsn = 0;

  // wal contains 1 record with lsn 0 and 1 record with lsn 1.
  sync_n(2, lsn);
  check_file_exists("0.log");
  // 1.log doesn't yet exist because sync() doesn't create a new
  // log file unless the log file is over a certain size.

  // add a record in lsn 2.
  insert_n(1);

  // snapshot all three records.
  auto r = db_->sync_and_snapshot(0);
  ASSERT_TRUE(r);
  lsn = r->first;
  ASSERT_EQ(lsn, 3);
  DBStatus<void> ret = r->second.get();
  ASSERT_TRUE(ret);

  // make sure the db wasn't affected.
  check_integrity();

  // add a new record in lsn 3 and sync it.
  insert_n(1);
  sync_n(4, lsn);

  // record and ensure all 4 records are recovered.
  ret = open_db();
  ASSERT_TRUE(static_cast<bool>(ret));
  check_integrity();
}

TEST_F(DatabaseTest, RecoverFromIncrementalSnapshots)
{
  uint64_t lsn = 0;

  // wal contains 1 record with lsn 0 and 1 record with lsn 1.
  sync_n(2, lsn);
  check_file_exists("0.log");
  // 1.log doesn't yet exist because sync() doesn't create a new
  // log file unless the log file is over a certain size.

  // snapshot the two records
  auto r = db_->sync_and_snapshot(0);
  ASSERT_TRUE(r);
  lsn = r->first;
  ASSERT_EQ(lsn, 3);
  DBStatus<void> ret = r->second.get();
  ASSERT_TRUE(ret);

  // add a record in lsn 2.
  sync_n(3, lsn);

  // incremental snapshot that includes the new record
  r = db_->sync_and_snapshot(3);
  ASSERT_TRUE(r);
  lsn = r->first;
  ASSERT_EQ(lsn, 4);
  ret = r->second.get();
  ASSERT_TRUE(ret);

  // add a record in lsn 4 that is in WAL only.
  sync_n(5, lsn);

  // make sure the db wasn't affected.
  check_integrity();

  // record and ensure all records are recovered.
  ret = open_db();
  ASSERT_TRUE(static_cast<bool>(ret));
  check_integrity();
}

TEST_F(DatabaseTest, RecoverSkipsUncommittedLSNs)
{
  // This tests a specific case. In it, one record is synced and a second
  // record is added, both in the same WAL file. Then, the db is recovered,
  // which should only recover the first record. Then, a new record is
  // added/synced, which should be written to a new WAL file with a higher lsn
  // name. Then, the db is recovered. The db should recover even though there
  // are uncommitted entries in the middle of the log so long as the second
  // file's commit record has the same lsn as the records that were skipped in
  // the first file.

  uint64_t lsn = 0;

  // commit one record in lsn 0 and one in lsn 1
  sync_n(2, lsn);
  // commit one record in lsn 2 and one in lsn 3
  sync_n(3, lsn);
  auto oracle = oracle_;
  sync_n(4, lsn);

  check_file_exists("0.log");
  wait_for_deletion("1.log");
  wait_for_deletion("2.log");
  wait_for_deletion("3.log");

  // remove lsn 3 commit record from end of 0.log to "uncommit" lsn 3.
  {
    ErrnoStatus<File> f = dir_.openat("0.log", O_WRONLY | O_APPEND);
    ASSERT_TRUE(f);
    auto len = f->lseek(0, SEEK_END); // NOLINT(misc-include-cleaner)
    ASSERT_TRUE(len);
    auto r = f->ftruncate(*len - (sizeof(ItemHeader) * 2));
    ASSERT_TRUE(r);
    lsn--;
  }

  DBStatus<void> ret = open_db();
  ASSERT_TRUE(static_cast<bool>(ret));

  // reset oracle to state at end of lsn 1 commit.
  oracle_ = oracle;
  check_integrity();

  // add 1 record with lsn 3
  sync_n(4, lsn);
  wait_for_deletion("1.log");
  wait_for_deletion("2.log");
  check_file_exists("3.log");

  ret = open_db();
  ASSERT_TRUE(static_cast<bool>(ret));

  check_integrity();
}

TEST_F(DatabaseTest, DiskCleanup)
{
  constexpr uint64_t kInfTargetLSN = std::numeric_limits<uint64_t>::max();
  constexpr size_t kDiskLogFileSize = 1 * 1024 * 1024; // 1 MB
  constexpr size_t kItemSize = kKeySize + kValueSize;
  constexpr size_t kEntriesPerLogFile = (2 * kDiskLogFileSize) / kItemSize;
  constexpr size_t kBatchSize = 1024;
  constexpr size_t kBatches = kEntriesPerLogFile / kBatchSize;

  // reset db to use much smaller log file sizes so test runs quickly.
  db_.reset();
  ASSERT_TRUE(dir_.unlink_all());
  DBStatus<void> ret = open_db(kInfTargetLSN, kDiskLogFileSize);
  ASSERT_TRUE(ret);

  uint64_t lsn = 0;

  auto fill_file_and_sync = [this, &lsn](size_t n_syncs) {
    for (; lsn < n_syncs; lsn++) {
      // doing in batches controls heap size for the test while growing the log.
      for (size_t b = 0; b < kBatches; b++) {
        insert_n(kBatchSize);
        remove_every_n(1);
      }

      if (lsn > 0)
        check_file_exists(std::format("{}.log", lsn - 1));

      DBStatus<uint64_t> r = db_->sync();
      ASSERT_TRUE(r);
      ASSERT_EQ(*r, lsn + 1);
    }
  };

  // create enough log files that we exceed the cleaning threshold. The ASSERTs
  // inside fill_file_and_sync only return from the lambda, so the fatal failure
  // has to be re-checked here; otherwise a failing sync() lets the test run on
  // and dereference an errored sync_and_snapshot() result below (#3206).
  ASSERT_NO_FATAL_FAILURE(fill_file_and_sync(2));

  ASSERT_NO_FATAL_FAILURE(check_file_exists("0.log"));
  ASSERT_NO_FATAL_FAILURE(check_file_exists("1.log"));

  // manually trigger a snapshot so some of the wal files become redundant.
  auto sync_ret = db_->sync_and_snapshot(0);
  ASSERT_TRUE(sync_ret);
  auto &[new_lsn, snapshot_future] = *sync_ret;
  EXPECT_EQ(new_lsn, 3);
  DBStatus<void> snap_ret = snapshot_future.get();
  EXPECT_TRUE(snap_ret);

  // all but the newest wal file should get cleaned up eventually.
  wait_for_deletion("0.log");
  wait_for_deletion("1.log");
  check_file_exists("2.log");

  ret = open_db(kInfTargetLSN, kDiskLogFileSize);
  ASSERT_TRUE(static_cast<bool>(ret));
  check_integrity();
}

// IncrementalSnapshotAfterReopenRejectsGap
//
// After reopen, sync() returns an LSN that exceeds the snapshot coverage
// (e.g., the prior snapshot covers 0-1 but sync returns 2). Using that LSN
// as begin_lsn for sync_and_snapshot would create a gap in snapshot coverage
// that recovery cannot bridge. sync_and_snapshot must reject this.
TEST_F(DatabaseTest, IncrementalSnapshotAfterReopenRejectsGap)
{
  // Step 1: snapshot the empty database. Snapshot covers LSN 0-1.
  auto snap1 = db_->sync_and_snapshot(0);
  ASSERT_TRUE(snap1.has_value());
  auto &[lsn1, future1] = *snap1;
  ASSERT_TRUE(future1.get().has_value());

  // Step 2: sync + close + reopen.
  auto sync1 = db_->sync();
  ASSERT_TRUE(sync1.has_value());
  uint64_t last_lsn = *sync1; // LSN 2, beyond snapshot coverage (1).
  db_.reset();
  auto ret = open_db();
  ASSERT_TRUE(static_cast<bool>(ret));
  check_integrity();

  // Step 3: insert one item.
  std::string key(kKeySize, 'A');
  std::string value(kValueSize, 'B');
  auto put_ret = db_->put(std::as_bytes(std::span(key)), 0,
                          std::as_bytes(std::span(value)));
  ASSERT_TRUE(put_ret.has_value());
  oracle_[key] = value;

  // Step 4: sync_and_snapshot(last_lsn) should be rejected: last_lsn (2)
  // exceeds the snapshot coverage (1), which would create an unrecoverable gap.
  auto snap2 = db_->sync_and_snapshot(last_lsn);
  ASSERT_FALSE(snap2.has_value())
      << "sync_and_snapshot should reject begin_lsn that creates a gap";

  // Step 5: Using begin_lsn=0 (full snapshot) should succeed.
  auto snap3 = db_->sync_and_snapshot(0);
  ASSERT_TRUE(snap3.has_value());
  auto &[lsn3, future3] = *snap3;
  ASSERT_TRUE(future3.get().has_value());

  // Step 6: sync + close + reopen and verify. Data is preserved.
  auto sync3 = db_->sync();
  ASSERT_TRUE(sync3.has_value());
  db_.reset();
  ret = open_db();
  ASSERT_TRUE(static_cast<bool>(ret));
  check_integrity();
}

// Regression for #1605: the recovery skip path used the unpadded
// key_len + value_len, but the writer pads kNormal/kTombstone records to
// alignof(ItemHeader). After a snapshot covers a misaligned record, recovery
// reads the next header from inside that padding and reports kCorruption.
TEST_F(DatabaseTest, RecoverySkipAlignsPaddedRecord)
{
  constexpr uint64_t kInfTargetLSN = std::numeric_limits<uint64_t>::max();
  constexpr size_t kRolloverAfterFirstRecordBytes = 31;

  db_.reset();
  ASSERT_TRUE(dir_.unlink_all());
  DBStatus<void> ret = open_db(kInfTargetLSN, kRolloverAfterFirstRecordBytes);
  ASSERT_TRUE(ret);

  std::string odd_key = "abcde";
  std::string empty_value;
  // key_len + value_len must be unaligned for the bug to bite.
  ASSERT_NE((odd_key.size() + empty_value.size()) % alignof(ItemHeader), 0U);

  DBStatus<void> put_ret = db_->put(std::as_bytes(std::span(odd_key)), 0,
                                    std::as_bytes(std::span(empty_value)));
  ASSERT_TRUE(put_ret);

  auto snap = db_->sync_and_snapshot(0);
  ASSERT_TRUE(snap);
  ASSERT_EQ(snap->first, 1);
  ASSERT_TRUE(snap->second.get());
  check_file_exists("0-1.snap");
  check_file_exists("0.log");

  std::string next_key = "next-key";
  std::string next_value = "still reachable";
  put_ret = db_->put(std::as_bytes(std::span(next_key)), 0,
                     std::as_bytes(std::span(next_value)));
  ASSERT_TRUE(put_ret);
  DBStatus<uint64_t> lsn = db_->sync();
  ASSERT_TRUE(lsn);
  ASSERT_EQ(*lsn, 2);
  check_file_exists("1.log");

  db_.reset();

  // Pre-fix: 0.log's misaligned record desynced the reader and recovery
  // failed with kCorruption. Post-fix: recovery succeeds and both records
  // are observable.
  ret = open_db(kInfTargetLSN, kRolloverAfterFirstRecordBytes);
  ASSERT_TRUE(static_cast<bool>(ret));

  DBStatus<DBItem> got_odd = db_->get(std::as_bytes(std::span(odd_key)));
  ASSERT_TRUE(got_odd);
  EXPECT_EQ(got_odd->value.size(), 0U);

  DBStatus<DBItem> got_next = db_->get(std::as_bytes(std::span(next_key)));
  ASSERT_TRUE(got_next);
  EXPECT_EQ(to_string(got_next->value), next_value);
}

// Recovery writes into the map via ScalableMap::apply_change and grows it via
// prepare_expand/do_expand while the background compactor relocates items
// through modify_locked. The pre-fix code made apply_change lockless (#2025)
// and let prepare_expand reallocate buckets_ without excluding the compactor's
// in-flight bucket pointer (#2026), both data races. These tests drive those
// operations concurrently with a deliberately tiny bucket table so expansion
// fires after only a handful of inserts; under TSAN/ASAN the pre-fix code
// reports a race/use-after-free and the fixed code is clean and correct.
TEST(ScalableMapRecoveryConcurrency, ApplyChangeAndExpandRaceCompactor)
{
  using enum ItemStorage;

  // 4 buckets / 4 mutexes: prepare_expand fires once size() reaches 8, so a few
  // hundred keys drive many expansions concurrently with compaction.
  constexpr int kMapMutexOrder = 2;
  constexpr int kMapBucketOrder = 2;
  constexpr size_t kKeys = 3000;
  constexpr size_t kRounds = 60;
  // Generous heap so alloc() never reaches the low-mem path (our observer is a
  // no-op); loglets still fill and roll over to the compactor naturally as
  // items are re-allocated, so compaction has real work.
  const size_t heap = 128 * kLogletRegionSize;

  ErrnoStatus<Directory> dir = Directory::open_temporary();
  ASSERT_TRUE(static_cast<bool>(dir));
  MapStack s(*dir, heap, kMapMutexOrder, kMapBucketOrder);

  // Compactor thread: relocate live items until recovery completes.
  std::atomic<bool> done{false};
  std::thread compactor([&] {
    while (!done.load(std::memory_order_relaxed)) {
      s.ia.compact(1.0F);
      // Pause between passes: compact() is heavyweight (pool fan-out + stats
      // logging), and a handful of relocations per pass is enough to overlap
      // recovery's writes.
      std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    s.ia.compact(1.0F);
  });

  // Oracle of the final value for each live key.
  std::unordered_map<std::string, std::string> oracle;

  // A source loglet holds the WAL-style records fed to apply_change.
  // apply_change copies each record into the map, so the source loglet can be
  // discarded and replaced once it fills.
  UniqueLoglet src = make_unique_loglet(*s.la, LogletMode::kMemoryItems);
  uint64_t lsn = 0;

  auto fresh_record = [&](ItemStorage storage, size_t key_len,
                          size_t val_len) -> ItemHeader * {
    ItemHeader *rec = src->alloc(storage, /*type=*/0, key_len, val_len);
    if (rec == nullptr) {
      src = make_unique_loglet(*s.la, LogletMode::kMemoryItems);
      rec = src->alloc(storage, /*type=*/0, key_len, val_len);
    }
    return rec;
  };

  auto apply_put = [&](const std::string &key, const std::string &val) {
    ItemHeader *rec = fresh_record(kNormal, key.size(), val.size());
    ASSERT_NE(rec, nullptr);
    std::ranges::copy(std::as_bytes(std::span(key)), rec->get_key().begin());
    std::ranges::copy(std::as_bytes(std::span(val)), rec->get_value().begin());
    rec->lsn = ++lsn;
    ASSERT_TRUE(static_cast<bool>(s.map.apply_change(rec)));
  };

  auto apply_remove = [&](const std::string &key) {
    ItemHeader *rec = fresh_record(kTombstone, key.size(), 0);
    ASSERT_NE(rec, nullptr);
    std::ranges::copy(std::as_bytes(std::span(key)), rec->get_key().begin());
    rec->lsn = ++lsn;
    ASSERT_TRUE(static_cast<bool>(s.map.apply_change(rec)));
  };

  size_t applied = 0;
  auto maybe_expand = [&] {
    // Mimic recovery expanding between batches.
    if (++applied % 16 == 0 && s.map.prepare_expand())
      s.map.do_expand();
  };

  // Workload: insert "permanent" keys that are never modified, plus a rolling
  // window of unique "filler" keys that are inserted and then removed exactly
  // once. Net size grows (driving prepare_expand) while the filler removals
  // create dead space (driving compaction), so apply_change, prepare_expand,
  // and the compactor overlap throughout. Crucially no key is ever overwritten
  // or removed-then-reinserted, so the compactor never relocates an item whose
  // key was concurrently re-pointed (the separate compactor-identity hazard
  // handled by compact_one's *hptr==src_item check): a permanent key's item is
  // never replaced, and a removed filler key simply disappears.
  const size_t kPermanent = kKeys;
  const size_t per_round = (kPermanent / kRounds) + 1;
  constexpr size_t kFillersPerRound = 64;
  uint64_t filler_uid = 0;
  size_t next_perm = 0;
  std::vector<std::string> live_fillers;

  for (size_t r = 0; r < kRounds; ++r) {
    // Grow the map with fresh permanent keys.
    for (size_t j = 0; j < per_round && next_perm < kPermanent;
         ++j, ++next_perm) {
      const std::string key = std::format("perm-{:08}", next_perm);
      std::string val = make_value(next_perm, 1400 + ((r % 3) * 64));
      apply_put(key, val);
      oracle.emplace(key, std::move(val));
      maybe_expand();
    }

    // Remove the previous round's fillers (pure deletes -> dead space).
    for (const std::string &fk : live_fillers) {
      apply_remove(fk);
      maybe_expand();
    }
    live_fillers.clear();

    // Insert this round's fillers (unique keys, removed next round).
    for (size_t j = 0; j < kFillersPerRound; ++j) {
      std::string key = std::format("fill-{:012}", filler_uid++);
      apply_put(key, make_value(filler_uid, 1300 + ((j % 4) * 96)));
      live_fillers.push_back(std::move(key));
      maybe_expand();
    }
  }

  // Drop any remaining fillers so only permanents remain.
  for (const std::string &fk : live_fillers)
    apply_remove(fk);

  done.store(true, std::memory_order_relaxed);
  compactor.join();

  // Finish any pending expansion now that nothing runs concurrently.
  while (s.map.prepare_expand())
    s.map.do_expand();

  // The map must contain exactly the oracle's key/value pairs.
  std::unordered_map<std::string, std::string> found;
  s.map.for_each([&](ItemHeader *h) {
    std::span<std::byte> k = h->get_key();
    std::span<std::byte> v = h->get_value();
    auto [it, inserted] = found.emplace(
        std::string(reinterpret_cast<const char *>(k.data()), k.size()),
        std::string(reinterpret_cast<const char *>(v.data()), v.size()));
    EXPECT_TRUE(inserted) << "duplicate key in map";
  });

  EXPECT_EQ(found, oracle);
}

// #2026, deterministically: prepare_expand() reallocates buckets_, which
// invalidates any ItemHeader** a thread obtained from acquire_bucket(). The
// compactor holds exactly such a pointer inside its modify_locked() callback.
// This test holds a bucket pointer via modify_locked() (the same mechanism)
// while another thread calls prepare_expand(); the all-mutex barrier must make
// the resize wait until the pointer is released. Without the barrier the resize
// runs underneath the held pointer and dereferencing it is a heap-use-after-
// free (ASAN) / data race (TSAN). The unconditional sleep makes the window
// reliable rather than probabilistic.
TEST(ScalableMapRecoveryConcurrency, PrepareExpandWaitsForBucketHolders)
{
  using enum ItemStorage;

  constexpr int kMapMutexOrder = 2;
  constexpr int kMapBucketOrder = 2; // 4 buckets
  const size_t heap = 16 * kLogletRegionSize;

  ErrnoStatus<Directory> dir = Directory::open_temporary();
  ASSERT_TRUE(static_cast<bool>(dir));
  MapStack s(*dir, heap, kMapMutexOrder, kMapBucketOrder);

  // Insert keys without expanding so the table stays at 4 buckets; a later
  // prepare_expand() will then reallocate it (size 32 -> 32 buckets).
  UniqueLoglet src = make_unique_loglet(*s.la, LogletMode::kMemoryItems);
  std::string probe_key;
  for (int i = 0; i < 32; ++i) {
    const std::string key = std::format("k-{:04}", i);
    const std::string val = make_value(i, 32);
    ItemHeader *rec = src->alloc(kNormal, /*type=*/0, key.size(), val.size());
    ASSERT_NE(rec, nullptr);
    std::ranges::copy(std::as_bytes(std::span(key)), rec->get_key().begin());
    std::ranges::copy(std::as_bytes(std::span(val)), rec->get_value().begin());
    rec->lsn = static_cast<uint64_t>(i) + 1;
    ASSERT_TRUE(static_cast<bool>(s.map.apply_change(rec)));
    if (i == 0)
      probe_key = key;
  }

  std::atomic<bool> holding{false};
  std::atomic<bool> may_release{false};

  // Holder: own a bucket pointer (and its mutex) via modify_locked, then read
  // through it after a concurrent resize may have run.
  std::thread holder([&] {
    bool found = s.map.modify_locked(
        std::as_bytes(std::span(probe_key)), [&](ItemHeader **hptr, size_t) {
          holding.store(true, std::memory_order_release);
          while (!may_release.load(std::memory_order_acquire))
            std::this_thread::yield();
          // Dereference the held bucket slot. If prepare_expand() reallocated
          // buckets_ underneath us this touches freed memory.
          ItemHeader *head = *hptr;
          EXPECT_NE(head, nullptr);
        });
    EXPECT_TRUE(found);
  });

  while (!holding.load(std::memory_order_acquire))
    std::this_thread::yield();

  // Attempt the resize while the holder owns a bucket pointer. With the barrier
  // this blocks until the holder releases; without it, it reallocates now.
  std::thread resizer([&] {
    if (s.map.prepare_expand())
      s.map.do_expand();
  });

  // Let the resizer (try to) reallocate before the holder dereferences.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  may_release.store(true, std::memory_order_release);

  holder.join();
  resizer.join();
}

// A pass must fit in the reserved loglets when nothing else is free, whatever
// the host's core count; workers free their sources as they go (#4891).
class CompactionReserveTest : public testing::TestWithParam<size_t> {};

TEST_P(CompactionReserveTest, PassFitsInReservedLoglets)
{
  const size_t threads = GetParam();
  ErrnoStatus<Directory> dir = Directory::open_temporary();
  ASSERT_TRUE(static_cast<bool>(dir));
  CompactionUnderPressure p(*dir, threads);
  ASSERT_NO_FATAL_FAILURE(p.fill());
  ASSERT_EQ(p.free_loglets(), threads);

  // Half of each source is dead, so the pass must give loglets back.
  EXPECT_GT(p.stack().ia.compact(1.0F), 0U);
  EXPECT_GT(p.free_loglets(), threads);
  p.check_contents();

  // A second pass starts with partly filled destinations and nothing to
  // reclaim; it must fit as well.
  p.stack().ia.compact(1.0F);
  p.check_contents();
}

INSTANTIATE_TEST_SUITE_P(Threads, CompactionReserveTest,
                         testing::Values(1, 2, 3));

// A remove can run while the compactor frees the loglet that holds the removed
// item; it must leave nothing behind in the freed loglet (#4891).
TEST(Compaction, RemovesDuringPassLeaveFreedLogletsEmpty)
{
  using enum ItemStorage;
  ErrnoStatus<Directory> dir = Directory::open_temporary();
  ASSERT_TRUE(static_cast<bool>(dir));
  MapStack s(*dir, 24 * kLogletRegionSize, /*mutex_order=*/12,
             /*bucket_order=*/12, /*compaction_threads=*/1);
  auto apply = [&s](ItemStorage storage, const std::string &key,
                    const std::string &val, uint64_t lsn) {
    alignas(ItemHeader) std::array<std::byte, 2048> buf;
    auto *rec = new (buf.data())
        ItemHeader(storage, /*type=*/0, static_cast<uint16_t>(key.size()),
                   static_cast<uint32_t>(val.size()));
    std::ranges::copy(std::as_bytes(std::span(key)), rec->get_key().begin());
    std::ranges::copy(std::as_bytes(std::span(val)), rec->get_value().begin());
    rec->lsn = lsn;
    ASSERT_TRUE(static_cast<bool>(s.map.apply_change(rec)));
  };

  // Fill four loglets. An item is 1440 bytes, a multiple of the alignment.
  const size_t before = s.la->usage_stats().free;
  std::vector<std::string> keys;
  uint64_t lsn = 0;
  for (uint64_t i = 0; before - s.la->usage_stats().free < 5; ++i) {
    keys.push_back(std::format("key-{:08}", i));
    ASSERT_NO_FATAL_FAILURE(
        apply(kNormal, keys.back(), make_value(i, 1404), ++lsn));
  }

  // Remove everything while the compactor frees the loglets underneath.
  std::atomic<bool> done{false};
  std::thread compactor([&] {
    while (!done.load(std::memory_order_relaxed))
      s.ia.compact(1.0F);
    s.ia.compact(1.0F);
  });
  for (const std::string &key : keys)
    ASSERT_NO_FATAL_FAILURE(apply(kTombstone, key, {}, ++lsn));
  done.store(true, std::memory_order_relaxed);
  compactor.join();

  std::vector<UniqueLoglet> free_loglets;
  while (s.la->usage_stats().free > 0) {
    free_loglets.emplace_back(
        make_unique_loglet(*s.la, LogletMode::kMemoryItems, true));
    ASSERT_TRUE(static_cast<bool>(free_loglets.back()));
    EXPECT_EQ(free_loglets.back()->size(), 0U);
    EXPECT_EQ(free_loglets.back()->live_size(), 0U);
  }
}

// The reserved path does not wait, so with an empty free list it must stop
// rather than pop the list, in Release builds too (#4891).
TEST(LogletDeathTest, ReservedAllocStopsWhenEmpty)
{
  auto allocator = LogletAllocator::create(2 * kLogletRegionSize, 1, [] {});
  ASSERT_NE(allocator, nullptr);
  UniqueLoglet a = make_unique_loglet(*allocator, LogletMode::kMemoryItems);
  ASSERT_TRUE(static_cast<bool>(a));
  UniqueLoglet b =
      make_unique_loglet(*allocator, LogletMode::kMemoryItems, true);
  ASSERT_TRUE(static_cast<bool>(b));
  X23_EXPECT_DEATH(allocator->alloc(LogletMode::kMemoryItems, true),
                   "CHECK FAILED");
}

TEST(Loglet, CloneZeroesNextSlot)
{
  auto allocator = LogletAllocator::create(2 * kLogletRegionSize, 1, [] {});
  ASSERT_NE(allocator, nullptr);
  UniqueLoglet ll = make_unique_loglet(*allocator, LogletMode::kDiskBuffer);
  ASSERT_TRUE(ll);

  // Recovery clones headers rebuilt from disk into the checksummed buffer
  // (#2975). A live pointer stands in for a nullptr whose object
  // representation is not all zero.
  ItemHeader src(ItemStorage::kNormal, /*type=*/7, /*key_len=*/3,
                 /*value_len=*/5);
  src.next = &src;

  ItemHeader *dst = ll->clone(&src);
  ASSERT_NE(dst, nullptr);
  std::span<const std::byte> next_slot =
      std::as_bytes(std::span(dst, 1)).subspan(offsetof(ItemHeader, next));
  EXPECT_EQ(next_slot.size(), sizeof(ItemHeader *));
  EXPECT_TRUE(std::ranges::all_of(next_slot, [](std::byte b) {
    return b == std::byte{0};
  }));
}

// Recovery must reject a snapshot commit LSN outside the filename range
// (#4229).
TEST_F(DatabaseTest, RecoveryRejectsSnapshotCommitLsnWrap)
{
  const std::string key = "existing-key";
  const std::string value = "existing-value";
  ASSERT_TRUE(db_->put(std::as_bytes(std::span(key)), 0,
                       std::as_bytes(std::span(value))));

  auto snapshot = db_->sync_and_snapshot(0);
  ASSERT_TRUE(snapshot);
  auto &[end_lsn, snapshot_future] = *snapshot;
  ASSERT_EQ(end_lsn, 1);
  ASSERT_TRUE(snapshot_future.get());
  db_.reset();

  // Drop the WAL so only the snapshot drives recovery, then set its commit LSN
  // to UINT64_MAX so the successor wraps to zero.
  ASSERT_TRUE(static_cast<bool>(dir_.unlink("0.log")));
  ASSERT_NO_FATAL_FAILURE(
      tamper_snapshot_commit_lsn(dir_, "0-1.snap",
                                 std::numeric_limits<uint64_t>::max()));

  const size_t heap_size =
      Database::estimate_heap_size(kInsertions * 2, kKeySize, kValueSize);
  DBStatus<uint64_t> checked = Database::check(dir_.get_path(), heap_size);
  ASSERT_FALSE(static_cast<bool>(checked));
  EXPECT_EQ(checked.error(), DBCode::kCorruption);
}

// Expansion is checked once per bucket_count() records, so the final check
// after the last commit must still size the map (#5002). With a leading 3-key
// commit, the last amortized check here falls at 513 keys.
TEST_F(DatabaseTest, RecoveryExpandsMapAfterLastCommit)
{
  constexpr size_t kKeys = 1024;
  for (size_t i = 0; i < kKeys; ++i) {
    const std::string key = std::format("key-{:04}", i);
    ASSERT_TRUE(db_->put(std::as_bytes(std::span(key)), 0,
                         std::as_bytes(std::span(key))));
    if (i >= 2) {
      ASSERT_TRUE(static_cast<bool>(db_->sync()));
    }
  }
  db_.reset();

  ErrnoStatus<Directory> scratch = Directory::open_temporary();
  ASSERT_TRUE(static_cast<bool>(scratch));
  MapStack s(*scratch, 16 * kLogletRegionSize, /*mutex_order=*/0,
             /*bucket_order=*/0);
  DiskReader reader(*s.la, s.map);
  ASSERT_TRUE(static_cast<bool>(reader.load(dir_)));
  EXPECT_EQ(s.map.size(), kKeys);
  EXPECT_EQ(s.map.bucket_count(), kKeys);
}

// A canonical "0-0.snap" wraps its cursor to zero, so recovery must reject it
// (#4229).
TEST_F(DatabaseTest, RecoveryRejectsZeroEndedSnapshot)
{
  const std::string key = "existing-key";
  const std::string value = "existing-value";
  ASSERT_TRUE(db_->put(std::as_bytes(std::span(key)), 0,
                       std::as_bytes(std::span(value))));

  auto snapshot = db_->sync_and_snapshot(0);
  ASSERT_TRUE(snapshot);
  ASSERT_TRUE(std::get<1>(*snapshot).get());
  db_.reset();

  // Rename the real snapshot to "0-0.snap" and give it the commit LSN the
  // wrapped end_lsn (0 - 1) would carry.
  ASSERT_TRUE(static_cast<bool>(dir_.unlink("0.log")));
  ASSERT_TRUE(static_cast<bool>(dir_.rename("0-1.snap", "0-0.snap")));
  ASSERT_NO_FATAL_FAILURE(
      tamper_snapshot_commit_lsn(dir_, "0-0.snap",
                                 std::numeric_limits<uint64_t>::max()));

  const size_t heap_size =
      Database::estimate_heap_size(kInsertions * 2, kKeySize, kValueSize);
  DBStatus<uint64_t> checked = Database::check(dir_.get_path(), heap_size);
  ASSERT_FALSE(static_cast<bool>(checked));
  EXPECT_EQ(checked.error(), DBCode::kCorruption);
}

} // namespace hogd

int
main(int argc, char *argv[])
{
  int ret = hogd::hogd_init(argc, argv, false);
  if (ret)
    return ret;
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
