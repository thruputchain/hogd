// -*- C++ -*-
// EXPERIMENT ONLY (groundhogchain/metrics_history#1243): per-thread counters
// for the RPC write path. Not for merge.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <time.h>
#include <mutex>
#include <vector>

namespace x23 {

enum WStat : size_t {
  kWsSmallAppends,
  kWsSmallBytes,
  kWsLargeAppends,
  kWsLargeBytes,
  kWsStagingAllocs,
  kWsStagingAllocBytes,
  kWsSpareHits,
  kWsRecycles,
  kWsCoalesces,
  kWsFlushCalls,
  kWsFlushBusy,
  kWsGetWorks,
  kWsEmptyWorks,
  kWsWorkers,
  kWsWriteWaits,
  kWsWritevCalls,
  kWsWritevIovs,
  kWsWritevBytes,
  kWsWritevPartial,
  kWsEagains,
  kWsWritevNs,
  kWsAppendNs,
  kWsDwrites,
  kWsDwriteFlushNow,
  kWsAwrites,
  kWsReadAttempts,
  kWsReadEagains,
  kWsReadBytes,
  kWsRepliesRecv,
  kWsCallsRecv,
  kWsServiceNs,
  kWsServiceInReaderNs,
  kWsServiceInReader,
  kWsReaderCbNs,
  kWsReaderServeNs,
  kWsMaxWorkBytes,
  kWsMaxWorkIovs,
  kWsMaxServiceNs,
  kWsMaxServiceInReaderNs,
  kWsMaxServiceBatches,
  kWsMaxReaderCbNs,
  kWsMaxReaderServeNs,
  kWsCount,
};

inline constexpr std::array<const char *, kWsCount> kWStatNames{
    "small_appends", "small_bytes",   "large_appends",  "large_bytes",
    "staging_allocs", "staging_alloc_bytes", "spare_hits", "recycles",
    "coalesces",     "flush_calls",   "flush_busy",     "get_works",
    "empty_works",   "workers",       "write_waits",    "writev_calls",
    "writev_iovs",   "writev_bytes",  "writev_partial", "eagains",
    "writev_ns",     "append_ns",     "dwrites", "dwrite_flush_now",
    "awrites", "read_attempts", "read_eagains", "read_bytes",
    "replies_recv", "calls_recv",
    "service_ns", "service_in_reader_ns", "service_in_reader",
    "reader_cb_ns", "reader_serve_ns",
    "max_work_bytes", "max_work_iovs",
    "max_service_ns", "max_service_in_reader_ns", "max_service_batches",
    "max_reader_cb_ns", "max_reader_serve_ns",
};

struct WStats {
  std::array<std::atomic<uint64_t>, kWsCount> v{};
  void add(WStat s, uint64_t n = 1) noexcept
  {
    v[s].store(v[s].load(std::memory_order_relaxed) + n,
               std::memory_order_relaxed);
  }
  void max(WStat s, uint64_t n) noexcept
  {
    if (n > v[s].load(std::memory_order_relaxed))
      v[s].store(n, std::memory_order_relaxed);
  }
};

namespace detail {
struct WStatsRegistry {
  std::mutex m;
  std::vector<WStats *> all;
};
inline WStatsRegistry &
wstats_registry()
{
  static WStatsRegistry *r = new WStatsRegistry; // leaked on purpose
  return *r;
}
} // namespace detail

// This thread's counters. Leaked so a snapshot never reads freed memory.
inline WStats &
wstats()
{
  thread_local WStats *mine = [] {
    auto *s = new WStats;
    auto &r = detail::wstats_registry();
    std::lock_guard g(r.m);
    r.all.push_back(s);
    return s;
  }();
  return *mine;
}

// Sum over all threads; the two max_* entries are maxima.
inline std::array<uint64_t, kWsCount>
wstats_total()
{
  std::array<uint64_t, kWsCount> out{};
  auto &r = detail::wstats_registry();
  std::lock_guard g(r.m);
  for (WStats *s : r.all)
    for (size_t i = 0; i < kWsCount; ++i) {
      uint64_t x = s->v[i].load(std::memory_order_relaxed);
      if (i >= kWsMaxWorkBytes)
        out[i] = x > out[i] ? x : out[i];
      else
        out[i] += x;
    }
  return out;
}

// Nonzero while this thread is inside an RPC reader's inline dispatch.
inline thread_local int wstats_in_reader = 0;

inline uint64_t
wstats_now_ns() noexcept
{
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1'000'000'000ULL + uint64_t(ts.tv_nsec);
}

} // namespace x23
