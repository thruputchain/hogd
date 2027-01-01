#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <latch>
#include <semaphore>

#include <dlfcn.h>
#include <pthread.h>
#include <time.h>

#include <gtest/gtest.h>

#include "x23/cleanup.h"
#include "x23/threadpool.h"

using namespace std::chrono_literals;
using namespace x23;

namespace {

enum class Wake { Timeout, Migration };

struct Schedule {
  Wake wake;
  std::atomic<bool> remote_taken{false};
  std::atomic<bool> migrate{false};
  std::counting_semaphore<> parked{0};
  std::binary_semaphore busy{0};
  std::latch release{1};
  std::binary_semaphore ran{0};
  std::atomic<bool> delayed{false};

  Suspended occupy_remote()
  {
    busy.release();
    release.wait();
    co_return;
  }
};

Schedule *schedule;
thread_local int cpu = -1;

class ThreadPoolWakeup : public testing::Test {
protected:
  static void SetUpTestSuite()
  {
    // This binary has two synthetic LLCs even on a single-CPU runner.
    init_cpumaps();
    llc_map.destroy();
    llc_map.construct(Vec{0, 1});
  }

  static void run(Wake wake)
  {
    Schedule s{wake};
    schedule = &s;
    Defer clear{[] { schedule = nullptr; }};
    // A migrating worker can leave queue 0 only if another worker stays.
    const unsigned workers = wake == Wake::Migration ? 3 : 2;
    ThreadPool pool(workers);
    Defer unblock{[&] { s.release.count_down(); }};
    for (unsigned i = 0; i < workers; ++i) {
      bool parked = s.parked.try_acquire_for(5s);
      ASSERT_TRUE(parked) << i << " of " << workers << " workers parked";
    }

    pool.go({s.occupy_remote(), 1});
    bool busy = s.busy.try_acquire_for(5s);
    ASSERT_TRUE(busy);

    // Queue 1 has an older job that will block anyone who takes it.
    // Queue 0 must make progress on its only notification.
    pool.go({s.occupy_remote(), 1});
    s.migrate = wake == Wake::Migration;
    pool.spawn([&] { s.ran.release(); });
    bool ran = s.ran.try_acquire_for(5s);
    ASSERT_TRUE(ran) << "queue 0 stranded behind queue 1";
    if (wake == Wake::Timeout) {
      EXPECT_TRUE(s.delayed.load());
    }
  }
};

} // namespace

extern "C" int
__wrap_sched_getcpu()
{
  // The submitter and all but one worker start on queue 0.
  if (!in_thread_pool())
    return 0;
  if (cpu == -1)
    cpu = schedule->remote_taken.exchange(true) ? 0 : 1;
  return schedule->migrate ? 1 : cpu;
}

// The untimed wait lives in the C++ shared library. Announce each worker
// once, while it still holds the queue lock, before atomically parking.
extern "C" int
pthread_cond_wait(pthread_cond_t *cv, pthread_mutex_t *mutex)
{
  static const auto real = reinterpret_cast<decltype(&pthread_cond_wait)>(
      dlsym(RTLD_NEXT, "pthread_cond_wait"));
  static thread_local bool announced = false;
  if (cpu != -1 && !announced) {
    announced = true;
    schedule->parked.release();
  }
  return real(cv, mutex);
}

#if defined(_GLIBCXX_USE_PTHREAD_COND_CLOCKWAIT) || _LIBCPP_HAS_COND_CLOCKWAIT
extern "C" int __real_pthread_cond_clockwait(pthread_cond_t *,
                                             pthread_mutex_t *, clockid_t,
                                             const timespec *);

extern "C" int
__wrap_pthread_cond_clockwait(pthread_cond_t *cv, pthread_mutex_t *mutex,
                              clockid_t clock, const timespec *deadline)
{
  if (cpu != 0 || schedule->wake != Wake::Timeout || schedule->delayed)
    return __real_pthread_cond_clockwait(cv, mutex, clock, deadline);

  // Consume the real notification, then return past the deadline so
  // wait_for reports timeout even though the wait was signalled.
  int rc = pthread_cond_wait(cv, mutex);
  while (clock_nanosleep(clock, TIMER_ABSTIME, deadline, nullptr) == EINTR)
    ;
  schedule->delayed = true;
  return rc;
}

TEST_F(ThreadPoolWakeup, ChecksSignalledQueueBeforeStealing)
{
  run(Wake::Timeout);
}
#endif

TEST_F(ThreadPoolWakeup, ChecksSignalledQueueBeforeMigrating)
{
  run(Wake::Migration);
}
