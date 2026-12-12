#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <utility>

#include "x23/async.h"
#include "x23/corosync.h"

namespace hogd {

// Logs a warning when an operation outlives its threshold, then each time its
// age doubles, naming its stage and whatever [describe] adds; logs again if it
// then finishes. The operation keeps the watchdog alive while it runs.
//
// [describe] runs on the shared watchdog thread under the registry mutex: it
// must only read state that is safe to read concurrently, must not block, and
// must not create or destroy a StallWatchdog.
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

// Who holds a lock and since when, for stall reports. Holder names must be
// string literals.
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

// A CoroGuard that records [holder] (a string literal) in [owner] while it
// holds its lock. It clears the record before unlocking, so it can never erase
// the next holder's.
class TracedCoroGuard {
public:
  TracedCoroGuard(LockOwnerTrace &owner, const char *holder)
    : owner_(owner), holder_(holder)
  {}
  TracedCoroGuard(const TracedCoroGuard &) = delete;
  TracedCoroGuard &operator=(const TracedCoroGuard &) = delete;
  ~TracedCoroGuard() { reset(); }
  struct AwaitAcquire {
    decltype(std::declval<x23::CoroGuard &>()(
        std::declval<x23::CoroLock &>())) inner;
    TracedCoroGuard &owner;
    bool await_ready() noexcept { return inner.await_ready(); }
    void await_suspend(x23::CoroHandle handle) const noexcept
    {
      inner.await_suspend(handle);
    }
    void await_resume()
    {
      inner.await_resume();
      owner.held_ = true;
      owner.owner_.acquired(owner.holder_);
    }
  };
  AwaitAcquire operator()(x23::CoroLock &lock)
  {
    return {.inner = guard_(lock), .owner = *this};
  }
  // Renames the holder, for a guard handed from one piece of code to
  // another; the hold time restarts.
  void relabel(const char *holder)
  {
    holder_ = holder;
    if (held_)
      owner_.acquired(holder_);
  }
  void reset()
  {
    mark_released();
    guard_.reset();
  }
  // As x23::CoroGuard::reset_and_return(): release the lock and end the
  // calling coroutine, as if by "co_return t;".
  [[nodiscard]] auto reset_and_return()
  {
    mark_released();
    return guard_.reset_and_return();
  }
  [[nodiscard]] auto reset_and_return(auto &&t)
  {
    mark_released();
    return guard_.reset_and_return(std::forward<decltype(t)>(t));
  }

private:
  void mark_released()
  {
    if (held_) {
      owner_.released();
      held_ = false;
    }
  }

  x23::CoroGuard guard_;
  LockOwnerTrace &owner_;
  const char *holder_;
  bool held_ = false;
};

} // namespace hogd
