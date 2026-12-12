#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include "x23/threadpool.h"

namespace hogd {

// Tells a stall report whether [pool] is still running jobs. Each describe()
// reports on the no-op job the previous call posted, how long it took to
// start or how long it has been waiting, then posts another unless that one is
// still waiting. A job that has waited for long means every worker is busy or
// blocked, so nothing that runs on the pool, coroutines included, can make
// progress; the report then adds the pool's run queues (ThreadPool::show()).
class ThreadPoolProbe {
public:
  using Clock = std::chrono::steady_clock;

  explicit ThreadPoolProbe(
      x23::ThreadPool &pool,
      Clock::duration starved_after = std::chrono::seconds(1));

  std::string describe();

private:
  // Shared with the posted job, so a job that runs after the probe is gone
  // writes to live memory.
  struct State {
    std::atomic<Clock::rep> posted{0};
    std::atomic<Clock::rep> ran{0};
  };

  void post();

  x23::ThreadPool &pool_;
  const Clock::duration starved_after_;
  std::shared_ptr<State> state_;
};

} // namespace hogd
