#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <semaphore>
#include <system_error>
#include <utility>

#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include "x23/threadpool.h"

using namespace x23;
using namespace std::chrono;

namespace {

#ifdef __linux__
std::atomic<bool> fail_signal{};
std::atomic<unsigned> creates{}, joins{}, fail_create{};
#endif

class ThreadPoolSetup : public ::testing::Test {
protected:
  void SetUp() override { GTEST_FLAG_SET(death_test_style, "threadsafe"); }

  static void run_job(ThreadPool &pool)
  {
    std::binary_semaphore done(0);
    Defer drain{[&] { pool.drain(); }};
    pool.spawn([&] { done.release(); });
    ASSERT_TRUE(done.try_acquire_for(seconds(5)));
  }
};

} // namespace

#ifdef __linux__
extern "C" int __real_sigaction(int, const struct sigaction *,
                                struct sigaction *);

extern "C" int
__wrap_sigaction(int sig, const struct sigaction *action, struct sigaction *old)
{
  if (sig == SIGUSR1 && action && fail_signal.exchange(false)) {
    errno = EIO;
    return -1;
  }
  return __real_sigaction(sig, action, old);
}

extern "C" int
pthread_create(pthread_t *thread, const pthread_attr_t *attr,
               void *(*start)(void *), void *arg) noexcept
{
  static const auto real = reinterpret_cast<decltype(&pthread_create)>(
      dlsym(RTLD_NEXT, "pthread_create"));
  if (++creates == fail_create)
    return EAGAIN;
  return real(thread, attr, start, arg);
}

extern "C" int
pthread_join(pthread_t thread, void **value)
{
  static const auto real = reinterpret_cast<decltype(&pthread_join)>(
      dlsym(RTLD_NEXT, "pthread_join"));
  int result = real(thread, value);
  if (!result)
    ++joins;
  return result;
}

TEST_F(ThreadPoolSetup, CheckedSignalFailureStartsNoPoolThreadsAndRetries)
{
  auto run = [&] {
    fail_signal = true;
    auto result = ThreadPool::try_make(8);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), EIO);
    EXPECT_FALSE(fail_signal);
    EXPECT_EQ(creates, 1U); // Only the shared signal service thread.
    EXPECT_EQ(joins, 0U);
    result = ThreadPool::try_make(8);
    ASSERT_TRUE(result);
    EXPECT_EQ(creates, 10U);
    ASSERT_NO_FATAL_FAILURE(run_job(**result));
    result->reset();
    EXPECT_EQ(joins, 9U);
    _exit(HasFailure() ? 1 : 0);
  };
  ASSERT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

TEST_F(ThreadPoolSetup, ConstructorSignalFailureThrowsAndRetries)
{
  auto run = [&] {
    fail_signal = true;
    try {
      ThreadPool pool(8);
      FAIL() << "signal setup failure accepted";
    } catch (const std::system_error &error) {
      EXPECT_EQ(error.code().value(), EIO);
    }
    EXPECT_FALSE(fail_signal);
    EXPECT_EQ(creates, 1U);
    EXPECT_EQ(joins, 0U);
    {
      ThreadPool pool(1);
      ASSERT_NO_FATAL_FAILURE(run_job(pool));
    }
    EXPECT_EQ(joins, 2U);
    _exit(HasFailure() ? 1 : 0);
  };
  ASSERT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

TEST_F(ThreadPoolSetup, ThreadCreationFailureJoinsStartedWorkers)
{
  for (unsigned at : {2U, 4U}) {
    auto run = [&] {
      fail_create = at;
      try {
        ThreadPool pool(8);
        FAIL() << "thread creation failure accepted";
      } catch (const std::system_error &error) {
        EXPECT_EQ(error.code().value(), EAGAIN);
      }
      EXPECT_EQ(creates, at);
      EXPECT_EQ(joins, at - 2);
      fail_create = 0;
      auto retry = ThreadPool::try_make(2);
      ASSERT_TRUE(retry);
      ASSERT_NO_FATAL_FAILURE(run_job(**retry));
      retry->reset();
      EXPECT_EQ(joins, at + 1);
      _exit(HasFailure() ? 1 : 0);
    };
    ASSERT_EXIT(run(), ::testing::ExitedWithCode(0), "");
  }
}
#endif

TEST_F(ThreadPoolSetup, CheckedPoolsRunWorkAndQuiescentCallbacks)
{
  for (unsigned nthreads : {0U, 1U, 8U}) {
    std::binary_semaphore quiesced(0);
    auto result = ThreadPool::try_make(nthreads);
    ASSERT_TRUE(result);
    auto &pool = **result;
    EXPECT_EQ(pool.nthreads_, nthreads);
    if (nthreads) {
      ASSERT_NO_FATAL_FAILURE(run_job(pool));
    }
    pool.on_quiesce([&]() noexcept { quiesced.release(); });
    ASSERT_TRUE(quiesced.try_acquire_for(seconds(5)));
  }
}
