// EXPERIMENT ONLY (groundhogchain/metrics_history#1243). Not for merge.
#pragma once

#include <format>
#include <string>
#include <string_view>

#include "hogd/base/log.h"
#include "x23/wstats.h"

namespace hogd {

// Logs this process's cumulative RPC write-path counters.
inline void
log_wstats(std::string_view where, const auto &block)
{
  const auto t = x23::wstats_total();
  std::string out;
  for (size_t i = 0; i < x23::kWsCount; ++i) {
    out += std::format(" {}={}", x23::kWStatNames[i], t[i]);
  }
  info("WSTATS where={} block={} t_ns={}{}", where, block,
       x23::wstats_now_ns(), out);
}

} // namespace hogd
