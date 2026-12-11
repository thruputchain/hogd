// -*- C++ -*-
//! \file dyn_bound_vec.h A vector whose decoded length is bounded at runtime.

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <format>

#include <x23/vec.h>
#include <x23/x23.h>

namespace x23 {

// A Vec<T> that the XDR decoder refuses to grow past the current value of
// Limit, checked against the length prefix before any element is allocated.
// It serializes like any Vec<X, N> whose elements T serializes like, so it
// can stand in for a wire field whose protocol type is unbounded (or bounded
// more loosely) when the bound should be operator-tunable rather than baked
// into the protocol.
//
// Only decoding is bounded: code that builds one locally may grow it freely.
// Limit is read with relaxed ordering, so a store takes effect for decodes
// that start after it, with no other synchronization implied.
template<typename T, const std::atomic<std::uint32_t> &Limit>
class DynBoundVec : public Vec<T> {
public:
  using Vec<T>::Vec;

  // Called by the decoder with the length prefix, before allocating.
  static void check_decoded_size(std::size_t n)
  {
    if (std::uint32_t limit = Limit.load(std::memory_order_relaxed); n > limit)
        [[unlikely]]
      throw XdrLengthError{
          std::format("{} exceeds runtime max size {} in DynBoundVec", n,
                      limit)};
  }
};

template<typename T, const std::atomic<std::uint32_t> &L>
requires (!std::same_as<T, std::uint8_t>)
struct xdr_meta<DynBoundVec<T, L>> {
  static constexpr XdrCategory category = XdrCategory::kVec;
};

template<typename X, std::size_t N, serializes_like<X> T,
         const std::atomic<std::uint32_t> &L>
requires (N >= std::min(Vec<T>::max_size(), kMaxXdrSize))
struct serialize_equiv<Vec<X, N>, DynBoundVec<T, L>> : std::true_type {};

} // namespace x23
