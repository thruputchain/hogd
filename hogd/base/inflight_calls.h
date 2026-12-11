#pragma once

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

} // namespace hogd
