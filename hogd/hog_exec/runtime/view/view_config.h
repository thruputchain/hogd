// -*-C++-*-

#pragma once

#include <atomic>
#include <cstdint>

#include "hogd/base/network_config_params.h"
#include "view.hh"
#include "x23/dyn_bound_vec.h"

namespace hogd {

// Operator-tunable bounds on what a view request may ask for, kept in one
// place. Each is a static atomic so a config file or an ops RPC can change it
// while the executor runs; a change applies to requests decoded after it.
struct ViewConfig {
  // Most auth tokens one view query may forward. Enforced while the
  // ViewGateway RPC decodes a query, from the length prefix, before any token
  // is allocated (#5083). Starts at the default max_auth_tokens, which bounds
  // the token ids one Invoke hands its callee.
  static inline std::atomic<std::uint32_t> max_forwarded_tokens_{
      kDefaultMaxAuthTokens};
};

// TransactionViewQuery::forwarded_tokens, bounded by ViewConfig when decoded.
using ViewForwardedTokens =
    x23::DynBoundVec<SerializedAuthToken, ViewConfig::max_forwarded_tokens_>;

} // namespace hogd
