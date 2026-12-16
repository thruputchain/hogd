#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>
#include <utility>

#include "event.hh"
#include "exec_result.hh"
#include "hogd/base/types.h"
#include "transaction.hh"
#include "types.hh"
#include "x23/serialize.h"
#include "x23/vec.h"
#include "x23/x23.h"

namespace hogd {

// What an EventLog held at some point: a position to rewind it to. A default
// mark is the empty log.
struct EventLogMark {
  uint32_t bytes = 0;
  uint32_t count = 0;
};

// The events one transaction has logged, in the order it logged them.
//
// A transaction only ever appends to its events, except that a call frame
// which fails or reverts takes back the ones logged since it started. So the
// log is one buffer: an event is appended at the end, a frame remembers the
// mark() it started at, and rolling the frame back is a rewind() to it. A
// frame that commits does nothing, as its events are already where its
// parent's are.
//
// Each event is kept as the XDR encoding of a TxEmittedEvent, so the buffer is
// the body of an XDR vector of them and the log serializes as one (see
// xdr_serialize below) by copying it. Logging an event allocates only when the
// buffer has to grow.
class EventLog {
public:
  using Mark = EventLogMark;

  EventLog() = default;
  EventLog(EventLog &&other) noexcept
    : wire_(std::move(other.wire_)), count_(std::exchange(other.count_, 0))
  {
    other.wire_.clear();
  }
  EventLog &operator=(EventLog &&) = delete;
  EventLog(EventLog const &) = delete;
  EventLog &operator=(EventLog const &) = delete;

  // The number of events.
  size_t size() const noexcept { return count_; }
  bool empty() const noexcept { return count_ == 0; }

  // Appends an event whose serialized_event is len bytes, and returns those
  // bytes for the caller to fill in. They are valid until the next append.
  // len is at most kMaxEventLength. On a failed allocation this throws and
  // leaves the log as it was.
  std::span<std::byte> append(ContractAddress const &contract_address,
                              uint32_t num_topics, size_t len)
  {
    assert(len <= kMaxEventLength);
    const size_t padded_len = (len + 3) & ~size_t{3};
    const size_t old_size = wire_.size();
    if (wire_.capacity() == 0) {
      wire_.reserve(kInitialBytes);
    }
    wire_.resize_uninitialized(old_size + kHeaderBytes + padded_len);

    uint8_t *p = wire_.data() + old_size;
    std::memcpy(p, contract_address.data(), contract_address.size());
    p += contract_address.size();
    x23::putbe<uint32_t>(p, num_topics);
    p += 4;
    x23::putbe<uint32_t>(p, static_cast<uint32_t>(len));
    p += 4;
    // XDR pads opaque data with zeros. The buffer is reused after a rewind,
    // so the padding has to be written each time.
    std::memset(p + len, 0, padded_len - len);

    ++count_;
    return {reinterpret_cast<std::byte *>(p), len};
  }

  Mark mark() const noexcept
  {
    return {.bytes = static_cast<uint32_t>(wire_.size()), .count = count_};
  }

  // Drops the events appended since m was taken. m must be a mark of this log
  // that no rewind has since gone behind. Keeps the buffer.
  void rewind(Mark m) noexcept
  {
    assert(m.bytes <= wire_.size() && m.count <= count_);
    // Erasing the tail only ever shrinks, so unlike a resize this cannot
    // allocate, and so cannot throw.
    wire_.erase(wire_.begin() + m.bytes, wire_.end());
    count_ = m.count;
  }

  void clear() noexcept { rewind(Mark{}); }

  // The events appended since `from` was taken, or all of them.
  x23::Vec<TxEmittedEvent> to_vec(Mark from = {}) const;

  // The XDR encodings of the events, one after another.
  x23::BufView wire() const noexcept { return x23::BufView(wire_); }

private:
  // A TxEmittedEvent's fields ahead of the bytes of its serialized_event: the
  // contract address, the topic count, and the length of those bytes.
  static constexpr size_t kHeaderBytes = sizeof(ContractAddress) + 4 + 4;
  // What the first event reserves, so that a transaction logging a few small
  // events (three topics and a short payload come to under 200 bytes) pays
  // for one allocation between them. The buffer doubles from there.
  static constexpr size_t kInitialBytes = 512;

  x23::Buf wire_;
  uint32_t count_ = 0;
};

// A whole log fits the 32-bit offsets of a Mark.
static_assert(uint64_t{kMaxEventsPerTransaction} *
                  (sizeof(ContractAddress) + 8 + kMaxEventLength + 3) <=
              UINT32_MAX);

inline size_t
xdr_size(EventLog const &log)
{
  return 4 + log.wire().size();
}

void
xdr_serialize(auto &serializer, EventLog const &log)
{
  serializer.put32(static_cast<uint32_t>(log.size()));
  serializer.putbytes(log.wire().data(), log.wire().size());
}

// A TxEventLog whose events are still in the transaction's EventLog. It
// serializes identically to the wire struct, so the executor sends the event
// server one without first building a TxEmittedEvent for every event.
struct TxEventLogView {
  TransactionHash tx_hash;
  ExecResult exec_result;
  InvocationFrameOutput root_output;
  GasAmount gas_consumed;
  EventLog const &events;
};

inline size_t
xdr_size(TxEventLogView const &view)
{
  return x23::xdr_size(view.tx_hash) + x23::xdr_size(view.exec_result) +
         x23::xdr_size(view.root_output) + x23::xdr_size(view.gas_consumed) +
         xdr_size(view.events);
}

void
xdr_serialize(auto &serializer, TxEventLogView const &view)
{
  serializer(view.tx_hash);
  serializer(view.exec_result);
  serializer(view.root_output);
  serializer(view.gas_consumed);
  serializer(view.events);
}

} // namespace hogd

// An EventLog may stand in wherever the wire type is a vector of events.
template<size_t N>
struct x23::serialize_equiv<x23::Vec<hogd::TxEmittedEvent, N>, hogd::EventLog>
  : std::true_type {};

template<>
struct x23::serialize_equiv<hogd::TxEventLog, hogd::TxEventLogView>
  : std::true_type {};
