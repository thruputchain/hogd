#include <coroutine>
#include <mutex>
#include <utility>

#include <gtest/gtest.h>

#include "x23/async.h"
#include "x23/blocking_lock.h"
#include "x23/corosync.h"
#include "x23/threadpool.h"

#include "death_test.h"

using namespace x23;

namespace {

// A std::mutex that reports itself as a blocking lock, as hogd's
// ThreadCheckedMutex does.
struct CountedMutex {
  std::mutex m_;
  void lock()
  {
    m_.lock();
    blocking_lock_acquired();
  }
  void unlock()
  {
    blocking_lock_released();
    m_.unlock();
  }
};

CountedMutex mtx;
CountedMutex mtx2;

Async<int>
ready_value()
{
  co_return 1;
}

// Awaits something that never suspends while holding the lock.
Async<int>
held_across_ready_await()
{
  std::scoped_lock g(mtx);
  co_return co_await ready_value();
}

Async<int>
released_before_await()
{
  {
    std::scoped_lock g(mtx);
  }
  co_return co_await ready_value();
}

// The shape of the hog_exec gc deadlock: a guard returned by a helper
// is still alive at reset_and_return(), with no visible co_await after.
std::unique_lock<CountedMutex>
lock_helper()
{
  return std::unique_lock(mtx);
}

Async<int>
held_across_reset_and_return(CoroLock &lock)
{
  CoroGuard g;
  co_await g(lock);
  auto ul = lock_helper();
  co_await g.reset_and_return(2);
  std::unreachable();
}

// Like ThreadPool::spawn() called by a function holding a lock: the
// lock belongs to the caller, not the coroutine.
Detached
started_under_callers_lock(int &ran)
{
  co_await std::suspend_never{};
  ++ran;
}

// Takes its own lock on top of the caller's.
Async<int>
own_lock_under_callers_lock()
{
  std::scoped_lock g(mtx2);
  co_return co_await ready_value();
}

Detached
held_in_detached()
{
  std::scoped_lock g(mtx);
  co_await std::suspend_never{};
}

} // namespace

#if NDEBUG

TEST(BlockingLock, CompiledOutInRelease)
{
  {
    std::scoped_lock g(mtx);
    EXPECT_EQ(blocking_locks_held(), 0U);
  }
  EXPECT_EQ(held_across_ready_await()(), 1);
}

#else // !NDEBUG

TEST(BlockingLock, Counts)
{
  EXPECT_EQ(blocking_locks_held(), 0U);
  {
    std::scoped_lock g(mtx);
    EXPECT_EQ(blocking_locks_held(), 1U);
  }
  EXPECT_EQ(blocking_locks_held(), 0U);
}

TEST(BlockingLock, ReleasedBeforeAwaitIsFine)
{
  EXPECT_EQ(released_before_await()(), 1);
  CoroLock lock;
  auto ok = [](CoroLock &lock) -> Async<int> {
    CoroGuard g;
    co_await g(lock);
    {
      auto ul = lock_helper();
    }
    co_await g.reset_and_return(2);
    std::unreachable();
  };
  EXPECT_EQ(ok(lock)(), 2);
}

TEST(BlockingLock, CoroutineStartedUnderCallersLockIsFine)
{
  int ran = 0;
  {
    std::scoped_lock g(mtx);
    started_under_callers_lock(ran);
  }
  EXPECT_EQ(ran, 1);
}

TEST(BlockingLockDeathTest, OwnLockOnTopOfCallersLock)
{
  X23_EXPECT_DEATH(
      {
        std::scoped_lock g(mtx);
        own_lock_under_callers_lock()();
      },
      "co_await while this thread holds 2 blocking lock");
}

TEST(BlockingLockDeathTest, AwaitThatDoesNotSuspend)
{
  X23_EXPECT_DEATH(held_across_ready_await()(),
                   "co_await while this thread holds 1 blocking lock");
}

TEST(BlockingLockDeathTest, ResetAndReturnWithoutContention)
{
  // No other locker is waiting, so nothing would go wrong at runtime
  // here; the check still catches it.
  X23_EXPECT_DEATH(
      {
        CoroLock lock;
        held_across_reset_and_return(lock)();
      },
      "co_await while this thread holds 1 blocking lock");
}

TEST(BlockingLockDeathTest, Detached)
{
  X23_EXPECT_DEATH(held_in_detached(), "blocking lock");
}

#endif // !NDEBUG
