#include "hogd/base/stall_watchdog.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <format>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "hogd/base/log.h"
#include "x23/nodestroy.h"

namespace hogd {

namespace {

using Clock = StallWatchdog::Clock;

constexpr Clock::duration kScanInterval = std::chrono::milliseconds(500);
constexpr Clock::duration kMinThreshold = std::chrono::milliseconds(1);

double
seconds(Clock::duration d)
{
  return std::chrono::duration<double>(d).count();
}

} // namespace

// The live watchdogs and the thread that checks them. Never destroyed, so a
// watchdog may unregister during static destruction; the thread itself is
// stopped and joined by an atexit handler, registered once the logger is up,
// so it never logs through a destroyed logger.
class StallWatchdogRegistry {
public:
  static StallWatchdogRegistry &instance()
  {
    static StallWatchdogRegistry &registry =
        x23::make_nodestroy(new StallWatchdogRegistry);
    return registry;
  }

  void add(StallWatchdog *watchdog)
  {
    std::scoped_lock lock(mutex_);
    live_.insert(watchdog);
    if (!started_) {
      started_ = true;
      thread_ = std::thread([this] { run(); });
      std::atexit(stop_at_exit);
    }
  }

  // Unregisters [watchdog], waiting out a describe callback in progress.
  // Returns whether it had warned.
  bool remove(StallWatchdog *watchdog)
  {
    std::scoped_lock lock(mutex_);
    live_.erase(watchdog);
    return watchdog->warned_;
  }

  std::vector<std::string> collect(Clock::time_point now)
  {
    std::scoped_lock lock(mutex_);
    return collect_locked(now);
  }

private:
  StallWatchdogRegistry() = default;

  std::vector<std::string> collect_locked(Clock::time_point now)
  {
    std::vector<std::string> warnings;
    for (StallWatchdog *watchdog : live_) {
      const Clock::duration age = now - watchdog->started_;
      if (age < watchdog->next_warning_) {
        continue;
      }
      while (watchdog->next_warning_ <= age) {
        watchdog->next_warning_ *= 2;
      }
      watchdog->warned_ = true;

      std::string message = std::format("stall: {} still running after {:.1f}s",
                                        watchdog->what_, seconds(age));
      if (const char *stage =
              watchdog->stage_.load(std::memory_order_acquire)) {
        const Clock::time_point stage_started(Clock::duration(
            watchdog->stage_started_.load(std::memory_order_relaxed)));
        message += std::format(", in stage '{}' for {:.1f}s", stage,
                               seconds(now - stage_started));
      }
      if (watchdog->describe_) {
        try {
          std::string detail = watchdog->describe_();
          if (!detail.empty()) {
            message += ": ";
            message += detail;
          }
        } catch (const std::exception &e) {
          message += std::format(": <describe failed: {}>", e.what());
        } catch (...) {
          message += ": <describe failed>";
        }
      }
      warnings.push_back(std::move(message));
    }
    return warnings;
  }

  void run()
  {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
      cv_.wait_for(lock, kScanInterval, [this] { return stopping_; });
      if (stopping_) {
        break;
      }
      std::vector<std::string> warnings = collect_locked(Clock::now());
      lock.unlock();
      for (const std::string &message : warnings) {
        warn("{}", message);
      }
      lock.lock();
    }
  }

  static void stop_at_exit()
  {
    StallWatchdogRegistry &registry = instance();
    std::thread thread;
    {
      std::scoped_lock lock(registry.mutex_);
      registry.stopping_ = true;
      thread = std::move(registry.thread_);
    }
    registry.cv_.notify_all();
    if (!thread.joinable()) {
      return;
    }
    if (thread.get_id() == std::this_thread::get_id()) {
      thread.detach();
    }
    else {
      thread.join();
    }
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  std::unordered_set<StallWatchdog *> live_;
  std::thread thread_;
  bool started_ = false;
  bool stopping_ = false;
};

StallWatchdog::StallWatchdog(std::string what, Describe describe,
                             Clock::duration threshold)
  : what_(std::move(what)), describe_(std::move(describe)),
    started_(Clock::now()), next_warning_(std::max(threshold, kMinThreshold))
{
  StallWatchdogRegistry::instance().add(this);
}

StallWatchdog::~StallWatchdog()
{
  if (StallWatchdogRegistry::instance().remove(this)) {
    info("stall cleared: {} finished after {:.1f}s", what_, elapsed());
  }
}

void
StallWatchdog::stage(const char *stage) noexcept
{
  stage_started_.store(Clock::now().time_since_epoch().count(),
                       std::memory_order_relaxed);
  stage_.store(stage, std::memory_order_release);
}

double
StallWatchdog::elapsed() const
{
  return seconds(Clock::now() - started_);
}

std::size_t
StallWatchdog::scan_for_test(Clock::time_point now,
                             const std::function<void(std::string)> &sink)
{
  std::vector<std::string> warnings =
      StallWatchdogRegistry::instance().collect(now);
  for (std::string &message : warnings) {
    sink(std::move(message));
  }
  return warnings.size();
}

void
LockOwnerTrace::acquired(const char *holder) noexcept
{
  since_.store(Clock::now().time_since_epoch().count(),
               std::memory_order_relaxed);
  holder_.store(holder, std::memory_order_release);
}

void
LockOwnerTrace::released() noexcept
{
  holder_.store(nullptr, std::memory_order_release);
}

std::string
LockOwnerTrace::describe() const
{
  const char *holder = holder_.load(std::memory_order_acquire);
  if (holder == nullptr) {
    return "free";
  }
  const Clock::time_point since(
      Clock::duration(since_.load(std::memory_order_relaxed)));
  return std::format("held by {} for {:.1f}s", holder,
                     seconds(Clock::now() - since));
}

} // namespace hogd
