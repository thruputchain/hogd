#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <string>

namespace hogd {

// Reports operations that stop making progress: a step that should take
// milliseconds but is still running seconds later, typically a coroutine
// parked on a lock, a watermark or an RPC reply. Such a coroutine is silent by
// nature, so without this a stalled process looks exactly like an idle one.
//
// An operation keeps a StallWatchdog alive for as long as it runs. One thread,
// shared by the whole process, looks over the live watchdogs twice a second
// and logs a warning for each one older than its threshold, then again each
// time its age doubles, so a stall that lasts until the process is killed
// leaves a handful of lines rather than a flood. A warning names the
// operation, its age, the stage it last entered and for how long, and
// whatever its describe callback adds (who holds the lock it wants, where a
// watermark has got to). An operation that warned and then finishes logs that
// too, so a slow step can be told apart from a stuck one. A watchdog that
// finishes in time never logs; it costs a mutex round trip to register and
// another to unregister, so keep watchdogs to per-block operations rather
// than per-transaction ones.
//
// The describe callback runs on the watchdog thread, under the registry's
// mutex, while the watchdog is registered: destruction waits for a callback
// in progress, so the callback may read anything that outlives the watchdog.
// It must only read state that is safe to read concurrently (atomics, or
// objects with their own locking such as x23::Dag::stats()), must not block,
// and must not create or destroy a StallWatchdog.
class StallWatchdog {
public:
  using Clock = std::chrono::steady_clock;
  using Describe = std::function<std::string()>;

  static constexpr Clock::duration kDefaultThreshold = std::chrono::seconds(5);

  // [what] names the operation in warnings, e.g. "transfers for block 7".
  explicit StallWatchdog(std::string what, Describe describe = {},
                         Clock::duration threshold = kDefaultThreshold);
  ~StallWatchdog();

  StallWatchdog(const StallWatchdog &) = delete;
  StallWatchdog &operator=(const StallWatchdog &) = delete;
  StallWatchdog(StallWatchdog &&) = delete;
  StallWatchdog &operator=(StallWatchdog &&) = delete;

  // Records that the operation entered [stage]. [stage] must have static
  // storage duration (a string literal): the watchdog thread may read it at
  // any time.
  void stage(const char *stage) noexcept;

  // Seconds since the watchdog was created.
  double elapsed() const;

  // Test hook: checks the live watchdogs as if the time were [now], passing
  // each warning to [sink] instead of the log. Returns the number of warnings.
  static std::size_t
  scan_for_test(Clock::time_point now,
                const std::function<void(std::string)> &sink);

private:
  friend class StallWatchdogRegistry;

  std::string what_;
  Describe describe_;
  Clock::time_point started_;
  // Guarded by the registry's mutex: the age at which to warn next, and
  // whether any warning has been logged.
  Clock::duration next_warning_;
  bool warned_ = false;
  std::atomic<const char *> stage_{nullptr};
  std::atomic<Clock::rep> stage_started_{0};
};

// Who holds a lock and since when, for stall reports. The holder records
// itself after acquiring the lock and clears the record before releasing it,
// so the record names at most one holder. A reader on another thread can pair
// one holder's name with the next holder's start time for an instant, which
// is close enough for a report. Holder names must have static storage
// duration (string literals).
class LockOwnerTrace {
public:
  void acquired(const char *holder) noexcept;
  void released() noexcept;

  // "free", or "held by <holder> for 1.2s".
  std::string describe() const;

private:
  std::atomic<const char *> holder_{nullptr};
  std::atomic<StallWatchdog::Clock::rep> since_{0};
};

} // namespace hogd
