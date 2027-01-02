#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <ranges>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

#include "db_sched.hh"
#include "hogd/base/chunked_vector.h"
#include "hogd/base/log.h"
#include "hogd/base/time.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_mempool/block_transfers.h"
#include "hogd/hog_mempool/scheduler.h"
#include "hogd/hog_mempool/test/infra.h"
#include "hogd/hog_mempool/test/txs.h"
#include "hogd/init.h"
#include "sched_coord.hh"
#include "sched_db.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/x23/async.h"
#include "x23/x23/vec.h"

namespace hogd {

namespace {

void
reset_cached_native_token_ages(Scheduler &scheduler,
                               const std::vector<ContractAddress> &accounts)
{
  for (const ContractAddress &account : accounts) {
    auto [age, lock] = scheduler.get_cached_native_token_age(account);
    age->num_native_tokens[kNativeTokenAgeGroupToSchedule] =
        to_xdr(static_cast<uint128_t>(5'000'000'000 * 10));
    age->average_ages[kNativeTokenAgeGroupToSchedule] = 0;
    age->num_native_tokens[kNativeTokenAgeGroupAlreadyScheduled] =
        to_xdr(static_cast<uint128_t>(0));
    age->average_ages[kNativeTokenAgeGroupAlreadyScheduled] = 0;
    age->num_native_tokens[kNativeTokenAgeGroupReceived] =
        to_xdr(static_cast<uint128_t>(0));
    age->average_ages[kNativeTokenAgeGroupReceived] = 0;
  }
}

std::vector<ContractAddress>
make_benchmark_accounts(size_t num_accounts)
{
  std::vector<ContractAddress> accounts;
  accounts.reserve(num_accounts);
  for (size_t i = 0; i < num_accounts; ++i) {
    ContractAddress address{};
    static_assert(sizeof(i) <= sizeof(address),
                  "benchmark account index does not fit in ContractAddress");
    std::memcpy(address.data(), &i, sizeof(i));
    accounts.push_back(address);
  }
  return accounts;
}

void
seed_benchmark_native_token_ages(MempoolTestInfra &server,
                                 const std::vector<ContractAddress> &accounts)
{
  for (const ContractAddress &account : accounts) {
    server.set_native_tokens(account,
                             /*group=*/kNativeTokenAgeGroupToSchedule,
                             /*age=*/0,
                             /*num_native_tokens=*/5'000'000'000 * 10);
  }
}

void
bm_scheduler_process_transfers(benchmark::State &state)
{
  MempoolTestInfra server;
  std::shared_ptr<Scheduler> scheduler = server.mempool_coord_rpc().scheduler();
  const std::vector<ContractAddress> accounts =
      make_benchmark_accounts(static_cast<size_t>(state.range(0)));
  seed_benchmark_native_token_ages(server, accounts);

  DeltaChunk deltas;
  deltas.reserve(state.range(0));
  for (int i = 0; i < state.range(0); ++i) {
    deltas.push_back(Delta{
        .address = accounts[static_cast<size_t>(i)],
        .native_token_delta = to_xdr(static_cast<int128_t>(5'000'000'000)),
    });
  }
  std::vector<DeltaChunk> chunks;
  chunks.push_back(std::move(deltas));
  const BlockTransfers transfer{.block = 5,
                                .deltas = ChunkedVector<DeltaChunk>(
                                    std::move(chunks))};

  scheduler->read_average_native_token_ages(transfer)();

  for (auto _ : state) {
    state.PauseTiming();
    reset_cached_native_token_ages(*scheduler, accounts);
    state.ResumeTiming();
    scheduler->process_transfers(transfer)();
  }
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
BENCHMARK(bm_scheduler_process_transfers)
    ->Arg(1)
    ->Arg(4)
    ->Arg(16)
    ->Arg(64)
    ->UseRealTime()
    ->Unit(benchmark::kMicrosecond);

void
bm_scheduler_add_txs(benchmark::State &state)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const auto num_txs = static_cast<size_t>(state.range(0));

  for (auto _ : state) {
    MempoolTestInfra server;
    auto scheduler = server.mempool_coord_rpc().scheduler();
    const SignedTransactionBatch txs =
        generate_unsigned_txs(fib_client, num_txs);
    TransactionHashBatch tx_hashes;
    tx_hashes.reserve(txs.size());
    for (const SignedTransaction &tx : txs) {
      tx_hashes.push_back(sha256(tx.tx));
    }

    ElapsedTimer timer;
    scheduler->add_txs(txs, tx_hashes)();
    state.SetIterationTime(timer.elapsed());
    benchmark::DoNotOptimize(scheduler->size());
  }

  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) *
                          static_cast<int64_t>(num_txs));
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
BENCHMARK(bm_scheduler_add_txs)
    ->Arg(1)
    ->Arg(8)
    ->Arg(32)
    ->Arg(128)
    ->UseManualTime()
    ->Unit(benchmark::kMicrosecond);

void
bm_scheduler_record_transaction_outcomes(benchmark::State &state)
{
  Scheduler scheduler(/*current_block=*/0, nullptr);
  std::vector<TransactionHash> hashes(state.range(0));
  for (size_t i = 0; i < hashes.size(); ++i) {
    std::memcpy(hashes[i].data(), &i, sizeof(i));
  }
  BlockHeight height = 0;
  std::jthread lookup_reader;
  if (state.range(2)) {
    lookup_reader = std::jthread([&](const std::stop_token &stop) {
      while (!stop.stop_requested()) {
        benchmark::DoNotOptimize(
            scheduler.lookup_transaction_outcome(hashes.back()));
      }
    });
  }
  for (auto _ : state) {
    height += Scheduler::kTransactionOutcomeBlockLifetime;
    scheduler.set_current_block(height);
    [&]() -> x23::Async<void> {
      if (state.range(1)) {
        co_await scheduler.record_committed_transaction_outcomes(
            x23::span<const TransactionHash>(hashes), height);
      }
      else {
        for (const TransactionHash &hash : hashes) {
          scheduler.record_transaction_outcome(
              hash, SchedulerTransactionStatus::SchedulerTransactionSucceeded,
              height);
        }
      }
    }()();
  }
  state.SetItemsProcessed(state.iterations() * hashes.size());
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
BENCHMARK(bm_scheduler_record_transaction_outcomes)
    // Arguments: transaction count, use batching, concurrent outcome lookup.
    ->Args({1'000'000, 0, 0})
    ->Args({1'000'000, 1, 0})
    ->Args({1'000'000, 0, 1})
    ->Args({1'000'000, 1, 1})
    ->UseRealTime()
    ->Unit(benchmark::kMillisecond);

void
bm_scheduler_expire_transaction_outcomes(benchmark::State &state)
{
  Scheduler scheduler(/*current_block=*/0, nullptr);
  std::vector<TransactionHash> hashes(state.range(0));
  for (size_t i = 0; i < hashes.size(); ++i) {
    std::memcpy(hashes[i].data(), &i, sizeof(i));
  }
  for (auto _ : state) {
    scheduler.record_committed_transaction_outcomes(
        x23::span<const TransactionHash>(hashes), scheduler.current_block())();
    scheduler.set_current_block(scheduler.current_block() +
                                Scheduler::kTransactionOutcomeBlockLifetime -
                                1);
    ElapsedTimer timer;
    scheduler.increment_current_block()();
    state.SetIterationTime(timer.elapsed());
  }
  state.SetItemsProcessed(state.iterations() * hashes.size());
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
BENCHMARK(bm_scheduler_expire_transaction_outcomes)
    ->Arg(1'000'000)
    ->UseManualTime()
    ->Unit(benchmark::kMillisecond);

// A proposal with speculative ancestors replays the winning block's debits
// at commit. Keep the ages hot and exclude DB setup and resets from timing.
void
bm_scheduler_replay_ages(benchmark::State &state)
{
  MempoolTestInfra server;
  auto scheduler = server.mempool_coord_rpc().scheduler();
  const auto accounts = make_benchmark_accounts(10'000);
  seed_benchmark_native_token_ages(server, accounts);
  scheduler->read_average_native_token_ages(
      x23::XdrVec<ContractAddress>(accounts.begin(), accounts.end()))();

  const auto per_account =
      static_cast<size_t>(state.range(0)) / accounts.size();
  SignedTransactionBatch txs(accounts.size() * per_account);
  for (size_t i = 0; i < txs.size(); ++i) {
    auto &invocation = txs[i].tx.invocation;
    invocation.invoked_address = accounts[i / per_account];
    invocation.gas_limit = 5'000 + (i % 16);
  }
  if (state.range(1)) {
    std::mt19937 random(16);
    std::ranges::shuffle(txs, random);
  }

  for (auto _ : state) {
    reset_cached_native_token_ages(*scheduler, accounts);
    ElapsedTimer timer;
    scheduler->apply_committed_block_native_token_ages(txs,
                                                       /*block_height=*/5)();
    state.SetIterationTime(timer.elapsed());
  }
  state.SetItemsProcessed(state.iterations() * txs.size());
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
BENCHMARK(bm_scheduler_replay_ages)
    ->ArgsProduct({{10'000, 100'000, 500'000}, {0, 1}})
    ->ArgNames({"txs", "shuffle"})
    ->UseManualTime()
    ->Unit(benchmark::kMillisecond);

void
bm_scheduler_admit_large_batch(benchmark::State &state)
{
  MempoolTestInfra server;
  auto scheduler = server.mempool_coord_rpc().scheduler();
  const auto num_txs = static_cast<size_t>(state.range(0));
  const auto accounts = make_benchmark_accounts(10'000);
  seed_benchmark_native_token_ages(server, accounts);
  scheduler->read_average_native_token_ages(
      x23::XdrVec<ContractAddress>(accounts.begin(), accounts.end()))();

  fib_client_t fib_client(accounts[0]);
  const SignedTransaction prototype = generate_unsigned_txs(fib_client, 1)[0];
  SignedTransactionBatch txs(num_txs, prototype);
  TransactionHashBatch hashes(num_txs);
  WorkerPool::get_default_pool().for_each_parallel(
      std::views::iota(size_t{0}, num_txs), [&](size_t i) {
        txs[i].tx.invocation.invoked_address = accounts[i % accounts.size()];
        txs[i].tx.uniquifier.nonce = i;
        hashes[i] = sha256(txs[i].tx);
      });
  // Model a warmed-up e2e run: admission probes the outcome cache even for
  // new hashes, while millions of older committed outcomes are retained.
  {
    std::vector<TransactionHash> committed(state.range(1));
    for (size_t i = 0; i < committed.size(); ++i) {
      std::memcpy(committed[i].data(), &i, sizeof(i));
    }
    scheduler->record_committed_transaction_outcomes(
        x23::span<const TransactionHash>(committed), /*height=*/0)();
  }
  for (auto _ : state) {
    ElapsedTimer timer;
    const auto outcomes = scheduler->add_txs(txs, hashes)();
    state.SetIterationTime(timer.elapsed());
    benchmark::DoNotOptimize(outcomes);
    scheduler->remove_from_scheduler(
        x23::span<const TransactionHash>(hashes))();
  }
  state.SetItemsProcessed(state.iterations() * num_txs);
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
BENCHMARK(bm_scheduler_admit_large_batch)
    ->Args({1'000'000, 0})
    ->Args({1'000'000, 20'000'000})
    ->UseManualTime()
    ->Unit(benchmark::kMillisecond);

} // namespace

} // namespace hogd

int
main(int argc, char *argv[])
{
  int ret =
      hogd::hogd_init(argc, argv, /*do_print_version=*/false, LogLevel::kError);
  if (ret != 0) {
    return EXIT_FAILURE;
  }
  benchmark::Initialize(&argc, argv);
  benchmark::RunSpecifiedBenchmarks();
}
