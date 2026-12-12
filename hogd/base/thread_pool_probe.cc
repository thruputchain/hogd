#include "hogd/base/thread_pool_probe.h"

#include <atomic>
#include <chrono>
#include <format>
#include <memory>
#include <string>

#include "x23/threadpool.h"

namespace hogd {

namespace {

using Clock = ThreadPoolProbe::Clock;

double
seconds(Clock::rep ticks)
{
  return std::chrono::duration<double>(Clock::duration(ticks)).count();
}

} // namespace

ThreadPoolProbe::ThreadPoolProbe(x23::ThreadPool &pool,
                                 Clock::duration starved_after)
  : pool_(pool), starved_after_(starved_after),
    state_(std::make_shared<State>())
{}

void
ThreadPoolProbe::post()
{
  state_->posted.store(Clock::now().time_since_epoch().count(),
                       std::memory_order_release);
  pool_.spawn([state = state_] {
    state->ran.store(Clock::now().time_since_epoch().count(),
                     std::memory_order_release);
  });
}

std::string
ThreadPoolProbe::describe()
{
  const Clock::rep posted = state_->posted.load(std::memory_order_acquire);
  const Clock::rep ran = state_->ran.load(std::memory_order_acquire);
  if (posted == 0) {
    post();
    return "first probe job posted";
  }
  if (ran >= posted) {
    std::string ret = std::format("the last probe job started {:.1f} ms "
                                  "after it was posted",
                                  seconds(ran - posted) * 1e3);
    post();
    return ret;
  }
  const Clock::rep waited = Clock::now().time_since_epoch().count() - posted;
  if (Clock::duration(waited) < starved_after_) {
    return std::format("the last probe job has waited {:.1f} ms so far",
                       seconds(waited) * 1e3);
  }
  // Leave that job queued: posting more would only pile up behind it.
  return std::format("the probe job posted {:.1f}s ago has not started: "
                     "every worker is busy or blocked\n{}",
                     seconds(waited), pool_.show());
}

} // namespace hogd
