#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <mutex>
#include <set>
#include <string>
#include <string_view>

namespace hogd {

// Counts the calls of one kind that have started and finished, and keeps the
// start times of those still running, for stall reports: "propose 1 running
// (oldest 34.2s), 3 finished". A call stuck before it reaches any wait that
// logs still shows up here, as long as it got as far as constructing a
// [Call].
class InflightCalls {
public:
  using Clock = std::chrono::steady_clock;

  // Marks one call as running from construction to destruction.
  class [[nodiscard]] Call {
  public:
    explicit Call(InflightCalls &calls) : calls_(calls)
    {
      std::scoped_lock lock(calls_.mutex_);
      started_ = calls_.running_.insert(Clock::now());
    }
    Call(const Call &) = delete;
    Call &operator=(const Call &) = delete;
    ~Call()
    {
      std::scoped_lock lock(calls_.mutex_);
      calls_.running_.erase(started_);
      calls_.finished_++;
    }

  private:
    InflightCalls &calls_;
    std::multiset<Clock::time_point>::iterator started_;
  };

  // [name] followed by the counts, e.g. "propose 1 running (oldest 34.2s), 3
  // finished".
  std::string describe(std::string_view name) const
  {
    std::scoped_lock lock(mutex_);
    if (running_.empty()) {
      return std::format("{} 0 running, {} finished", name, finished_);
    }
    const double oldest =
        std::chrono::duration<double>(Clock::now() - *running_.begin()).count();
    return std::format("{} {} running (oldest {:.1f}s), {} finished", name,
                       running_.size(), oldest, finished_);
  }

private:
  mutable std::mutex mutex_;
  std::multiset<Clock::time_point> running_;
  uint64_t finished_ = 0;
};

// A lock-free [InflightCalls] for hot paths, such as one RPC per storage read:
// it keeps counts and the time the last call finished, but not each start
// time. "db 3 running, 51200 finished, last finished 34.2s ago" is enough to
// tell calls that stopped coming back from a busy path.
class InflightCounter {
public:
  using Clock = std::chrono::steady_clock;

  // Marks one call as running from construction to destruction.
  class [[nodiscard]] Call {
  public:
    explicit Call(InflightCounter &counter) : counter_(counter)
    {
      counter_.started_.fetch_add(1, std::memory_order_relaxed);
    }
    Call(const Call &) = delete;
    Call &operator=(const Call &) = delete;
    ~Call()
    {
      counter_.last_finished_.store(Clock::now().time_since_epoch().count(),
                                    std::memory_order_relaxed);
      counter_.finished_.fetch_add(1, std::memory_order_relaxed);
    }

  private:
    InflightCounter &counter_;
  };

  std::string describe(std::string_view name) const
  {
    // Read [finished_] first: a call that finishes between the two loads
    // then shows as still running, never as a negative count.
    const uint64_t finished = finished_.load(std::memory_order_relaxed);
    const uint64_t started = started_.load(std::memory_order_relaxed);
    const uint64_t running = started >= finished ? started - finished : 0;
    const Clock::rep last = last_finished_.load(std::memory_order_relaxed);
    if (last == 0) {
      return std::format("{} {} running, {} finished", name, running, finished);
    }
    const double ago =
        std::chrono::duration<double>(Clock::now() -
                                      Clock::time_point(Clock::duration(last)))
            .count();
    return std::format("{} {} running, {} finished, last finished {:.1f}s ago",
                       name, running, finished, ago);
  }

private:
  std::atomic<uint64_t> started_{0};
  std::atomic<uint64_t> finished_{0};
  std::atomic<Clock::rep> last_finished_{0};
};

} // namespace hogd
