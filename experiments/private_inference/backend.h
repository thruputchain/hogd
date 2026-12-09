// Two roles used by the native full-circuit conformance run. Only the active
// label and the two garbled table entries cross from garbler to evaluator.
// The clear bit is an independent oracle used exclusively by this test.
#pragma once
#include "emp-tool/runtime/crypto/prg.h"
#include "emp-tool/runtime/execution/half_gate.h"
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

#include "transcript.h"

namespace inference {
struct Slot {
  size_t references = 0;
  emp::block zero{}, active{};
};

struct Slots {
  std::vector<Slot> slots;
  std::vector<uint32_t> recycled;
  size_t live = 0, peak = 0;

  uint32_t allocate()
  {
    uint32_t i;
    if (recycled.empty()) {
      i = slots.size();
      slots.emplace_back();
    }
    else {
      i = recycled.back();
      recycled.pop_back();
    }
    slots[i].references = 1;
    peak = std::max(peak, ++live);
    return i;
  }

  void release(uint32_t i)
  {
    if (--slots[i].references == 0) {
      recycled.push_back(i);
      --live;
    }
  }
};

inline Slots arena;

struct Wire {
  uint32_t id = UINT32_MAX;
  bool bit = false;
  bool inverted = false;
  Wire() = default;
  explicit Wire(bool b) : bit(b) {}
  Wire(const Wire &other)
    : id(other.id), bit(other.bit), inverted(other.inverted)
  {
    if (private_value())
      ++arena.slots[id].references;
  }
  Wire(Wire &&other) noexcept
    : id(std::exchange(other.id, UINT32_MAX)), bit(other.bit),
      inverted(other.inverted)
  {}
  Wire &operator=(Wire other) noexcept
  {
    std::swap(id, other.id);
    std::swap(bit, other.bit);
    std::swap(inverted, other.inverted);
    return *this;
  }
  ~Wire()
  {
    if (private_value())
      arena.release(id);
  }
  bool private_value() const { return id != UINT32_MAX; }
};

struct Context {
  using Wire = inference::Wire;
  uint64_t ands{}, xors{};
  bool garble = false;
  Transcript *packet = nullptr;
  Wiring *wiring = nullptr;
  emp::PRG random;
  emp::block delta{};
  emp::MITCCRH<1> sender, receiver;

  void start(bool secure_run)
  {
    garble = secure_run;
    emp::block seed;
    random.random_block(&seed, 1);
    random.random_block(&delta, 1);
    delta |= emp::makeBlock(0, 1);
    if (packet)
      packet->seed(seed);
    sender.setS(seed);
    receiver.setS(seed);
    sender.set_delta(delta);
  }
  Wire public_bit(bool bit) { return Wire(bit); }
  Wire secret(bool bit)
  {
    Wire w(bit);
    w.id = arena.allocate();
    return w;
  }
  emp::block zero(const Wire &w) const
  {
    auto label = arena.slots[w.id].zero;
    return w.inverted ? label ^ delta : label;
  }
  Wire input(bool bit)
  {
    auto w = secret(bit);
    if (garble) {
      Slot &slot = arena.slots[w.id];
      random.random_block(&slot.zero, 1);
      slot.active = bit ? slot.zero ^ delta : slot.zero;
      if (packet) {
        packet->input(w.id, slot.active);
        w.bit = false; // No clear inference or evaluator role in export mode.
      }
    }
    return w;
  }
  Wire not_gate(Wire w)
  {
    w.bit = !w.bit;
    w.inverted = !w.inverted;
    return w;
  }
  Wire xor_gate(const Wire &a, const Wire &b)
  {
    if (!a.private_value())
      return a.bit ? not_gate(b) : b;
    if (!b.private_value())
      return b.bit ? not_gate(a) : a;
    ++xors;
    auto c = secret(a.bit ^ b.bit);
    if (wiring)
      wiring->gate(a.id, b.id, c.id, false);
    if (garble) {
      arena.slots[c.id].zero = zero(a) ^ zero(b);
      if (packet)
        packet->gate(a.id, b.id, c.id, nullptr);
      else
        arena.slots[c.id].active =
            arena.slots[a.id].active ^ arena.slots[b.id].active;
    }
    return c;
  }
  Wire and_gate(const Wire &a, const Wire &b)
  {
    if (!a.private_value())
      return a.bit ? b : Wire(false);
    if (!b.private_value())
      return b.bit ? a : Wire(false);
    ++ands;
    auto c = secret(a.bit & b.bit);
    if (wiring)
      wiring->gate(a.id, b.id, c.id, true);
    if (garble) {
      emp::block tables[2];
      arena.slots[c.id].zero =
          emp::halfgates_garble(zero(a), zero(b), tables, &sender);
      if (packet)
        packet->gate(a.id, b.id, c.id, tables);
      else
        arena.slots[c.id].active =
            emp::halfgates_eval(arena.slots[a.id].active,
                                arena.slots[b.id].active, tables, &receiver);
    }
    return c;
  }
  bool decode(const Wire &w) const
  {
    if (!garble || !w.private_value())
      return w.bit;
    const auto zero_label = zero(w);
    const auto one_label = zero_label ^ delta;
    if (packet) {
      packet->output(w.id, zero_label, one_label);
      return false;
    }
    const auto &returned = arena.slots[w.id].active;
    bool decoded;
    if (emp::cmpBlock(&zero_label, &returned, 1))
      decoded = false;
    else if (emp::cmpBlock(&one_label, &returned, 1))
      decoded = true;
    else
      throw std::runtime_error("invalid native output label");
    if (decoded != w.bit)
      throw std::runtime_error("clear/garbled result mismatch");
    return decoded;
  }
};
} // namespace inference
