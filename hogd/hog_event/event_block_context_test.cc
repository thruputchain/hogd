#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <latch>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "event.hh"
#include "hogd/base/coropoll.h"
#include "hogd/base/log.h"
#include "hogd/base/string.h"
#include "hogd/base/test.h"
#include "hogd/base/types.h"
#include "hogd/container/merkle/outbound_tree.h"
#include "hogd/container/merkle/outbound_tree_test_util.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_event/event_block_context.h"
#include "hogd/init.h"
#include "hogd/xdr/encoded_tx_event_test_util.h"
#include "hogd/xdr/indexer_payload_validation.h"
#include "outbound_queue.hh"
#include "rpc_types.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/fileio.h"
#include "x23/serialize.h"
#include "x23/tests/death_test.h"
#include "x23/threadpool.h"
#include "x23/vec.h"

namespace hogd {

class EventBlockContextTest : public ::testing::Test {
public:
  static std::unordered_map<SHA256Hash, TxEventLog, SipHash24Hasher>
  parse_event_logs(std::string_view filename)
  {
    std::unordered_map<SHA256Hash, TxEventLog, SipHash24Hasher> event_logs;
    auto buf = x23::readfile(filename);
    if (!buf) {
      panic("failed to read file: {}", filename);
    }

    size_t offset = 0;
    TxEventLog log{};
    auto data = std::span(*buf);

    // The events file is a flat run of [TxEventLog][ProposedTransaction]
    // pairs. Both halves have to be walked to stay aligned, even though only
    // the logs are returned here.
    while (offset < buf->size()) {
      size_t n =
          x23::deserialize_from(&log, x23::BufView(data.subspan(offset)));
      offset += n;
      EXPECT_LT(offset, buf->size());
      if (offset >= buf->size()) {
        break;
      }
      ProposedTransaction body;
      offset +=
          x23::deserialize_from(&body, x23::BufView(data.subspan(offset)));
      auto it = event_logs.insert({log.tx_hash, log});
      EXPECT_TRUE(it.second);
      if (!it.second) {
        error("duplicate event log for tx hash: {}",
              encode_hex(std::as_bytes(std::span(log.tx_hash))));
      }
    }
    EXPECT_EQ(offset, buf->size());

    return event_logs;
  }

  TmpDir tmp_dir_;
  std::string temp_dir_ = tmp_dir_.directory();
};

namespace {
void
finish_file(EventBlockContext &context)
{
  context.finish_file_write()();
  context.finish_file(context.get_events_hash())();
}

TxEventLog
event_log_for(std::string_view tx)
{
  return TxEventLog{.tx_hash = sha256(std::as_bytes(std::span(tx))),
                    .events = {}};
}

} // namespace

TEST_F(EventBlockContextTest, BasicTest)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));
  context.executor_open_block();
  EXPECT_TRUE(context.add_event(
      EventPairCodec::encode(
          TxEventLog{.tx_hash = sha256(std::as_bytes(std::span("test"))),
                     .events = {TxEmittedEvent{
                         .contract_address = {"test_address"},
                         .serialized_event = {1, 2, 3},
                     }}},
          ProposedTransaction{}),
      {})());
  context.executor_close_block();

  finish_file(context);
  auto hash = context.get_events_hash();
  EXPECT_TRUE(std::filesystem::exists(
      EventBlockContext::final_events_filename(temp_dir_, hash)));

  auto event_logs = parse_event_logs(
      EventBlockContext::final_events_filename(temp_dir_, hash));
  EXPECT_EQ(event_logs.size(), 1);
  EXPECT_EQ(event_logs.begin()->first,
            sha256(std::as_bytes(std::span("test"))));
  EXPECT_EQ(event_logs.begin()->second.events.size(), 1);
  EXPECT_EQ(event_logs.begin()->second.events[0].contract_address,
            ContractAddress{"test_address"});
}

TEST_F(EventBlockContextTest, TestEmptyBlockWithExecutor)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));
  context.executor_open_block();
  context.executor_close_block();
  finish_file(context);
  auto hash = context.get_events_hash();
  EXPECT_TRUE(std::filesystem::exists(
      EventBlockContext::final_events_filename(temp_dir_, hash)));
  auto event_logs = parse_event_logs(
      EventBlockContext::final_events_filename(temp_dir_, hash));
}

TEST_F(EventBlockContextTest, TestEmptyBlockNoExecutor)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));
  finish_file(context);
  auto hash = context.get_events_hash();
  EXPECT_TRUE(std::filesystem::exists(
      EventBlockContext::final_events_filename(temp_dir_, hash)));
  auto event_logs = parse_event_logs(
      EventBlockContext::final_events_filename(temp_dir_, hash));
}

TEST_F(EventBlockContextTest, OutboundHashHoldsEachMessageOfTheBlockOnce)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));
  context.executor_open_block();
  // Five messages, out of order, spread over three transactions, two of them
  // sent again by a later transaction.
  const std::vector<OutboundMessage> first = {filled_message(0x02, 0xa1),
                                              filled_message(0x01, 0xa3)};
  const std::vector<OutboundMessage> second = {filled_message(0x01, 0xa0),
                                               filled_message(0x02, 0xa1)};
  const std::vector<OutboundMessage> third = {filled_message(0x03, 0xa0),
                                              filled_message(0x02, 0xa0),
                                              filled_message(0x01, 0xa3)};
  EXPECT_TRUE(context.add_event(EventPairCodec::encode(event_log_for("a"),
                                                       ProposedTransaction{}),
                                first)());
  EXPECT_TRUE(context.add_event(EventPairCodec::encode(event_log_for("b"),
                                                       ProposedTransaction{}),
                                second)());
  EXPECT_TRUE(context.add_event(EventPairCodec::encode(event_log_for("c"),
                                                       ProposedTransaction{}),
                                third)());
  context.executor_close_block();
  finish_file(context);

  // The tree of the five distinct messages, each once.
  OutboundTree expected;
  for (const auto &message :
       {first[0], first[1], second[0], third[0], third[1]}) {
    EXPECT_TRUE(expected.insert(message));
  }
  EXPECT_EQ(context.get_outbound_hash(), expected.root_hash(1));
}

TEST_F(EventBlockContextTest,
       RecycledContextStartsWithNoEventsOrOutboundMessages)
{
  EventBlockContext first(temp_dir_, 1,
                          EventBlockContext::create_events_file(temp_dir_, 1));
  first.executor_open_block();
  EXPECT_TRUE(first.add_event(EventPairCodec::encode(event_log_for("a"),
                                                     ProposedTransaction{}),
                              std::vector{filled_message(0x01, 0xa0)})());
  first.executor_close_block();
  finish_file(first);

  EventBlockContext second(temp_dir_, 2, first.extract_data(),
                           EventBlockContext::create_events_file(temp_dir_, 2));
  second.executor_open_block();
  second.executor_close_block();
  finish_file(second);

  EXPECT_EQ(second.get_outbound_hash(), OutboundTree().root_hash(1));
  EXPECT_EQ(second.get_events_hash(),
            compute_indexer_outbox_event_root({}, {}));
}

// What happens if there's a conflict on a filename
TEST_F(EventBlockContextTest, TestDuplicateEventBlocks)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));
  context.executor_open_block();
  EXPECT_TRUE(context.add_event(
      EventPairCodec::encode(
          TxEventLog{.tx_hash = sha256(std::as_bytes(std::span("test"))),
                     .events = {TxEmittedEvent{
                         .contract_address = {"test_address"},
                         .serialized_event = {1, 2, 3},
                     }}},
          ProposedTransaction{}),
      {})());
  context.executor_close_block();
  finish_file(context);
  auto hash = context.get_events_hash();
  EXPECT_TRUE(std::filesystem::exists(
      EventBlockContext::final_events_filename(temp_dir_, hash)));
  auto event_logs = parse_event_logs(
      EventBlockContext::final_events_filename(temp_dir_, hash));
  EXPECT_EQ(event_logs.size(), 1);
  EXPECT_EQ(event_logs.begin()->first,
            sha256(std::as_bytes(std::span("test"))));

  EventBlockContext context2(temp_dir_, 2,
                             EventBlockContext::create_events_file(temp_dir_,
                                                                   2));
  context2.executor_open_block();
  EXPECT_TRUE(context2.add_event(
      EventPairCodec::encode(
          TxEventLog{.tx_hash = sha256(std::as_bytes(std::span("test"))),
                     .events = {TxEmittedEvent{
                         .contract_address = {"test_address"},
                         .serialized_event = {1, 2, 3},
                     }}},
          ProposedTransaction{}),
      {})());
  context2.executor_close_block();
  finish_file(context2);
  auto hash2 = context2.get_events_hash();
  EXPECT_EQ(hash, hash2);
  auto event_logs2 = parse_event_logs(
      EventBlockContext::final_events_filename(temp_dir_, hash2));
  EXPECT_EQ(event_logs2.size(), 1);
  EXPECT_EQ(event_logs2.begin()->first,
            sha256(std::as_bytes(std::span("test"))));
  EXPECT_EQ(event_logs2.begin()->second.events.size(), 1);
  EXPECT_EQ(event_logs2.begin()->second.events[0].contract_address,
            ContractAddress{"test_address"});

  EXPECT_EQ(EventBlockContext::final_events_filename(temp_dir_, hash),
            EventBlockContext::final_events_filename(temp_dir_, hash2));
}

TEST_F(EventBlockContextTest, DifferentBlocksHaveDifferentHashes)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));
  context.executor_open_block();
  EXPECT_TRUE(context.add_event(
      EventPairCodec::encode(
          TxEventLog{.tx_hash = sha256(std::as_bytes(std::span("test"))),
                     .events = {TxEmittedEvent{
                         .contract_address = {"test_address"},
                         .serialized_event = {1, 2, 3},
                     }}},
          ProposedTransaction{}),
      {})());
  context.executor_close_block();
  finish_file(context);
  auto hash = context.get_events_hash();
  EXPECT_TRUE(std::filesystem::exists(
      EventBlockContext::final_events_filename(temp_dir_, hash)));
  auto event_logs = parse_event_logs(
      EventBlockContext::final_events_filename(temp_dir_, hash));
  EXPECT_EQ(event_logs.size(), 1);
  EXPECT_EQ(event_logs.begin()->first,
            sha256(std::as_bytes(std::span("test"))));

  EventBlockContext context2(temp_dir_, 2,
                             EventBlockContext::create_events_file(temp_dir_,
                                                                   2));
  context2.executor_open_block();
  EXPECT_TRUE(context2.add_event(
      EventPairCodec::encode(
          TxEventLog{.tx_hash = sha256(std::as_bytes(std::span("test"))),
                     .events = {TxEmittedEvent{
                         .contract_address = {"address_test"},
                         .serialized_event = {1, 2, 3},
                     }}},
          ProposedTransaction{}),
      {})());
  context2.executor_close_block();
  finish_file(context2);
  auto hash2 = context2.get_events_hash();
  EXPECT_NE(hash, hash2);
  auto event_logs2 = parse_event_logs(
      EventBlockContext::final_events_filename(temp_dir_, hash2));
  EXPECT_EQ(event_logs2.size(), 1);
  EXPECT_EQ(event_logs2.begin()->first,
            sha256(std::as_bytes(std::span("test"))));
  EXPECT_EQ(event_logs2.begin()->second.events.size(), 1);
  EXPECT_EQ(event_logs2.begin()->second.events[0].contract_address,
            ContractAddress{"address_test"});

  EXPECT_NE(EventBlockContext::final_events_filename(temp_dir_, hash),
            EventBlockContext::final_events_filename(temp_dir_, hash2));
}

// Test that abandoning a block and then trying to write an event doesn't crash
TEST_F(EventBlockContextTest, AbandonThenAddEvent)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));
  context.executor_open_block();

  // Add an initial event to potentially trigger async buffer flushing
  EXPECT_TRUE(context.add_event(
      EventPairCodec::encode(
          TxEventLog{.tx_hash = sha256(std::as_bytes(std::span("event1"))),
                     .events = {TxEmittedEvent{
                         .contract_address = {"test_address"},
                         .serialized_event = {1, 2, 3},
                     }}},
          ProposedTransaction{}),
      {})());
  // Abandon the block - this should wait for any pending writes to complete
  context.await_abandon()();

  // Try to add an event after abandoning - this shouldn't crash
  // The event won't be written to the file (since state is kAbandoned),
  // but it should still update the events hash and not panic.
  // open_executor_handles_ is still > 0 (abandon doesn't decrement it).
  EXPECT_TRUE(context.add_event(
      EventPairCodec::encode(
          TxEventLog{.tx_hash = sha256(std::as_bytes(std::span("event2"))),
                     .events = {TxEmittedEvent{
                         .contract_address = {"test_address2"},
                         .serialized_event = {4, 5, 6},
                     }}},
          ProposedTransaction{}),
      {})());

  // Verify the context can be destroyed without issues
  // (destructor asserts state is not kActive and pending_writes is 0)
}

// Test multiple executors opening and closing handles
TEST_F(EventBlockContextTest, MultipleExecutors)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));

  // Three executors open handles
  context.executor_open_block();
  context.executor_open_block();
  context.executor_open_block();

  // Add some events
  EXPECT_TRUE(context.add_event(
      EventPairCodec::encode(TxEventLog{.tx_hash = sha256(
                                            std::as_bytes(std::span("test1"))),
                                        .events = {TxEmittedEvent{
                                            .contract_address = {"address1"},
                                            .serialized_event = {1, 2, 3},
                                        }}},
                             ProposedTransaction{}),
      {})());

  // First executor closes
  context.executor_close_block();

  // Add more events (2 executors still open)
  EXPECT_TRUE(context.add_event(
      EventPairCodec::encode(TxEventLog{.tx_hash = sha256(
                                            std::as_bytes(std::span("test2"))),
                                        .events = {TxEmittedEvent{
                                            .contract_address = {"address2"},
                                            .serialized_event = {4, 5, 6},
                                        }}},
                             ProposedTransaction{}),
      {})());

  // Second executor closes
  context.executor_close_block();

  // Third executor closes - should trigger all_executors_closed
  context.executor_close_block();

  // Verify await completes immediately since all are closed
  context.await_all_executors_closed()();

  finish_file(context);
  auto hash = context.get_events_hash();
  auto event_logs = parse_event_logs(
      EventBlockContext::final_events_filename(temp_dir_, hash));
  EXPECT_EQ(event_logs.size(), 2);
}

// Test that await_all_executors_closed waits for all executors
TEST_F(EventBlockContextTest, AwaitWaitsForAllExecutors)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));

  // Open 2 executors
  context.executor_open_block();
  context.executor_open_block();

  // Spawn a task that waits for all executors
  std::atomic<bool> await_completed = false;
  std::latch await_started(1);
  auto async = [&context, &await_completed,
                &await_started](this auto) -> x23::Async<void> {
    co_await default_threadpool().bg();
    await_started.count_down();
    co_await context.await_all_executors_closed();
    await_completed.store(true, std::memory_order_release);
  }();

  await_started.wait();

  // Await should not have completed yet
  EXPECT_FALSE(await_completed.load(std::memory_order_acquire));

  // Close first executor
  context.executor_close_block();

  // Still should not be complete
  EXPECT_FALSE(await_completed.load(std::memory_order_acquire));

  // Close second executor - now await should complete
  context.executor_close_block();
  async();

  EXPECT_TRUE(await_completed.load(std::memory_order_acquire));

  finish_file(context);
}

// Test await when already all closed
TEST_F(EventBlockContextTest, AwaitWhenAlreadyClosed)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));

  context.executor_open_block();
  context.executor_close_block();

  // Await should complete immediately
  context.await_all_executors_closed()();

  // Multiple awaits should all work
  context.await_all_executors_closed()();
  context.await_all_executors_closed()();

  finish_file(context);
}

// Test await when no executors ever opened
TEST_F(EventBlockContextTest, AwaitWithNoExecutors)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));

  // Await should complete immediately when counter is 0
  context.await_all_executors_closed()();

  finish_file(context);
}

// Note: executor_close_block() CHECKs against underflow (a close without a
// matching open), in all build types -- block ids are never reused, so an
// unmatched close is an executor bug, and a wrapped count would wedge
// await_all_executors_closed() forever. Not practical to test with
// EXPECT_DEATH due to destructor assertions conflicting with the death test
// framework.

// Test multiple concurrent awaits (validates futex broadcast)
TEST_F(EventBlockContextTest, MultipleConcurrentAwaits)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));
  context.executor_open_block();

  std::atomic<int> completed_awaits = 0;
  std::latch awaiters_started(3);

  // Spawn 3 concurrent awaiters
  auto awaiter = [&context, &completed_awaits,
                  &awaiters_started](this auto) -> x23::Async<void> {
    co_await default_threadpool().bg();
    awaiters_started.count_down();
    co_await context.await_all_executors_closed();
    completed_awaits.fetch_add(1, std::memory_order_release);
  };

  auto async1 = awaiter();
  auto async2 = awaiter();
  auto async3 = awaiter();

  awaiters_started.wait();
  EXPECT_EQ(completed_awaits.load(), 0);

  // Close executor - all 3 awaits should complete
  context.executor_close_block();

  async1();
  async2();
  async3();

  EXPECT_EQ(completed_awaits.load(), 3);

  finish_file(context);
}

// Stress test: blast events from 128 threads to exercise the concurrent buffer
// flush path in write_event (buffers_->buf >= 500 KiB).  This validates the
// fix for extracting the PerThread buffer before co_await; without the fix,
// write_event would resolve buffers_-> on the wrong thread after resuming.
//
// Note: the kFinishing data-preservation path (where write_event puts extracted
// data back into buffers_->buf) cannot be targeted here.  In valid usage,
// finish_file_write requires open_executor_handles_ == 0, so all add_event
// calls have completed before kFinishing is set.  The kFinishing guard in
// write_event is purely defensive.
TEST_F(EventBlockContextTest, StressWriteEventDuringFinish)
{
  // Use large payloads so each thread's PerThread buffer crosses
  // kBufferThreshold (500 KiB) quickly, forcing the flush code path.
  constexpr size_t kNumThreads = 128;
  constexpr size_t kEventsPerThread = 20;
  constexpr size_t kPayloadSize = 512;

  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));
  context.executor_open_block();

  std::atomic<size_t> events_accepted{0};
  std::atomic<bool> any_event_accepted{false};

  // Each thread adds events with unique hashes and large payloads.
  std::vector<x23::Async<void>> producers;
  producers.reserve(kNumThreads);
  for (size_t t = 0; t < kNumThreads; t++) {
    producers.push_back([](EventBlockContext &context,
                           std::atomic<size_t> &events_accepted,
                           std::atomic<bool> &any_event_accepted,
                           size_t t) -> x23::Async<void> {
      co_await default_threadpool().bg();
      for (size_t i = 0; i < kEventsPerThread; i++) {
        uint64_t idx = (t * kEventsPerThread) + i;
        auto hash = sha256(std::as_bytes(std::span(&idx, 1)));
        x23::Vec<uint8_t, kMaxEventLength> payload;
        payload.resize(kPayloadSize);
        std::memcpy(payload.data(), &idx, sizeof(idx));

        TxEventLog event{
            .tx_hash = hash,
            .events = {TxEmittedEvent{
                .contract_address = {},
                .num_topics = 0,
                .serialized_event = payload,
            }},
        };
        if (co_await context.add_event(
                EventPairCodec::encode(std::move(event), ProposedTransaction{}),
                {})) {
          events_accepted.fetch_add(1, std::memory_order_relaxed);
          any_event_accepted.store(true, std::memory_order_release);
        }
      }
    }(context, events_accepted, any_event_accepted, t));
  }

  // Wait until at least one producer has successfully added an event before
  // closing the executor.  The bare sleep_for(1ms) was insufficient under
  // ASAN+Release where coroutine scheduling overhead could prevent any
  // producer from completing add_event within the window.
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (!any_event_accepted.load(std::memory_order_acquire)) {
    if (std::chrono::steady_clock::now() > deadline) {
      FAIL() << "Timed out waiting for any producer to accept an event";
    }
    std::this_thread::yield();
  }

  context.executor_close_block();

  // Drain all producers.
  for (auto &p : producers) {
    p();
  }

  finish_file(context);
  auto hash = context.get_events_hash();

  // The hash sums what each thread added.
  auto pairs = read_final_events_file(temp_dir_, hash);
  ASSERT_TRUE(pairs.has_value()) << pairs.error();
  EXPECT_EQ(hash, compute_indexer_outbox_event_root(pairs->event_logs,
                                                    pairs->tx_bodies));

  // Parse the output and verify that every accepted event is present.
  auto event_logs = parse_event_logs(
      EventBlockContext::final_events_filename(temp_dir_, hash));

  size_t accepted = events_accepted.load(std::memory_order_relaxed);
  EXPECT_GT(accepted, 0UL);
  EXPECT_EQ(event_logs.size(), accepted);
}

// Regression test for stale all_writes_done_ futex (issue #1551).
// Forces two async flush epochs on a single-worker pool, then calls
// finish_file_write().  Without the fix, the stale futex causes a deadlock
// (ctest --timeout catches it).
TEST_F(EventBlockContextTest, TwoFlushEpochsDoNotDeadlock)
{
  x23::ThreadPool pool(1);
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));
  context.executor_open_block();

  [](x23::ThreadPool &pool, EventBlockContext &context) -> x23::Async<void> {
    co_await pool.bg();

    for (int i = 0; i < 600; i++) {
      SHA256Hash hash{};
      std::memcpy(hash.data(), &i, sizeof(i));
      x23::Vec<uint8_t, kMaxEventLength> payload;
      payload.resize(1024);
      std::memcpy(payload.data(), &i, sizeof(i));
      co_await context.add_event(EventPairCodec::encode(
                                     TxEventLog{
                                         .tx_hash = hash,
                                         .events = {TxEmittedEvent{
                                             .contract_address = {},
                                             .num_topics = 0,
                                             .serialized_event =
                                                 std::move(payload),
                                         }},
                                     },
                                     ProposedTransaction{}),
                                 {});
    }

    // Yield so the first flush epoch completes on the single worker.
    co_await pool.bg();

    for (int i = 600; i < 1200; i++) {
      SHA256Hash hash{};
      std::memcpy(hash.data(), &i, sizeof(i));
      x23::Vec<uint8_t, kMaxEventLength> payload;
      payload.resize(1024);
      std::memcpy(payload.data(), &i, sizeof(i));
      co_await context.add_event(EventPairCodec::encode(
                                     TxEventLog{
                                         .tx_hash = hash,
                                         .events = {TxEmittedEvent{
                                             .contract_address = {},
                                             .num_topics = 0,
                                             .serialized_event =
                                                 std::move(payload),
                                         }},
                                     },
                                     ProposedTransaction{}),
                                 {});
    }

    context.executor_close_block();
    co_await context.finish_file_write();
    co_await context.finish_file(context.get_events_hash());
  }(pool, context)();
}

} // namespace hogd

int
main(int argc, char *argv[])
{
  auto ret = hogd::hogd_init(argc, argv, false);
  if (ret != 0)
    return ret;
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

// Test the stream-writeback path with an actual payload above the threshold.
#ifdef __linux__
namespace hogd {
namespace {
void
add_writeback_test_payload(EventBlockContext &context)
{
  for (uint64_t i = 0; i < 140; ++i) {
    ProposedTransaction body{};
    body.signed_tx.tx.invocation.calldata.resize(256 * 1024, 0x5a);
    body.signed_tx.tx.uniquifier.nonce = i;
    TxEventLog event{};
    event.tx_hash = sha256(body.signed_tx.tx);
    EXPECT_TRUE(context.add_event(EventPairCodec::encode(std::move(event),
                                                         std::move(body)),
                                  {})());
  }
}
} // namespace

TEST_F(EventBlockContextTest, StreamWritebackUnsupportedStillDurablyCloses)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));
  context.set_stream_writeback_test_hook([](int, auto start, auto length) {
    EXPECT_EQ(start, 0);
    EXPECT_GE(length, 32 * 1024 * 1024);
    return EOPNOTSUPP;
  });
  context.executor_open_block();
  add_writeback_test_payload(context);
  context.executor_close_block();
  finish_file(context);
  const auto hash = context.get_events_hash();
  EXPECT_EQ(context.log_stats.writeback_count, 1);
  EXPECT_TRUE(context.log_stats.writeback_unsupported);
  EXPECT_EQ(context.log_stats.writeback_bytes, 0);
  EXPECT_GT(context.log_stats.payload_bytes, 32U * 1024 * 1024);
  auto path = EventBlockContext::final_events_filename(temp_dir_, hash);
  EXPECT_EQ(std::filesystem::file_size(path), context.log_stats.payload_bytes);
  auto recovered = read_final_events_file(temp_dir_, hash);
  ASSERT_TRUE(recovered.has_value());
  ASSERT_EQ(recovered->tx_bodies.size(), 140);
  ASSERT_EQ(recovered->event_logs.size(), 140);
  std::vector<bool> seen(140);
  for (size_t i = 0; i < recovered->tx_bodies.size(); ++i) {
    const auto &body = recovered->tx_bodies[i];
    const auto id = body.signed_tx.tx.uniquifier.nonce;
    ASSERT_LT(id, seen.size());
    EXPECT_FALSE(seen[id]);
    seen[id] = true;
    EXPECT_EQ(recovered->event_logs[i].tx_hash, sha256(body.signed_tx.tx));
    EXPECT_EQ(body.signed_tx.tx.invocation.calldata.size(), 256U * 1024);
  }
}

TEST_F(EventBlockContextTest, StreamWritebackRetriesInterruptedHint)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));
  int calls = 0;
  context.set_stream_writeback_test_hook(
      [&](int, auto, auto) { return ++calls == 1 ? EINTR : 0; });
  context.executor_open_block();
  add_writeback_test_payload(context);
  context.executor_close_block();
  finish_file(context);
  EXPECT_EQ(calls, 2);
  EXPECT_EQ(context.log_stats.writeback_count, 1);
  EXPECT_FALSE(context.log_stats.writeback_unsupported);
  EXPECT_GT(context.log_stats.writeback_bytes, 0U);
  EXPECT_TRUE(
      read_final_events_file(temp_dir_, context.get_events_hash()).has_value());
}

TEST_F(EventBlockContextTest, OptionalStreamWritebackErrorsFallBack)
{
  // All optional failures leave the mandatory final file+directory sync.
  const int errors[] = {
      ENOSYS, EINVAL, ESPIPE, EPERM, EACCES, ENOMEM, EAGAIN, EINTR,
  };
  BlockID id = 1;
  for (int err : errors) {
    EventBlockContext context(temp_dir_, id,
                              EventBlockContext::create_events_file(temp_dir_,
                                                                    id));
    ++id;
    int calls = 0;
    context.set_stream_writeback_test_hook([&](int, auto, auto) {
      ++calls;
      return err;
    });
    context.executor_open_block();
    add_writeback_test_payload(context);
    context.executor_close_block();
    finish_file(context);
    EXPECT_EQ(calls, err == EINTR ? 3 : 1);
    EXPECT_TRUE(context.log_stats.writeback_unsupported);
    EXPECT_EQ(context.log_stats.writeback_count, 1U);
    EXPECT_EQ(context.log_stats.writeback_bytes, 0U);
    auto root = context.get_events_hash();
    auto file = EventBlockContext::final_events_filename(temp_dir_, root);
    EXPECT_TRUE(read_final_events_file(temp_dir_, root).has_value());
    EXPECT_EQ(std::filesystem::file_size(file),
              context.log_stats.payload_bytes);
    // Direct contexts do not use the RPC layer's shared-name reference count;
    // this iteration has no other live holder, so clean its published file.
    std::filesystem::remove(file);
  }
}

using EventBlockContextDeathTest = EventBlockContextTest;

TEST_F(EventBlockContextDeathTest, NoSpaceOnCloseNamesEventsFile)
{
  x23::UniqueFd full(open("/dev/full", O_WRONLY));
  ASSERT_TRUE(full);
  X23_EXPECT_DEATH(
      {
        EventBlockContext context("event-work", 42, std::move(full));
        context.executor_open_block();
        EXPECT_TRUE(context.add_event(
            EventPairCodec::encode(TxEventLog{}, ProposedTransaction{}), {})());
        context.executor_close_block();
        context.finish_file_write()();
      },
      R"(event-work/42\.events_temp.*No space left on device)");
}

TEST_F(EventBlockContextDeathTest, StreamWritebackIOErrorFailsStop)
{
  X23_EXPECT_DEATH(
      {
        EventBlockContext context(
            temp_dir_, 1, EventBlockContext::create_events_file(temp_dir_, 1));
        context.set_stream_writeback_test_hook(
            [](int, auto, auto) { return EIO; });
        context.executor_open_block();
        add_writeback_test_payload(context);
        context.executor_close_block();
        finish_file(context);
      },
      "failed to initiate event file writeback");
}

TEST_F(EventBlockContextDeathTest, StreamWritebackNoSpaceFailsStop)
{
  X23_EXPECT_DEATH(
      {
        EventBlockContext context(
            temp_dir_, 1, EventBlockContext::create_events_file(temp_dir_, 1));
        context.set_stream_writeback_test_hook(
            [](int, auto, auto) { return ENOSPC; });
        context.executor_open_block();
        add_writeback_test_payload(context);
        context.executor_close_block();
        finish_file(context);
      },
      "failed to initiate event file writeback");
}

TEST_F(EventBlockContextTest, AbandonWaitsForOutstandingStreamWriteback)
{
  EventBlockContext context(temp_dir_, 1,
                            EventBlockContext::create_events_file(temp_dir_,
                                                                  1));
  std::latch entered(1), release(1), finished(1);
  context.set_stream_writeback_test_hook([&](int fd, auto, auto) {
    entered.count_down();
    release.wait();
    EXPECT_GE(fcntl(fd, F_GETFD), 0);
    return 0;
  });
  context.executor_open_block();
  // Even with one pool worker blocked in the hook, the test thread must be
  // free to request abandonment and release it. The producer can be waiting
  // for an append-lock continuation on that same worker.
  std::thread producer([&] { add_writeback_test_payload(context); });
  entered.wait();
  auto abandoned = context.await_abandon();
  // The coroutine starts eagerly and cannot finish until its pending range
  // writeback leaves the fd-pinning pending write count.
  abandoned([&finished] { finished.count_down(); });
  EXPECT_FALSE(finished.try_wait());
  release.count_down();
  finished.wait();
  producer.join();
  EXPECT_EQ(context.log_stats.writeback_count, 1);
  EXPECT_GT(context.log_stats.writeback_bytes, 0U);
  context.delete_events_file();
  EXPECT_FALSE(std::filesystem::exists(
      EventBlockContext::temp_events_filename(temp_dir_, 1)));
}
} // namespace hogd
#endif
