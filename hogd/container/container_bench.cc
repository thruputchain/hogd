#include <benchmark/benchmark.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <ranges>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/container/concurrent_map.h"
#include "hogd/container/synchronized_map.h"
#include "hogd/crypto/crypto.h"
#include "hogd/init.h"

namespace hogd {

namespace {

struct HashWrapper {
  constexpr uint64_t operator()(uint64_t val) const
  {
    static SipHash24 hasher;
    return hasher(std::as_bytes(std::span(&val, 1)));
  }
};

void
bench_concurrent_map_insert_lowcontention(benchmark::State &state)
{
  std::vector<std::byte> in(state.range(0));

  WorkerPool &pool = WorkerPool::get_default_pool();

  size_t nworkers = state.range(0);
  uint64_t nvals = state.range(1);

  pool.adjust_workers(nworkers);

  for (auto _ : state) {
    ConcurrentMap<uint64_t, uint64_t, HashWrapper> map;
    pool.for_each_parallel(
        std::ranges::iota_view{0UL, nvals},
        [&map](size_t i) {
          uint64_t key = i;
          uint64_t val = i;
          CHECK(map.insert_or_get(key, val) != nullptr);
        },
        4000);
    map.clear();
  }
}

void
bench_synchronized_map_insert_lowcontention(benchmark::State &state)
{
  std::vector<std::byte> in(state.range(0));

  WorkerPool &pool = WorkerPool::get_default_pool();

  size_t nworkers = state.range(0);
  uint64_t nvals = state.range(1);

  pool.adjust_workers(nworkers);

  for (auto _ : state) {
    SynchronizedMap<uint64_t, uint64_t, HashWrapper> map;
    pool.for_each_parallel(
        std::ranges::iota_view{0UL, nvals},
        [&map](size_t i) {
          uint64_t key = i;
          uint64_t val = i;
          map.insert(key, val);
        },
        4000);
  }
}

// Stands in for a BlockTX lock: a variant whose live alternative owns nothing,
// though the type as a whole is not trivially destructible. Sized so that a
// bucket is 192 bytes, like a BlockTX balance-map bucket on x86.
struct LockLike {
  explicit LockLike(uint64_t v) : state(std::in_place_index<1>, v) {}
  std::variant<std::monostate, uint64_t, std::unique_ptr<uint64_t>> state;
  std::array<std::byte, 96> padding{};
};

template<ValueDisposal Disposal>
using lock_map_t = ConcurrentMap<uint64_t, LockLike, HashWrapper, Disposal>;

using bench_clock = std::chrono::steady_clock;

double
seconds_between(bench_clock::time_point a, bench_clock::time_point b)
{
  return std::chrono::duration<double>(b - a).count();
}

template<ValueDisposal Disposal>
void
fill_lock_map(lock_map_t<Disposal> &map, WorkerPool &pool, uint64_t nvals)
{
  if (nvals == 0) {
    return;
  }
  pool.for_each_parallel(
      std::ranges::iota_view{0UL, nvals},
      [&map](uint64_t i) { CHECK(map.insert_or_get(i, i) != nullptr); }, 4000);
}

// One block's balance map (1M buckets) at commit: BlockTX::commit() walks it
// destructively on the pool to collect balance deltas, then the BlockTX drops
// it. Times the walk and the drop; filling the map is not timed. The drop runs
// on this (non-pool) thread, so all of its work is timed here. Args: workers,
// entries.
template<ValueDisposal Disposal>
void
bench_concurrent_map_commit_walk_and_drop(benchmark::State &state)
{
  const auto nworkers = static_cast<int>(state.range(0));
  const auto nvals = static_cast<uint64_t>(state.range(1));
  WorkerPool pool(nworkers);

  auto visit = [](std::pair<const uint64_t &, LockLike &> kv) {
    benchmark::DoNotOptimize(kv.second.state.index());
  };
  double walk = 0;
  double drop = 0;
  for (auto _ : state) {
    auto map = std::make_unique<lock_map_t<Disposal>>();
    fill_lock_map(*map, pool, nvals);

    auto start = bench_clock::now();
    {
      WorkerPool::JobScope scope(pool);
      map->submit_for_each_destructive(scope, visit, 4 * pool.worker_count());
      scope.wait();
    }
    auto walked = bench_clock::now();
    map.reset();
    auto dropped = bench_clock::now();

    walk += seconds_between(start, walked);
    drop += seconds_between(walked, dropped);
    state.SetIterationTime(seconds_between(start, dropped));
  }
  state.counters["walk_ms"] =
      benchmark::Counter(walk * 1e3, benchmark::Counter::kAvgIterations);
  state.counters["drop_ms"] =
      benchmark::Counter(drop * 1e3, benchmark::Counter::kAvgIterations);
}

// A balance map dropped without being committed (a sibling block that lost,
// or a viewing snapshot). Times the drop only, on this thread. Args: entries.
template<ValueDisposal Disposal>
void
bench_concurrent_map_drop_uncommitted(benchmark::State &state)
{
  const auto nvals = static_cast<uint64_t>(state.range(0));
  WorkerPool pool;

  for (auto _ : state) {
    auto map = std::make_unique<lock_map_t<Disposal>>();
    fill_lock_map(*map, pool, nvals);

    auto start = bench_clock::now();
    map.reset();
    state.SetIterationTime(seconds_between(start, bench_clock::now()));
  }
}

void
commit_walk_and_drop_args(benchmark::internal::Benchmark *b)
{
  for (int64_t workers : {1, 4, 16}) {
    for (int64_t entries : {0, 1'000, 10'000, 100'000, 1'000'000}) {
      b->Args({workers, entries});
    }
  }
}

BENCHMARK_TEMPLATE(bench_concurrent_map_commit_walk_and_drop,
                   ValueDisposal::kDestroy)
    ->Apply(commit_walk_and_drop_args)
    ->UseManualTime()
    ->Unit(benchmark::kMillisecond);
BENCHMARK_TEMPLATE(bench_concurrent_map_commit_walk_and_drop,
                   ValueDisposal::kSkipDestructors)
    ->Apply(commit_walk_and_drop_args)
    ->UseManualTime()
    ->Unit(benchmark::kMillisecond);

BENCHMARK_TEMPLATE(bench_concurrent_map_drop_uncommitted,
                   ValueDisposal::kDestroy)
    ->Arg(0)
    ->Arg(10'000)
    ->Arg(1'000'000)
    ->UseManualTime()
    ->Unit(benchmark::kMillisecond);
BENCHMARK_TEMPLATE(bench_concurrent_map_drop_uncommitted,
                   ValueDisposal::kSkipDestructors)
    ->Arg(0)
    ->Arg(10'000)
    ->Arg(1'000'000)
    ->UseManualTime()
    ->Unit(benchmark::kMillisecond);

BENCHMARK(bench_concurrent_map_insert_lowcontention)
    ->Args({1, 1'000'000})
    ->Args({4, 1000000})
    ->Args({8, 1'000'000})
    ->Args({16, 1'000'000})
    ->Args({32, 1'000'000})
    ->Args({64, 1'000'000})
    ->Args({128, 1'000'000})
    ->Args({256, 1'000'000})
    ->Args({1, 10'000'000})
    ->Args({4, 10'000'000})
    ->Args({8, 10'000'000})
    ->Args({16, 10'000'000})
    ->Args({32, 10'000'000})
    ->Args({64, 10'000'000})
    ->Args({128, 10'000'000})
    ->Args({256, 10'000'000})
    ->Args({128, 100'000'000})
    ->Args({256, 100'000'000})
    ->UseRealTime();

BENCHMARK(bench_synchronized_map_insert_lowcontention)
    ->Args({1, 1'000'000})
    ->Args({4, 1'000'000})
    ->Args({8, 1'000'000})
    ->Args({16, 1'000'000})
    ->Args({32, 1'000'000})
    ->Args({64, 1'000'000})
    ->Args({128, 1'000'000})
    ->Args({256, 1'000'000})
    ->Args({1, 10'000'000})
    ->Args({4, 10'000'000})
    ->Args({8, 10'000'000})
    ->Args({16, 10'000'000})
    ->Args({32, 10'000'000})
    ->Args({64, 10'000'000})
    ->Args({128, 10'000'000})
    ->Args({256, 10'000'000})
    ->Args({128, 100'000'000})
    ->Args({256, 100'000'000})
    ->UseRealTime();

} // namespace

} // namespace hogd

int
main(int argc, char *argv[])
{
  auto ret = hogd::hogd_init(argc, argv);
  if (ret != 0)
    return EXIT_FAILURE;
  benchmark::Initialize(&argc, argv);
  benchmark::RunSpecifiedBenchmarks();
}
