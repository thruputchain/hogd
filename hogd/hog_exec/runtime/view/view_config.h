// -*-C++-*-

#pragma once

#include <atomic>
#include <cstdint>

namespace hogd {

// Operator-tunable view request bounds; atomics so config can change them at
// runtime. Included from generated view.hh, so include no generated headers.
struct ViewConfig {
  // Matches kDefaultMaxAuthTokens.
  static constexpr std::uint32_t kDefaultMaxForwardedTokens = 64;

  // Most tokens one view query may forward, checked at decode time (#5083).
  static inline std::atomic<std::uint32_t> max_forwarded_tokens_{
      kDefaultMaxForwardedTokens};
};

} // namespace hogd
