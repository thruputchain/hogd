// -*-C++-*-

// Included at the end of the generated view.hh (protocol/view.x), so every
// translation unit that decodes these types sees the same bounds.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "hogd/hog_exec/runtime/view/view_config.h"
#include "x23/serialize.h"

template<> struct x23::decode_limits<hogd::TransactionViewQuery> {
  // forwarded_tokens; rpc_from_view_gateway_test checks the index. The member
  // names are x23's.
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr std::array fields{3UZ};
  static std::uint32_t max_len(std::size_t /*field*/)
  {
    return hogd::ViewConfig::max_forwarded_tokens_.load(
        std::memory_order_relaxed);
  }
};
