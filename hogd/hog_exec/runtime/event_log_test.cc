#include "hogd/hog_exec/runtime/event_log.h"

#include <algorithm>
#include <cstddef>
#include <span>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "event.hh"
#include "exec_result.hh"
#include "hogd/base/types.h"
#include "hogd/hog_event/utilities.h"
#include "transaction.hh"
#include "types.hh"
#include "x23/serialize.h"
#include "x23/vec.h"
#include "x23/x23.h"

namespace hogd {
namespace {

ContractAddress
address(uint8_t fill)
{
  ContractAddress out;
  out.fill(fill);
  return out;
}

std::vector<std::byte>
payload(size_t len, uint8_t seed)
{
  std::vector<std::byte> out(len);
  for (size_t i = 0; i < len; ++i) {
    out[i] = static_cast<std::byte>(seed + i);
  }
  return out;
}

// Appends an event to both the log and the vector it should encode.
void
append_event(EventLog &log, x23::Vec<TxEmittedEvent> &expected,
             uint8_t address_fill, uint32_t num_topics, size_t len)
{
  const std::vector<std::byte> bytes = payload(len, address_fill);
  std::ranges::copy(bytes,
                    log.append(address(address_fill), num_topics, len).begin());
  expected.push_back(
      make_tx_emitted_event(address(address_fill), num_topics, bytes));
}

// Lengths on both sides of each XDR padding boundary, and the largest event.
constexpr size_t kLengths[] = {0, 1, 2, 3, 4, 5, 32, 33, 96, 127, 1023, 1024};

TEST(EventLog, StartsEmpty)
{
  EventLog log;
  EXPECT_TRUE(log.empty());
  EXPECT_EQ(log.size(), 0U);
  EXPECT_TRUE(log.to_vec().empty());
  EXPECT_EQ(x23::serialize(log), x23::serialize(x23::Vec<TxEmittedEvent>{}));
}

TEST(EventLog, HoldsWhatWasAppended)
{
  EventLog log;
  x23::Vec<TxEmittedEvent> expected;
  uint8_t fill = 1;
  for (size_t len : kLengths) {
    append_event(log, expected, fill, fill % 4, len);
    ++fill;
  }
  EXPECT_FALSE(log.empty());
  EXPECT_EQ(log.size(), expected.size());
  EXPECT_EQ(log.to_vec(), expected);
}

// The executor sends the log where the event server reads a vector of
// TxEmittedEvent, so the two have to be the same bytes.
TEST(EventLog, SerializesAsAVectorOfEvents)
{
  EventLog log;
  x23::Vec<TxEmittedEvent> expected;
  uint8_t fill = 1;
  for (size_t len : kLengths) {
    append_event(log, expected, fill, fill % 4, len);
    ++fill;
    EXPECT_EQ(x23::serialize(log), x23::serialize(expected));
  }

  x23::Vec<TxEmittedEvent, kMaxEventsPerTransaction> decoded;
  x23::deserialize(&decoded, x23::serialize(log));
  EXPECT_TRUE(std::ranges::equal(decoded, expected));
}

TEST(EventLog, RewindDropsWhatFollowedTheMark)
{
  EventLog log;
  x23::Vec<TxEmittedEvent> expected;
  append_event(log, expected, 1, 1, 40);
  append_event(log, expected, 2, 2, 70);

  const EventLog::Mark mark = log.mark();
  x23::Vec<TxEmittedEvent> dropped;
  append_event(log, dropped, 3, 3, 100);
  append_event(log, dropped, 4, 0, 5);
  EXPECT_EQ(log.size(), 4U);
  EXPECT_EQ(log.to_vec(mark), dropped);

  log.rewind(mark);
  EXPECT_EQ(log.size(), 2U);
  EXPECT_EQ(log.to_vec(), expected);
  EXPECT_TRUE(log.to_vec(mark).empty());
  EXPECT_EQ(x23::serialize(log), x23::serialize(expected));
}

// A frame's mark sits inside its parent's, and rolling back the parent takes
// the child's committed events with it.
TEST(EventLog, MarksNest)
{
  EventLog log;
  x23::Vec<TxEmittedEvent> root;
  append_event(log, root, 1, 0, 8);

  const EventLog::Mark parent = log.mark();
  x23::Vec<TxEmittedEvent> parent_events;
  append_event(log, parent_events, 2, 1, 33);

  const EventLog::Mark child = log.mark();
  x23::Vec<TxEmittedEvent> child_events;
  append_event(log, child_events, 3, 2, 65);

  EXPECT_EQ(log.to_vec(child), child_events);
  // The child commits: its events are now among its parent's.
  x23::Vec<TxEmittedEvent> parent_and_child = parent_events;
  parent_and_child.append_range(child_events);
  EXPECT_EQ(log.to_vec(parent), parent_and_child);

  log.rewind(parent);
  EXPECT_EQ(log.to_vec(), root);
}

// The buffer is reused after a rewind, so an event shorter than the one it
// replaces must not inherit that one's bytes as its padding.
TEST(EventLog, PaddingIsZeroAfterARewind)
{
  EventLog log;
  x23::Vec<TxEmittedEvent> expected;
  append_event(log, expected, 1, 0, 16);

  const EventLog::Mark mark = log.mark();
  x23::Vec<TxEmittedEvent> dropped;
  append_event(log, dropped, 0xFF, 3, 1024);
  log.rewind(mark);

  for (size_t len : {1UZ, 2UZ, 3UZ, 5UZ}) {
    append_event(log, expected, 0xEE, 1, len);
  }
  EXPECT_EQ(x23::serialize(log), x23::serialize(expected));
  EXPECT_EQ(log.to_vec(), expected);
}

// A transaction that keeps logging and rolling back, as one whose child
// frames fail in a loop does, stays within the buffer its largest state
// needed.
TEST(EventLog, RepeatedRollbackReusesTheBuffer)
{
  EventLog log;
  x23::Vec<TxEmittedEvent> expected;
  append_event(log, expected, 1, 0, 8);
  const EventLog::Mark mark = log.mark();

  const uint8_t *buffer = nullptr;
  for (size_t round = 0; round < 100; ++round) {
    x23::Vec<TxEmittedEvent> dropped;
    for (size_t i = 0; i < 50; ++i) {
      append_event(log, dropped, 2, 1, 1024);
    }
    if (round == 0) {
      buffer = log.wire().data();
    }
    EXPECT_EQ(log.wire().data(), buffer);
    log.rewind(mark);
  }
  EXPECT_EQ(log.to_vec(), expected);
}

TEST(EventLog, ClearDropsEverything)
{
  EventLog log;
  x23::Vec<TxEmittedEvent> scratch;
  append_event(log, scratch, 1, 1, 50);
  append_event(log, scratch, 2, 2, 60);
  log.clear();
  EXPECT_TRUE(log.empty());
  EXPECT_TRUE(log.to_vec().empty());

  x23::Vec<TxEmittedEvent> expected;
  append_event(log, expected, 3, 3, 70);
  EXPECT_EQ(log.to_vec(), expected);
}

TEST(EventLog, MoveLeavesTheSourceEmpty)
{
  EventLog log;
  x23::Vec<TxEmittedEvent> expected;
  append_event(log, expected, 1, 1, 50);
  append_event(log, expected, 2, 2, 60);

  EventLog taken = std::move(log);
  EXPECT_EQ(taken.to_vec(), expected);
  // NOLINTBEGIN(bugprone-use-after-move): the moved-from state is specified.
  EXPECT_TRUE(log.empty());
  EXPECT_TRUE(log.wire().empty());
  x23::Vec<TxEmittedEvent> after;
  append_event(log, after, 3, 0, 10);
  EXPECT_EQ(log.to_vec(), after);
  // NOLINTEND(bugprone-use-after-move)
}

// The log holds the most a transaction may emit, each at the largest size.
TEST(EventLog, HoldsTheMostATransactionMayEmit)
{
  EventLog log;
  x23::Vec<TxEmittedEvent> expected;
  for (size_t i = 0; i < kMaxEventsPerTransaction; ++i) {
    append_event(log, expected, static_cast<uint8_t>(i), 3, kMaxEventLength);
  }
  EXPECT_EQ(log.size(), size_t{kMaxEventsPerTransaction});
  EXPECT_EQ(x23::serialize(log), x23::serialize(expected));
}

// What the executor sends the event server for a transaction.
TEST(TxEventLogView, SerializesAsATxEventLog)
{
  EventLog log;
  x23::Vec<TxEmittedEvent> events;
  append_event(log, events, 1, 3, 112);
  append_event(log, events, 2, 0, 7);

  TransactionHash tx_hash;
  tx_hash.fill(0x42);
  InvocationFrameOutput root_output(InvocationFrameStatusCode::Return);
  root_output.return_buffer() = {1, 2, 3, 4, 5};

  TxEventLog owned{
      .tx_hash = tx_hash,
      .exec_result = ExecResult::ExecResultOK,
      .root_output = root_output,
      .gas_consumed = 123456,
      .events = {},
  };
  owned.events.append_range(events);

  const TxEventLogView view{
      .tx_hash = tx_hash,
      .exec_result = ExecResult::ExecResultOK,
      .root_output = root_output,
      .gas_consumed = 123456,
      .events = log,
  };
  EXPECT_EQ(x23::serialize(view), x23::serialize(owned));

  TxEventLog decoded;
  x23::deserialize(&decoded, x23::serialize(view));
  EXPECT_EQ(decoded, owned);
}

static_assert(x23::serializes_like<EventLog, x23::Vec<TxEmittedEvent>>);
static_assert(x23::serializes_like<
              EventLog, x23::Vec<TxEmittedEvent, kMaxEventsPerTransaction>>);
static_assert(x23::serializes_like<TxEventLogView, TxEventLog>);

} // namespace
} // namespace hogd
