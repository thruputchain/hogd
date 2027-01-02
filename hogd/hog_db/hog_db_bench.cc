// hog_db_bench.cc - benchmarks for hog_db

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <bit>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <print>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <getopt.h> // NOLINT(misc-include-cleaner)

#include "consensus.hh"
#include "header.hh"
#include "hogd/base/bits.h"
#include "hogd/base/compiler.h"
#include "hogd/base/log.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/base/xdr_util.h"
#include "hogd/hog_db/auth_change_subscription_manager.h"
#include "hogd/hog_db/background_commit_worker.h"
#include "hogd/hog_db/block_tx.h"
#include "hogd/hog_db/change_set.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/invoke_tx.h"
#include "hogd/hog_db/rust_ramdb.h"
#include "hogd/hog_db/status.h"
#include "hogd/init.h"
#include "hogd/ramdb/constants.h"
#include "hogd/ramdb/db.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "retrocausal_queue.hh"
#include "rpc_types.hh"
#include "storage_item.hh"
#include "transaction.hh"
#include "types.hh"

namespace hogd {

namespace {

constexpr int128_t kDefaultBalance = 100;

// config parameter: location to store ramdb.
std::string db_path;
RamdbBackend storage_engine = RamdbBackend::kCpp;
size_t heap_bytes_override = 0;
size_t num_blocks = 1;

void
fail(HogDbError err)
{
  panic("Unexpected error: {}", err);
}

// Returns the number of buckets of size `bucket_size` needed to hold `n` items.
constexpr size_t
bucket_count(size_t n, size_t bucket_size)
{
  return (n + bucket_size - 1) / bucket_size;
}

// measure returns the execution time of fn in seconds (as a double)
double
measure(auto &&fn)
{
  using clock = std::chrono::high_resolution_clock;
  clock::time_point start = clock::now();
  std::forward<decltype(fn)>(fn)();
  clock::time_point end = clock::now();
  return std::chrono::duration<double>(end - start).count();
}

struct Payment {
  ItemKey src;
  ItemKey dst;
  int128_t amount;
  std::optional<Uniquifier> uniquifier;
};

class Benchmark {
public:
  static std::unique_ptr<Benchmark>
  make_one_to_many_payments_benchmark(size_t n, int workers, bool use_nonces,
                                      bool db_hash);
  static std::unique_ptr<Benchmark>
  make_many_to_one_payments_benchmark(size_t n, int workers, bool use_nonces,
                                      bool db_hash);
  static std::unique_ptr<Benchmark>
  make_round_robin_payments_benchmark(size_t n, int workers, bool use_nonces,
                                      bool db_hash);
  static std::unique_ptr<Benchmark> make_new_storage_benchmark(size_t n,
                                                               int workers,
                                                               bool use_nonces,
                                                               bool db_hash);

  Benchmark(HogDbDAO db, int workers, bool compute_db_hash,
            std::vector<Payment> &&ops)
    : db_(std::move(db)), workers_(workers), ops_(std::move(ops)),
      compute_db_hash_(compute_db_hash)
  {}
  ~Benchmark() = default;

  // run executes the benchmark. This function can be timed directly to measure
  // performance.
  void run();

private:
  HogDbDAO db_;
  WorkerPool workers_;
  std::vector<Payment> ops_;
  AuthChangeSubscriptionManager subscription_manager_;
  bool compute_db_hash_;

  StorageCostModel cost_model_{StorageCostModel::default_cost_model()};
};

namespace {

constexpr ItemKey
make_key(size_t addr, size_t item)
{
  return make_item_key(make_address(addr), item);
}

constexpr std::optional<Uniquifier>
maybe_uniquifier(BlockHeight height, uint64_t nonce, bool use_nonces)
{
  if (!use_nonces)
    return std::nullopt;
  return Uniquifier{.block_expiry_height = height, .nonce = nonce};
}

std::string
proc_mem_summary()
{
#ifdef __linux__
  std::ifstream f("/proc/self/status");
  if (!f)
    return {};
  std::string line, vm_size = "?", vm_rss = "?";
  while (std::getline(f, line)) {
    if (line.starts_with("VmSize:")) {
      vm_size = line.substr(7);
    }
    else if (line.starts_with("VmRSS:")) {
      vm_rss = line.substr(6);
    }
  }
  auto trim = [](const std::string &s) {
    size_t a = s.find_first_not_of(" \t");
    size_t b = s.find_last_not_of(" \t");
    return a == std::string::npos ? std::string("?") : s.substr(a, b - a + 1);
  };
  return std::format(" VmSize={} VmRSS={}", trim(vm_size), trim(vm_rss));
#else
  return {};
#endif
}

HogDbDAO
open_ramdb(size_t n)
{
  // estimate size based on 1 x nnint128 and 1 x account_balance per account
  size_t heap_size =
      Database::estimate_heap_size(n * 2, sizeof(ItemKey), sizeof(int128_t));
  // heap should be large enough to avoid compaction.
  heap_size *= 8;
  if (heap_bytes_override > 0) {
    heap_size = heap_bytes_override;
  }

  int bucket_order = std::countr_zero(std::bit_floor(n));
  HogDbStatus<RAMDB> db = RAMDB::open(db_path, heap_size, bucket_order,
                                      kDiskLogFileThreshold, storage_engine);
  if (!db)
    fail(db.error());
  return HogDbDAO(std::move(*db));
}

void
populate_account_balances(HogDbDAO &db, size_t n,
                          int128_t val = kDefaultBalance)
{
  for (size_t i = 0; i < n; i++) {
    if (auto ret = db.write_address_balance(make_address(i), val); !ret)
      fail(ret.error());
  }
}

// Use disjoint key ranges so a hit at the oldest layer must probe every
// newer one. Direct and layered reads visit the same base keys in the same
// order.
void
benchmark_layer_reads(size_t n, size_t depth)
{
  auto base = open_ramdb(n);
  populate_account_balances(base, n);
  RAMDB::Layers layers;
  for (size_t block = 0; block < depth; ++block) {
    auto changes = std::make_shared<ChangeSet>(base, /*compute_hash=*/false);
    changes->reserve(n);
    const auto value = int128_to_xdr_bytes(static_cast<int128_t>(block) + 1);
    for (size_t i = 0; i < n; ++i) {
      const auto address = make_address(((2 + block) * n) + i);
      changes->put(make_address_key(address, Prefix::kBalance), kNNInt128,
                   value);
    }
    changes->close();
    layers.push_back(RAMDB::index(std::move(changes)));
  }
  std::ranges::reverse(layers);
  HogDbDAO view(RAMDB(base.get_ramdb(), std::move(layers)));

  std::vector<size_t> keys(n);
  std::ranges::iota(keys, size_t{0});
  std::mt19937 rng(19);
  std::ranges::shuffle(keys, rng);
  struct Sample {
    HogDbDAO &db;
    size_t pending;
    std::string_view path;
    size_t offset;
    std::optional<int128_t> balance;
    std::vector<double> times;
  };
  std::array<Sample, 6> cases{{
      {.db = base,
       .pending = 0,
       .path = "committed",
       .offset = 0,
       .balance = kDefaultBalance,
       .times = {}},
      {.db = view,
       .pending = depth,
       .path = "committed",
       .offset = 0,
       .balance = kDefaultBalance,
       .times = {}},
      {.db = base,
       .pending = 0,
       .path = "missing",
       .offset = n,
       .balance = std::nullopt,
       .times = {}},
      {.db = view,
       .pending = depth,
       .path = "missing",
       .offset = n,
       .balance = std::nullopt,
       .times = {}},
      {.db = view,
       .pending = depth,
       .path = "newest",
       .offset = (depth + 1) * n,
       .balance = depth,
       .times = {}},
      {.db = view,
       .pending = depth,
       .path = "oldest",
       .offset = 2 * n,
       .balance = 1,
       .times = {}},
  }};
  // Reverse the order on alternate rounds to share warm-cache effects.
  constexpr size_t kRounds = 11;
  for (size_t round = 0; round <= kRounds; ++round) {
    for (size_t i = 0; i < cases.size(); ++i) {
      auto &sample = cases[round % 2 == 0 ? i : cases.size() - i - 1];
      const double elapsed = measure([&] {
        for (const auto id : keys) {
          const auto row =
              sample.db.read_address_balance(make_address(sample.offset + id));
          if (sample.balance) {
            CHECK(row && *row == *sample.balance);
          }
          else {
            CHECK(!row && row.error() == HogDbCode::kNotFound);
          }
        }
      });
      if (round != 0)
        sample.times.push_back(elapsed * 1e9 / n);
    }
  }
  for (auto &sample : cases) {
    std::ranges::sort(sample.times);
    std::println("pending={} path={} keys={} median_ns_per_read={:.2f}",
                 sample.pending, sample.path, n, sample.times[kRounds / 2]);
  }
}

} // namespace

std::unique_ptr<Benchmark>
Benchmark::make_one_to_many_payments_benchmark(size_t n, int workers,
                                               bool nonces, bool db_hash)
{
  // generate payment ops.
  std::vector<Payment> ops;
  ops.reserve(n - 1);
  for (size_t i = 1; i < n; i++) {
    // db tip at start is height 1, so all uniquifiers must have
    // expiry height of at least 1.
    ops.emplace_back(make_key(0, 0), make_key(0, i), 1,
                     maybe_uniquifier((i % 1024) + 1, i, nonces));
  }

  // create the benchmark.
  auto bench = std::make_unique<Benchmark>(open_ramdb(n), workers, db_hash,
                                           std::move(ops));

  // set up initial DB state.
  auto ret =
      bench->db_.write_nnint128(make_key(0, 0), static_cast<int128_t>(n));
  if (!ret)
    fail(ret.error());
  for (size_t i = 1; i < n; i++) {
    ret = bench->db_.write_nnint128(make_key(0, i), 0);
    if (!ret)
      fail(ret.error());
  }

  // one account acts as source. if each has a uniquifier and they all get
  // committed as part of a single block, then the source account needs balance
  // to cover the storage cost of a replay entry for every transaction.
  populate_account_balances(bench->db_, n,
                            (bench->cost_model_.kBaseItemCost +
                             bench->cost_model_.kReplayCacheCostPerEntry) *
                                n);
  auto lsn = bench->db_.commit();
  if (!lsn)
    fail(lsn.error());

  return bench;
}

std::unique_ptr<Benchmark>
Benchmark::make_many_to_one_payments_benchmark(size_t n, int workers,
                                               bool nonces, bool db_hash)
{
  // generate payment ops.
  std::vector<Payment> ops;
  ops.reserve(n - 1);
  for (size_t i = 1; i < n; i++) {
    ops.emplace_back(make_key(i, 0), make_key(0, 0), 1,
                     maybe_uniquifier(1, i, nonces));
  }

  // create the benchmark.
  auto bench = std::make_unique<Benchmark>(open_ramdb(n), workers, db_hash,
                                           std::move(ops));

  // set up initial DB state.
  auto ret =
      bench->db_.write_nnint128(make_key(0, 0), static_cast<int128_t>(0));
  if (!ret)
    fail(ret.error());
  for (size_t i = 1; i < n; i++) {
    ret = bench->db_.write_nnint128(make_key(i, 0), 1);
    if (!ret)
      fail(ret.error());
  }
  // initial storage amount per account should be sufficient for replay cache
  // entries because each source only needs to record a single entry.
  populate_account_balances(bench->db_, n,
                            bench->cost_model_.kBaseItemCost +
                                bench->cost_model_.kReplayCacheCostPerEntry);
  auto lsn = bench->db_.commit();
  if (!lsn)
    fail(lsn.error());

  return bench;
}

std::unique_ptr<Benchmark>
Benchmark::make_round_robin_payments_benchmark(size_t n, int workers,
                                               bool use_nonces, bool db_hash)
{
  // generate payment ops.
  std::vector<Payment> ops;
  ops.reserve(n);
  for (size_t i = 0; i < n; i++) {
    ops.emplace_back(make_key(i, 0), make_key((i + 1) % n, 0), 1,
                     maybe_uniquifier(1, i, use_nonces));
  }

  // create the benchmark.
  auto bench = std::make_unique<Benchmark>(open_ramdb(n), workers, db_hash,
                                           std::move(ops));

  // set up initial DB state.
  for (size_t i = 0; i < n; i++) {
    if (auto ret = bench->db_.write_nnint128(make_key(i, 0), 1); !ret)
      fail(ret.error());
  }
  // initial storage amount per account should be sufficient for replay cache
  // entries because each source only needs to record a single entry.
  populate_account_balances(bench->db_, n,
                            bench->cost_model_.kBaseItemCost +
                                bench->cost_model_.kReplayCacheCostPerEntry);
  if (auto lsn = bench->db_.commit(); !lsn)
    fail(lsn.error());

  return bench;
}

std::unique_ptr<Benchmark>
Benchmark::make_new_storage_benchmark(size_t n, int workers, bool use_nonces,
                                      bool db_hash)
{
  // generate payment ops.
  std::vector<Payment> ops;
  ops.reserve(n);
  for (size_t i = 0; i < n; i++) {
    ops.emplace_back(make_key(i, 0), make_key(i, 1), 1,
                     maybe_uniquifier(1, i, use_nonces));
  }

  // create the benchmark.
  auto bench = std::make_unique<Benchmark>(open_ramdb(n), workers, db_hash,
                                           std::move(ops));

  // set up initial DB state.
  for (size_t i = 0; i < n; i++) {
    if (auto ret = bench->db_.write_nnint128(make_key(i, 0), 1); !ret)
      fail(ret.error());
  }
  // Each TX creates a new dst nnint128 (kBaseItemCost) and, with nonces, a
  // replay cache entry (kReplayCacheCostPerEntry). The balance must also cover
  // the existing src key's storage cost (kBaseItemCost) since the balance lock
  // charges the total absolute storage cost for the address.
  populate_account_balances(bench->db_, n,
                            (2 * bench->cost_model_.kBaseItemCost) +
                                bench->cost_model_.kReplayCacheCostPerEntry);
  if (auto lsn = bench->db_.commit(); !lsn)
    fail(lsn.error());

  return bench;
}

void
Benchmark::run()
{
  swap_logger(std::make_unique<ConsoleLogger>(LogLevel::kTrace));
  trace("trace logging enabled");

  BackgroundCommitWorker background_commit_worker(subscription_manager_,
                                                  nullptr);

  for (size_t blk = 1; blk <= num_blocks; ++blk) {
    double exec_sec = 0.0;
    double close_sec = 0.0;
    double apply_sec = 0.0;
    double sync_sec = 0.0;
    double total_sec = measure([&] {
      PerThreadARC<BlockTX> block(
          db_, cost_model_, background_commit_worker,
          static_cast<BlockHeight>(blk),
          BlockExecutionMode::kBlockExecutionModeProposal,
          NetworkConfigParams{});

      ConsensusValue tip_value{};
      tip_value.proposal_header.block_height =
          static_cast<BlockHeight>(blk - 1);
      DbTip tip{.id = std::numeric_limits<BlockTXID>::max(),
                .storage_long_hash = {},
                .value = std::move(tip_value)};
      if (auto ret = db_.write_dbtip(tip); !ret)
        fail(ret.error());

      auto invoke_fn = [&block, &tip](const Payment &p) {
        CHECK(block.try_acquire_reference());

        InvokeTX tx(block);
        if (p.uniquifier) {
          CHECK_GE(p.uniquifier->block_expiry_height,
                   tip.value.proposal_header.block_height);
          auto ret =
              tx.request_consume_uniquifier(p.src.get_address(), *p.uniquifier,
                                            std::to_underlying(
                                                StorageDeltaFlags::None));
          if (!ret)
            fail(ret.error());
        }
        if (auto ret = tx.request_nnint128(
                p.src, -p.amount, std::to_underlying(StorageDeltaFlags::None));
            !ret)
          fail(ret.error());
        if (auto ret = tx.request_nnint128(
                p.dst, p.amount, std::to_underlying(StorageDeltaFlags::None));
            !ret)
          fail(ret.error());
        if (auto ret = tx.sync_balance_locks(); !ret)
          fail(ret.error());
        if (auto ret = tx.commit(); !ret)
          fail(ret.error());
      };

      constexpr size_t kBatchesPerWorker = 4;
      size_t width = ops_.size() / workers_.worker_count() / kBatchesPerWorker;
      exec_sec = measure([&] {
        workers_.for_each_parallel(ops_, invoke_fn, std::max(width, 1UL));
      });

      close_sec = measure([&] {
        if (compute_db_hash_) {
          auto hash_result = block.get().close(StorageLongHash{}, workers_);
          CHECK(hash_result.has_value());
          asm volatile("" : : "m"(*hash_result) : "memory");
        }
        else {
          CHECK(block.get().close_skip_hash_for_testing(workers_).has_value());
        }
      });

      apply_sec = measure([&] {
        auto r = block.get().commit(workers_);
        if (!r)
          fail(r.error());
      });
      sync_sec = measure([&] {
        auto r = db_.commit();
        if (!r)
          fail(r.error());
      });
      CHECK(block.initiate_shutdown());
    });
    std::println(
        "block {}: exec={:.2f}ms close={:.2f}ms apply={:.2f}ms sync={:.2f}ms "
        "apply+sync={:.2f}ms total={:.2f}ms{}",
        blk, exec_sec * 1e3, close_sec * 1e3, apply_sec * 1e3, sync_sec * 1e3,
        (apply_sec + sync_sec) * 1e3, total_sec * 1e3, proc_mem_summary());
  }
}

using bench_fn = std::unique_ptr<Benchmark> (*)(size_t n, int workers,
                                                bool use_nonces, bool db_hash);

const std::tuple<std::string, std::string, bench_fn> benchmarks[] = {
    {"roundrobin_payments", "each payer pays exactly one other payer",
     Benchmark::make_round_robin_payments_benchmark},
    {"onetomany_payments", "one payer pays everyone else",
     Benchmark::make_one_to_many_payments_benchmark},
    {"manytoone_payments", "everyone pays one payee",
     Benchmark::make_many_to_one_payments_benchmark},
    {"new_storage", "new nnint128's are stored on the ledger",
     Benchmark::make_new_storage_benchmark},
};

// Encode a 32-bit index as a 4-byte little-endian QueueEntry.
QueueEntry
make_rcq_entry(uint32_t index)
{
  QueueEntry entry;
  uint32_t le = cpu_to_le(index);
  auto bytes = std::as_bytes(std::span(&le, 1));
  for (auto b : bytes)
    entry.push_back(static_cast<uint8_t>(b));
  return entry;
}

class RCQBenchmark {
public:
  static std::unique_ptr<RCQBenchmark> make(size_t num_entries, int num_workers,
                                            size_t num_queues, bool concurrent,
                                            int num_producers,
                                            bool compute_db_hash);

  void run();

private:
  RCQBenchmark(HogDbDAO db, int num_workers, size_t num_entries,
               size_t num_queues, bool concurrent, int num_producers,
               bool compute_db_hash)
    : db_(std::move(db)), workers_(num_workers), num_entries_(num_entries),
      num_queues_(num_queues), concurrent_(concurrent),
      num_producers_(num_producers), compute_db_hash_(compute_db_hash)
  {}

  void run_sequential();
  void run_concurrent();

  // Not const: close() stages the lock maps on workers_, the same pool the
  // block was executed and is committed on, so -w N sizes the whole block.
  void close_block(BlockTX &btx)
  {
    if (compute_db_hash_) {
      CHECK(btx.close(StorageLongHash{}, workers_).has_value());
    }
    else {
      CHECK(btx.close_skip_hash_for_testing(workers_).has_value());
    }
  }

  HogDbDAO db_;
  WorkerPool workers_;
  StorageCostModel cost_model_{StorageCostModel::default_cost_model()};
  AuthChangeSubscriptionManager subscription_manager_;
  BackgroundCommitWorker background_commit_worker_{subscription_manager_,
                                                   nullptr};

  size_t num_entries_;
  size_t num_queues_;
  bool concurrent_;
  size_t num_producers_;
  bool compute_db_hash_;

  std::vector<ItemKey> queue_keys_;
};

std::unique_ptr<RCQBenchmark>
RCQBenchmark::make(size_t num_entries, int num_workers, size_t num_queues,
                   bool concurrent, int num_producers, bool compute_db_hash)
{
  // Estimate DB items for heap sizing: each queue needs its data blocks,
  // a metadata item, and a balance entry.
  size_t blocks_per_queue = bucket_count(num_entries, num_queues * 1000);
  size_t n = num_queues * (blocks_per_queue + 2);
  auto bench = std::unique_ptr<RCQBenchmark>(
      new RCQBenchmark(open_ramdb(n), num_workers, num_entries, num_queues,
                       concurrent, num_producers, compute_db_hash));

  // Generate queue keys: queue i lives at address i, item slot 0.
  bench->queue_keys_.reserve(num_queues);
  for (size_t i = 0; i < num_queues; i++)
    bench->queue_keys_.push_back(make_key(i, 0));

  // Fund each queue-owning address with generous balance for storage costs.
  // Worst case: all entries in one queue, plus blocks.
  int128_t balance_per_addr =
      (bench->cost_model_.kRCQCostPerEntry + bench->cost_model_.kBaseItemCost) *
      static_cast<int128_t>(num_entries + 1000);
  populate_account_balances(bench->db_, num_queues, balance_per_addr);

  // Write initial dbtip.
  ConsensusValue tip_value{};
  tip_value.proposal_header.block_height = 0;
  DbTip tip{.id = std::numeric_limits<BlockTXID>::max(),
            .storage_long_hash = {},
            .value = std::move(tip_value)};
  if (HogDbStatus<void> ret = bench->db_.write_dbtip(tip); !ret)
    fail(ret.error());

  if (HogDbStatus<uint64_t> lsn = bench->db_.commit(); !lsn)
    fail(lsn.error());

  return bench;
}

void
RCQBenchmark::run()
{
  swap_logger(std::make_unique<ConsoleLogger>(LogLevel::kTrace));
  trace("trace logging enabled");

  if (concurrent_) {
    run_concurrent();
  }
  else {
    run_sequential();
  }
}

void
RCQBenchmark::run_sequential()
{
  constexpr size_t kEntriesPerBlock = kRetrocausalQueueBlockEntriesMaxLen;
  size_t num_blocks =
      std::max(bucket_count(num_entries_, num_queues_ * kEntriesPerBlock), 1UL);

  // Phase 1: Insert
  size_t wb_before_insert = db_.disk_bytes_written();
  double insert_sec = measure([&] {
    size_t block_start_idx = 0;
    for (size_t block = 0; block < num_blocks; block++) {
      PerThreadARC<BlockTX> block_tx(
          db_, cost_model_, background_commit_worker_,
          static_cast<BlockHeight>(block + 1),
          BlockExecutionMode::kBlockExecutionModeProposal,
          NetworkConfigParams{});

      size_t block_end =
          std::min(num_entries_,
                   block_start_idx + (num_queues_ * kEntriesPerBlock));

      std::vector<size_t> work_items;
      work_items.reserve(block_end - block_start_idx);
      for (size_t i = block_start_idx; i < block_end; i++)
        work_items.push_back(i);

      auto insert_fn = [&](size_t i) {
        CHECK(block_tx.try_acquire_reference());

        InvokeTX tx(block_tx);
        RetrocausalQueueDelta delta;
        delta.insert.added_entries.push_back(
            make_rcq_entry(static_cast<uint32_t>(i)));
        if (auto ret = tx.request_retrocausal_queue(
                queue_keys_[i % num_queues_], std::move(delta),
                std::to_underlying(StorageDeltaFlags::None));
            !ret)
          fail(ret.error());
        if (auto ret = tx.sync_balance_locks(); !ret)
          fail(ret.error());
        if (auto ret = tx.commit(); !ret)
          fail(ret.error());
      };

      constexpr size_t kBatchesPerWorker = 4;
      size_t width =
          work_items.size() / workers_.worker_count() / kBatchesPerWorker;
      workers_.for_each_parallel(work_items, insert_fn, std::max(width, 1UL));

      close_block(block_tx.get());
      HogDbStatus<void> ret = block_tx.get().commit(workers_).and_then(
          [this] { return db_.commit().transform([](uint64_t) {}); });
      if (!ret)
        fail(ret.error());
      info("committed block {}/{}", block, num_blocks);

      CHECK(block_tx.initiate_shutdown());

      block_start_idx = block_end;
    }
  });
  size_t wb_after_insert = db_.disk_bytes_written();
  std::println("insert: {} seconds ({} entries/sec)", insert_sec,
               num_entries_ / insert_sec);
  std::println("insert disk_bytes_written: {}",
               wb_after_insert - wb_before_insert);

  // Phase 2: Consume past blocks
  double consume_sec = measure([&] {
    // Consume one block at a time per queue. Each BlockTX consumes one block
    // from each queue in parallel.
    std::atomic<bool> more = true;
    while (more.load(std::memory_order_relaxed)) {
      more.store(false, std::memory_order_relaxed);
      PerThreadARC<BlockTX> block_tx(
          db_, cost_model_, background_commit_worker_,
          static_cast<BlockHeight>(num_blocks + 1),
          BlockExecutionMode::kBlockExecutionModeProposal,
          NetworkConfigParams{});

      std::vector<size_t> queue_indices;
      queue_indices.reserve(num_queues_);
      for (size_t q = 0; q < num_queues_; q++)
        queue_indices.push_back(q);

      auto consume_fn = [&](size_t q) {
        auto meta_r = db_.read_retrocausal_queue_metadata(queue_keys_[q]);
        if (!meta_r) {
          // Queue doesn't exist or is empty.
          return;
        }
        auto &meta = *meta_r;
        if (meta.live_entries == 0)
          return;

        // Find the next unconsumed block.
        uint64_t next_block =
            meta.consume_state.max_fully_consumed_block_number + 1;
        if (next_block > meta.max_live_block_num)
          return;

        more.store(true, std::memory_order_relaxed);

        CHECK(block_tx.try_acquire_reference());

        InvokeTX tx(block_tx);
        RetrocausalQueueDelta delta;
        delta.consume.status(RetrocausalQueueConsume::kRcqConsume)
            .delta()
            ->past_block_consume = {
            .max_fully_consumed_block_number = next_block,
            .partial_consumed_number = 0,
        };
        if (auto ret =
                tx.request_retrocausal_queue(queue_keys_[q], std::move(delta),
                                             std::to_underlying(
                                                 StorageDeltaFlags::None));
            !ret)
          fail(ret.error());
        if (auto ret = tx.sync_balance_locks(); !ret)
          fail(ret.error());
        if (auto ret = tx.commit(); !ret)
          fail(ret.error());
      };

      workers_.for_each_parallel(queue_indices, consume_fn, 1);

      close_block(block_tx.get());
      auto ret = block_tx.get().commit(workers_).and_then(
          [this] { return db_.commit().transform([](uint64_t) {}); });
      if (!ret)
        fail(ret.error());

      CHECK(block_tx.initiate_shutdown());
    }
  });
  size_t wb_after_consume = db_.disk_bytes_written();
  std::println("consume: {} seconds ({} entries/sec)", consume_sec,
               num_entries_ / consume_sec);
  std::println("consume disk_bytes_written: {}",
               wb_after_consume - wb_after_insert);
  std::println("total: {} seconds", insert_sec + consume_sec);

  // Validation: all queues should be empty.
  for (size_t q = 0; q < num_queues_; q++) {
    auto meta_r = db_.read_retrocausal_queue_metadata(queue_keys_[q]);
    CHECK(!meta_r.has_value() && (meta_r.error() == HogDbCode::kNotFound));
  }
  std::println("validation passed: all queues empty");
}

void
RCQBenchmark::run_concurrent()
{
  constexpr size_t kEntriesPerBlock = kRetrocausalQueueBlockEntriesMaxLen;
  size_t num_blocks =
      std::max(bucket_count(num_entries_, num_queues_ * kEntriesPerBlock), 1UL);

  size_t num_consumers = workers_.worker_count() - num_producers_;
  size_t num_threads = num_producers_ + num_consumers;
  info("concurrent benchmark: {}p / {}c, {} queues, {} blocks", num_producers_,
       num_consumers, num_queues_, num_blocks);

  // Shared block state written by main before the start barrier and read by
  // workers after it.  Safe since the pointed-to objects always outlive the
  // barrier phase in which they are accessed.
  PerThreadARC<BlockTX> *block_tx_ptr = nullptr;
  size_t block_start_idx = 0;
  size_t block_end = 0;
  std::vector<std::atomic<size_t>> *committed_counts_ptr = nullptr;
  std::vector<size_t> *entries_per_queue_ptr = nullptr;
  bool running = true;

  std::barrier<> sync(num_threads + 1);
  using hrc = std::chrono::high_resolution_clock;
  std::atomic<int64_t> block_insert_done_ns{0};
  std::atomic<int64_t> block_consume_done_ns{0};
  double total_insert_sec = 0.0;
  double total_consume_sec = 0.0;

  auto atomic_fetch_max = [](std::atomic<int64_t> &a, int64_t val) {
    int64_t prev = a.load(std::memory_order_relaxed);
    while (val > prev &&
           !a.compare_exchange_weak(prev, val, std::memory_order_relaxed))
      ;
  };

  std::vector<std::thread> threads;
  threads.reserve(num_threads);

  // Producer threads: thread p handles entries p, p+P, p+2P, ...
  for (size_t p = 0; p < num_producers_; p++) {
    threads.emplace_back([&, p] {
      while (true) {
        sync.arrive_and_wait(); // phase 1: wait for start
        bool should_exit = !running;
        if (!should_exit) {
          for (size_t i = block_start_idx + p; i < block_end;
               i += num_producers_) {
            CHECK(block_tx_ptr->try_acquire_reference());

            InvokeTX tx(*block_tx_ptr);
            size_t q = i % num_queues_;
            RetrocausalQueueDelta delta;
            delta.insert.added_entries.push_back(
                make_rcq_entry(static_cast<uint32_t>(i)));
            if (auto ret = tx.request_retrocausal_queue(
                    queue_keys_[q], std::move(delta),
                    std::to_underlying(StorageDeltaFlags::None));
                !ret)
              fail(ret.error());
            if (auto ret = tx.sync_balance_locks(); !ret)
              fail(ret.error());
            if (auto ret = tx.commit(); !ret)
              fail(ret.error());
            committed_counts_ptr->at(q).fetch_add(1, std::memory_order_release);
          }
          atomic_fetch_max(block_insert_done_ns,
                           hrc::now().time_since_epoch().count());
        }
        sync.arrive_and_wait(); // phase 2: signal done
        if (should_exit)
          break;
      }
    });
  }

  // Consumer threads: thread c handles queues c, c+C, c+2C, ...
  for (size_t c = 0; c < num_consumers; c++) {
    threads.emplace_back([&, c] {
      while (true) {
        sync.arrive_and_wait(); // phase 1: wait for start
        bool should_exit = !running;
        if (!should_exit) {
          for (auto q = c; q < num_queues_; q += num_consumers) {
            if ((*entries_per_queue_ptr)[q] == 0)
              continue;

            size_t expected = (*entries_per_queue_ptr)[q];

            // Wait for first entry before polling.
            while (committed_counts_ptr->at(q).load(
                       std::memory_order_acquire) == 0)
              cpu_relax();

            // Collect all entries for this queue in this block.
            std::vector<QueueEntry> collected;
            collected.reserve(expected);
            uint32_t next_index = 0;
            while (collected.size() < expected) {
              auto r =
                  block_tx_ptr->get().get_concurrent_rcq_entry(queue_keys_[q],
                                                               next_index);
              if (!r)
                fail(r.error());
              if (*r) {
                collected.emplace_back((*r)->begin(), (*r)->end());
                next_index++;
              }
            }

            CHECK(block_tx_ptr->try_acquire_reference());

            InvokeTX tx(*block_tx_ptr);
            RetrocausalQueueDelta delta;
            auto &consume =
                *delta.consume.status(RetrocausalQueueConsume::kRcqConsume)
                     .delta();

            auto meta_r = db_.read_retrocausal_queue_metadata(queue_keys_[q]);
            if (meta_r)
              consume.past_block_consume = meta_r->consume_state;

            for (auto &e : collected)
              consume.current_block_consumed.push_back(std::move(e));

            if (auto ret = tx.request_retrocausal_queue(
                    queue_keys_[q], std::move(delta),
                    std::to_underlying(StorageDeltaFlags::None));
                !ret)
              fail(ret.error());
            if (auto ret = tx.sync_balance_locks(); !ret)
              fail(ret.error());
            if (auto ret = tx.commit(); !ret)
              fail(ret.error());
          }
          atomic_fetch_max(block_consume_done_ns,
                           hrc::now().time_since_epoch().count());
        }
        sync.arrive_and_wait(); // phase 2: signal done
        if (should_exit)
          break;
      }
    });
  }

  size_t wb_before_concurrent = db_.disk_bytes_written();
  double total_sec = measure([&] {
    for (size_t block = 0; block < num_blocks; block++) {
      PerThreadARC<BlockTX> block_tx(
          db_, cost_model_, background_commit_worker_,
          static_cast<BlockHeight>(block + 1),
          BlockExecutionMode::kBlockExecutionModeProposal,
          NetworkConfigParams{});

      size_t cur_block_end =
          std::min(num_entries_,
                   block_start_idx + (num_queues_ * kEntriesPerBlock));

      std::vector<std::atomic<size_t>> committed_counts(num_queues_);
      std::vector<size_t> entries_per_queue(num_queues_, 0);
      for (size_t i = block_start_idx; i < cur_block_end; i++)
        entries_per_queue[i % num_queues_]++;

      // Reset per-block timing and record start before the phase 1 barrier so
      // the barrier provides the necessary happens-before to workers.
      block_insert_done_ns.store(0, std::memory_order_relaxed);
      block_consume_done_ns.store(0, std::memory_order_relaxed);
      int64_t block_start_ns = hrc::now().time_since_epoch().count();

      // Publish block state for workers.
      block_tx_ptr = &block_tx;
      block_end = cur_block_end;
      committed_counts_ptr = &committed_counts;
      entries_per_queue_ptr = &entries_per_queue;

      sync.arrive_and_wait(); // phase 1: start signal
      sync.arrive_and_wait(); // phase 2: wait for workers to finish

      // Accumulate per-phase elapsed time.  The phase 2 barrier ensures all
      // worker writes to block_*_done_ns are visible here.
      total_insert_sec +=
          (block_insert_done_ns.load(std::memory_order_relaxed) -
           block_start_ns) *
          1e-9;
      total_consume_sec +=
          (block_consume_done_ns.load(std::memory_order_relaxed) -
           block_start_ns) *
          1e-9;

      close_block(block_tx.get());
      auto ret = block_tx.get().commit(workers_).and_then(
          [this] { return db_.commit().transform([](uint64_t) {}); });
      if (!ret)
        fail(ret.error());
      info("committed block {}/{}", block, num_blocks);

      CHECK(block_tx.initiate_shutdown());

      block_start_idx = cur_block_end;
    }

    // Signal workers to exit via a final two-phase barrier cycle.
    running = false;
    sync.arrive_and_wait(); // phase 1: exit signal
    sync.arrive_and_wait(); // phase 2: exit done
  });

  for (auto &t : threads)
    t.join();

  size_t wb_after_concurrent = db_.disk_bytes_written();
  std::println("concurrent insert: {} seconds ({} entries/sec)",
               total_insert_sec, num_entries_ / total_insert_sec);
  std::println("concurrent consume: {} seconds ({} entries/sec)",
               total_consume_sec, num_entries_ / total_consume_sec);
  std::println("concurrent insert+consume: {} seconds ({} entries/sec)",
               total_sec, num_entries_ / total_sec);
  std::println("concurrent disk_bytes_written: {}",
               wb_after_concurrent - wb_before_concurrent);

  // Validation: all queues should be empty.
  for (size_t q = 0; q < num_queues_; q++) {
    auto meta_r = db_.read_retrocausal_queue_metadata(queue_keys_[q]);
    CHECK(!meta_r.has_value());
  }
  std::println("validation passed: all queues empty");
}

} // namespace

} // namespace hogd

int
main(int argc, char *argv[]) // NOLINT(bugprone-exception-escape)
{
  int ret = hogd::hogd_init(argc, argv);
  if (ret)
    return ret;
  hogd::info("starting hog_db_bench!");

  auto print_usage = [] {
    std::println("usage: hog_db_bench <db_path> <command> [options]");
    std::println("");
    std::println("options:");
    std::println("  -n, --num <N>          entries (default: 1000000)");
    std::println("  -w, --workers <N>      worker threads (default: 128)");
    std::println("  -q, --queues <N>       RCQ queues (default: 1)");
    std::println("  -p, --producers <N>    rcq_concurrent producer threads "
                 "(default: workers/2)");
    std::println("  -N, --nonces           enable nonces (payment commands)");
    std::println("  -d, --db_hash          compute db hash after execution");
    std::println("  -e, --storage-engine <cpp|rust>  storage backend "
                 "(default: HOGD_RAMDB_BACKEND or cpp)");
    std::println("  -b, --blocks <N>       layers for layer_reads or blocks "
                 "for roundrobin_payments without --nonces (default: 1)");
    std::println("  -H, --heap-bytes <N>   override ramdb heap reservation in "
                 "bytes");
    std::println("  -h, --help             show this help");
    std::println("");
    std::println("commands:");
    for (const auto &[name, desc, ign] : hogd::benchmarks)
      std::println("  {:24s}{}", name, desc);
    std::println("  {:24s}{}", "layer_reads",
                 "single-thread balance lookups on a fresh DB");
    std::println("  {:24s}{}", "rcq", "sequential RCQ insert-then-consume");
    std::println("  {:24s}{}", "rcq_concurrent",
                 "concurrent RCQ insert+consume");
  };

  if (argc < 3) {
    print_usage();
    return 1;
  }

  hogd::db_path = argv[1];
  std::string cmd = argv[2];

  // NOLINTBEGIN(misc-include-cleaner,modernize-use-designated-initializers)
  // clang-format off
  static const struct option long_opts[] = {
      {"num",       required_argument, nullptr, 'n'},
      {"workers",   required_argument, nullptr, 'w'},
      {"queues",    required_argument, nullptr, 'q'},
      {"producers", required_argument, nullptr, 'p'},
      {"nonces",    no_argument,       nullptr, 'N'},
      {"db_hash",        no_argument,       nullptr, 'd'},
      {"storage-engine", required_argument, nullptr, 'e'},
      {"blocks",         required_argument, nullptr, 'b'},
      {"heap-bytes",     required_argument, nullptr, 'H'},
      {"help",      no_argument,       nullptr, 'h'},
      {nullptr, 0, nullptr, 0},
  };
  // clang-format on

  size_t n = 1'000'000;
  int workers = 128;
  size_t num_queues = 1;
  int num_producers = -1; // -1 means default to workers/2
  bool use_nonces = false;
  bool db_hash = false;
  std::optional<hogd::RamdbBackend> cli_storage_engine;

  // Skip past the two positional args before parsing opts.
  optind = 3;
  int opt;
  while ((opt = getopt_long(argc, argv, "n:w:q:p:Nde:b:H:h", long_opts,
                            nullptr)) != -1) {
    switch (opt) {
    case 'n':
      n = std::stoul(optarg, nullptr, 0);
      break;
    case 'w':
      workers = std::stoi(optarg, nullptr, 0);
      break;
    case 'q':
      num_queues = std::stoul(optarg, nullptr, 0);
      break;
    case 'p':
      num_producers = std::stoi(optarg, nullptr, 0);
      break;
    case 'N':
      use_nonces = true;
      break;
    case 'd':
      db_hash = true;
      break;
    case 'e':
    {
      auto parsed = hogd::RustRamdb::parse_backend(optarg);
      if (!parsed.has_value()) {
        std::println("error: {}",
                     hogd::RustRamdb::kInvalidStorageEngineMessage);
        return 1;
      }
      cli_storage_engine = parsed;
      break;
    }
    case 'b':
      hogd::num_blocks = std::stoul(optarg, nullptr, 0);
      if (hogd::num_blocks == 0) {
        std::println("error: --blocks must be >= 1");
        return 1;
      }
      break;
    case 'H':
      hogd::heap_bytes_override = std::stoul(optarg, nullptr, 0);
      break;
    case 'h':
      print_usage();
      return 0;
    default:
      print_usage();
      return 1;
    }
  }
  // NOLINTEND(misc-include-cleaner,modernize-use-designated-initializers)

  if (hogd::num_blocks > 1 && cmd != "layer_reads" &&
      (cmd != "roundrobin_payments" || use_nonces)) {
    std::println("error: --blocks > 1 is only supported for "
                 "layer_reads or roundrobin_payments without --nonces");
    return 1;
  }

  hogd::storage_engine = hogd::RustRamdb::resolve_backend(cli_storage_engine);
  std::println("storage engine: {}",
               hogd::RustRamdb::backend_name(hogd::storage_engine));
  hogd::RustRamdb::warn_if_unbounded_memory(hogd::storage_engine,
                                            hogd::heap_bytes_override);

  if (cmd == "layer_reads") {
    if (n == 0 || n > std::numeric_limits<size_t>::max() / 2 ||
        hogd::num_blocks > (std::numeric_limits<size_t>::max() / n) - 2) {
      std::println("invalid number of keys or blocks for layer_reads");
      return 1;
    }
    hogd::benchmark_layer_reads(n, hogd::num_blocks);
    return 0;
  }

  // RCQ benchmarks.
  if (cmd == "rcq" || cmd == "rcq_concurrent") {
    bool concurrent = (cmd == "rcq_concurrent");
    if (num_producers < 0)
      num_producers = workers / 2;
    auto bench = hogd::RCQBenchmark::make(n, workers, num_queues, concurrent,
                                          num_producers, db_hash);
    bench->run();
    return 0;
  }

  for (const auto &[name, ign, fn] : hogd::benchmarks) {
    if (cmd != name)
      continue;

    std::unique_ptr<hogd::Benchmark> bench =
        fn(n, workers, use_nonces, db_hash);
    double sec = hogd::measure([&bench] { bench->run(); });
    std::println("took {} seconds", sec);
    hogd::info("took {} seconds", sec);
    return 0;
  }

  std::println("error: unknown command '{}'", cmd);
  print_usage();
  return 1;
}
