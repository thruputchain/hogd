// EXPERIMENT ONLY (groundhogchain/metrics_history#1243). Not for merge.
#pragma once

#include <format>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <cstdio>
#include <dlfcn.h>
#include <malloc.h>
#include <unistd.h>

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
#if defined(__GLIBC__)
  {
    // Meaningful only when glibc malloc is the allocator in use.
    const struct mallinfo2 mi = mallinfo2();
    out += std::format(" mi_arena={} mi_ordblks={} mi_hblks={} mi_hblkhd={} "
                       "mi_uordblks={} mi_fordblks={} mi_keepcost={}",
                       mi.arena, mi.ordblks, mi.hblks, mi.hblkhd, mi.uordblks,
                       mi.fordblks, mi.keepcost);
  }
#endif
  out += std::format(" jemalloc={}",
                     dlsym(RTLD_DEFAULT, "mallctl") != nullptr ? 1 : 0);
  if (std::FILE *f = std::fopen("/proc/self/statm", "r")) {
    long size = 0, resident = 0, shared = 0, text = 0, lib = 0, data = 0;
    if (std::fscanf(f, "%ld %ld %ld %ld %ld %ld", &size, &resident, &shared,
                    &text, &lib, &data) == 6) {
      const long page_kb = sysconf(_SC_PAGESIZE) / 1024;
      out += std::format(" vsz_kb={} rss_kb={} data_kb={}", size * page_kb,
                         resident * page_kb, data * page_kb);
    }
    std::fclose(f);
  }
  info("WSTATS where={} block={} t_ns={}{}", where, block,
       x23::wstats_now_ns(), out);
}

} // namespace hogd
