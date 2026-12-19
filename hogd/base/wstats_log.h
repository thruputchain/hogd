// EXPERIMENT ONLY (groundhogchain/metrics_history#1243). Not for merge.
#pragma once

#include <format>
#include <string>
#include <string_view>
#include <sys/resource.h>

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
  rusage ru{};
  getrusage(RUSAGE_SELF, &ru);
  out += std::format(
      " utime_us={} stime_us={} minflt={} majflt={} nvcsw={} nivcsw={} "
      "maxrss_kb={}",
      ru.ru_utime.tv_sec * 1'000'000LL + ru.ru_utime.tv_usec,
      ru.ru_stime.tv_sec * 1'000'000LL + ru.ru_stime.tv_usec, ru.ru_minflt,
      ru.ru_majflt, ru.ru_nvcsw, ru.ru_nivcsw, ru.ru_maxrss);
  info("WSTATS where={} block={} t_ns={}{}", where, block,
       x23::wstats_now_ns(), out);
}

} // namespace hogd
