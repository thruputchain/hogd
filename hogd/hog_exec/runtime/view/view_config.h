// -*-C++-*-

#pragma once

#include <atomic>
#include <cstdint>

namespace hogd {

// Operator-tunable bounds on what a view request may ask for, kept in one
// place. Each is a static atomic so a config file or an ops RPC can change it
// while the executor runs; a change applies to requests decoded after it.
//
// Included from the generated view.hh (via hogd/xdr/view_decode_limits.h), so
// it must not include generated headers itself.
struct ViewConfig {
  // Matches kDefaultMaxAuthTokens, the default bound on the token ids one
  // Invoke hands its callee.
  static constexpr std::uint32_t kDefaultMaxForwardedTokens = 64;

  // Most auth tokens one view query may forward. Enforced while a
  // TransactionViewQuery is decoded, from the length prefix, before any token
  // is allocated (#5083).
  static inline std::atomic<std::uint32_t> max_forwarded_tokens_{
      kDefaultMaxForwardedTokens};
};

} // namespace hogd
