#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <future>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <vector>

#include "hogd/base/coropoll.h"
#include "hogd/base/log.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/container/merkle/allocator.h"
#include "hogd/container/merkle/hex_array.h"
#include "hogd/container/merkle/merkle_trie.h"
#include "hogd/container/merkle/node.h"
#include "hogd/container/merkle/outbound_tree.h"
#include "outbound_queue.hh"
#include "types.hh"

namespace hogd {

namespace {

// As many messages as a sender may insert in one block by default.
constexpr size_t kMessagesPerSender = kDefaultMaxOutboundQueueBlockEntries;

// num_messages distinct messages, kMessagesPerSender from each sender, in no
// particular order. Senders and message ids are random.
std::vector<OutboundMessage>
make_messages(size_t num_messages)
{
  std::mt19937_64 rng(42);
  const auto fill = [&rng](std::array<uint8_t, 32> &bytes) {
    for (uint8_t &b : bytes) {
      b = static_cast<uint8_t>(rng());
    }
  };
  std::vector<OutboundMessage> messages(num_messages);
  ContractAddress sender;
  for (size_t i = 0; i < num_messages; ++i) {
    if (i % kMessagesPerSender == 0) {
      fill(sender);
    }
    messages[i].sender = sender;
    fill(messages[i].message_id);
  }
  std::ranges::shuffle(messages, rng);
  return messages;
}

// Runs func(chunk) on each of num_threads threads, over that many chunks of
// [0, total), and waits for them.
template<typename F>
void
run_chunks(WorkerPool &pool, size_t total, size_t num_threads, F func)
{
  std::vector<std::future<void>> futures;
  for (const ChunkRange &chunk : make_chunks(total, num_threads)) {
    futures.push_back(pool.submit([chunk, &func] { func(chunk); }));
  }
  for (std::future<void> &future : futures) {
    future.get();
  }
}

// A block of range(1) messages, inserted by range(0) threads.
void
insert(benchmark::State &state)
{
  const size_t num_threads = state.range(0);
  const std::vector<OutboundMessage> messages = make_messages(state.range(1));
  WorkerPool pool(static_cast<int>(num_threads));
  OutboundTree tree;

  for (auto _ : state) {
    run_chunks(pool, messages.size(), num_threads,
               [&](const ChunkRange &chunk) {
                 for (size_t i = chunk.start; i < chunk.end; ++i) {
                   CHECK(tree.insert(messages[i]));
                 }
               });
    state.PauseTiming();
    CHECK_EQ(tree.size(), messages.size());
    tree.clear();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * messages.size());
}
BENCHMARK(insert)
    ->ArgsProduct({{1, 2, 4, 8, 16}, {4096, 262144}})
    ->Unit(benchmark::kMillisecond)
    ->UseRealTime();

// The same block inserted into the Merkle-Patricia trie that TxsHash and
// EventsHash use, with each message as a key, for comparison.
void
insert_merkle_trie(benchmark::State &state)
{
  const size_t num_threads = state.range(0);
  std::vector<HexArray> keys;
  for (const OutboundMessage &message : make_messages(state.range(1))) {
    HexArray key(message.sender);
    key.append(HexArray(message.message_id));
    keys.push_back(key);
  }
  WorkerPool pool(static_cast<int>(num_threads));
  MerkleTriePrefix trie(Allocator<Node>::Type::kBump);

  for (auto _ : state) {
    run_chunks(pool, keys.size(), num_threads, [&](const ChunkRange &chunk) {
      for (size_t i = chunk.start; i < chunk.end; ++i) {
        CHECK(trie.insert(keys[i], std::span<const std::byte>()));
      }
    });
    state.PauseTiming();
    trie.clear();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * keys.size());
}
BENCHMARK(insert_merkle_trie)
    ->ArgsProduct({{1, 2, 4, 8, 16}, {4096, 262144}})
    ->Unit(benchmark::kMillisecond)
    ->UseRealTime();

// Every one of range(0) threads inserts all range(1) messages, so the threads
// race to add each one.
void
insert_same_messages(benchmark::State &state)
{
  const size_t num_threads = state.range(0);
  const std::vector<OutboundMessage> messages = make_messages(state.range(1));
  WorkerPool pool(static_cast<int>(num_threads));
  OutboundTree tree;

  for (auto _ : state) {
    run_chunks(pool, num_threads, num_threads, [&](const ChunkRange &) {
      for (const OutboundMessage &message : messages) {
        tree.insert(message);
      }
    });
    state.PauseTiming();
    CHECK_EQ(tree.size(), messages.size());
    tree.clear();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * messages.size() * num_threads);
}
BENCHMARK(insert_same_messages)
    ->ArgsProduct({{1, 2, 4, 8, 16}, {65536}})
    ->Unit(benchmark::kMillisecond)
    ->UseRealTime();

// range(0) threads each look up every message of a block of range(1).
void
contains(benchmark::State &state)
{
  const size_t num_threads = state.range(0);
  const std::vector<OutboundMessage> messages = make_messages(state.range(1));
  WorkerPool pool(static_cast<int>(num_threads));
  OutboundTree tree;
  for (const OutboundMessage &message : messages) {
    CHECK(tree.insert(message));
  }

  for (auto _ : state) {
    run_chunks(pool, num_threads, num_threads, [&](const ChunkRange &) {
      for (const OutboundMessage &message : messages) {
        CHECK(tree.contains(message));
      }
    });
  }
  state.SetItemsProcessed(state.iterations() * messages.size() * num_threads);
}
BENCHMARK(contains)
    ->ArgsProduct({{1, 2, 4, 8, 16}, {4096, 262144}})
    ->Unit(benchmark::kMillisecond)
    ->UseRealTime();

// The longest path there is: the messages of one sender whose ids each share
// a different number of leading bits with an id of all zeros. One sender can
// have kMessagesPerSender of them in a block.
void
insert_longest_path(benchmark::State &state)
{
  std::vector<OutboundMessage> messages(kMessagesPerSender);
  for (size_t i = 1; i < messages.size(); ++i) {
    const size_t bit = i - 1;
    messages[i].message_id[bit / 8] = static_cast<uint8_t>(0x80U >> (bit % 8));
  }
  OutboundTree tree;

  for (auto _ : state) {
    for (const OutboundMessage &message : messages) {
      CHECK(tree.insert(message));
    }
    state.PauseTiming();
    tree.clear();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * messages.size());
}
BENCHMARK(insert_longest_path)->Unit(benchmark::kMicrosecond);

// The root of a block of range(1) messages, hashed by up to range(0) threads.
void
root_hash(benchmark::State &state)
{
  const size_t num_threads = state.range(0);
  const std::vector<OutboundMessage> messages = make_messages(state.range(1));
  OutboundTree tree;
  for (const OutboundMessage &message : messages) {
    CHECK(tree.insert(message));
  }

  for (auto _ : state) {
    benchmark::DoNotOptimize(tree.root_hash(num_threads));
  }
  state.SetItemsProcessed(state.iterations() * messages.size());
}
BENCHMARK(root_hash)
    ->ArgsProduct({{1, 4, 16}, {256, 4096, 262144}})
    ->Unit(benchmark::kMicrosecond)
    ->UseRealTime();

// One proof from a block of range(0) messages.
void
prove(benchmark::State &state)
{
  const std::vector<OutboundMessage> messages = make_messages(state.range(0));
  OutboundTree tree;
  for (const OutboundMessage &message : messages) {
    CHECK(tree.insert(message));
  }

  size_t next = 0;
  for (auto _ : state) {
    std::optional<OutboundTree::Proof> proof =
        tree.prove(messages[next++ % messages.size()]);
    CHECK(proof.has_value());
    benchmark::DoNotOptimize(proof);
  }
}
BENCHMARK(prove)->Arg(256)->Arg(4096)->Arg(262144)->Unit(
    benchmark::kMicrosecond);

struct Init {
  Init()
  {
    // Initialize logging. This is needed for the CHECK macros.
    log_init(std::make_unique<ConsoleLogger>());
  }
};

// This runs [Init]'s constructor at program startup to do initialization.
Init init;

} // namespace

} // namespace hogd

BENCHMARK_MAIN();
