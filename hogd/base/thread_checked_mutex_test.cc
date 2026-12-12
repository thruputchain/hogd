#include <gtest/gtest.h>
#include <mutex>
#include <utility>

#include "hogd/base/perthread.h"
#include "hogd/base/thread_checked_mutex.h"
#include "x23/async.h"
#include "x23/blocking_lock.h"
#include "x23/corosync.h"
#include "x23/tests/death_test.h"

namespace hogd {
namespace {

struct Touched {
  int n = 0;
};

#ifdef NDEBUG

TEST(ThreadCheckedMutexTest, ReleaseBuildIsPlainMutex)
{
  ThreadCheckedMutex<std::mutex> m;
  std::scoped_lock g(m);
  EXPECT_EQ(x23::blocking_locks_held(), 0U);
}

#else // !NDEBUG

TEST(ThreadCheckedMutexTest, CountsAsBlockingLock)
{
  ThreadCheckedMutex<std::mutex> m;
  EXPECT_EQ(x23::blocking_locks_held(), 0U);
  {
    std::scoped_lock g(m);
    EXPECT_EQ(x23::blocking_locks_held(), 1U);
  }
  EXPECT_EQ(x23::blocking_locks_held(), 0U);
  ASSERT_TRUE(m.try_lock());
  EXPECT_EQ(x23::blocking_locks_held(), 1U);
  m.unlock();
  EXPECT_EQ(x23::blocking_locks_held(), 0U);
}

TEST(ThreadCheckedMutexDeathTest, RelockBySameThread)
{
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  X23_EXPECT_DEATH(
      {
        ThreadCheckedMutex<std::mutex> m;
        std::scoped_lock g(m);
        m.lock();
      },
      "called by the thread that already holds it");
}

// The shape of the gc_executor_context() deadlock (#5108): the guard from
// PerThread::lock_threads() is still alive at reset_and_return(). Nothing
// contends for the CoroLock here, so the frame is destroyed on this thread
// and unlock() sees the right owner; only the co_await check catches it.
x23::Async<int>
gc_like(x23::CoroLock &lock, PerThread<Touched> &cache)
{
  x23::CoroGuard g;
  co_await g(lock);
  // Deliberately the bug this test catches at runtime.
  // NOLINTNEXTLINE(misc-coroutine-hostile-raii)
  auto ul = cache.lock_threads();
  cache.for_each(ul, [](Touched &t) { ++t.n; });
  co_await g.reset_and_return(1);
  std::unreachable();
}

x23::Async<int>
gc_fixed(x23::CoroLock &lock, PerThread<Touched> &cache)
{
  x23::CoroGuard g;
  co_await g(lock);
  {
    auto ul = cache.lock_threads();
    cache.for_each(ul, [](Touched &t) { ++t.n; });
  }
  co_await g.reset_and_return(1);
  std::unreachable();
}

TEST(ThreadCheckedMutexTest, LockReleasedBeforeHandoff)
{
  // Not a global: ~PerThread at exit could outlive TLStorage's statics.
  PerThread<Touched> cache;
  ++cache->n;
  x23::CoroLock lock;
  EXPECT_EQ(gc_fixed(lock, cache)(), 1);
}

TEST(ThreadCheckedMutexDeathTest, LockThreadsHeldAcrossResetAndReturn)
{
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  X23_EXPECT_DEATH(
      {
        PerThread<Touched> cache;
        x23::CoroLock lock;
        gc_like(lock, cache)();
      },
      "co_await while this thread holds 1 blocking lock");
}

#endif // !NDEBUG

} // namespace
} // namespace hogd
