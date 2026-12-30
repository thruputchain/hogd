#include <gtest/gtest.h>

#include <latch>
#include <mutex>
#include <new> // NOLINT(misc-include-cleaner)
#include <thread>
#include <vector>

#include "hogd/base/perthread.h"
#include "hogd/base/test_support/alloc_fault.h"

namespace hogd {

static constexpr int kThreads = 16;

TEST(PerThreadTest, BasicUsage)
{
  PerThread<int> val;

  std::vector<std::jthread> joins;
  joins.reserve(kThreads);
  for (int i = 0; i < kThreads; ++i) {
    joins.emplace_back([i, &val] {
      *val += i;
      EXPECT_EQ(*val, i);
    });
  }

  *val += kThreads;
  EXPECT_EQ(*val, kThreads);
}

TEST(PerThreadTest, ForEach)
{
  PerThread<std::vector<int>> vecs;

  std::latch vecs_done(kThreads);
  std::latch exit(1);
  std::vector<std::jthread> joins;
  joins.reserve(kThreads);
  for (int i = 0; i < kThreads; ++i) {
    joins.emplace_back([&vecs, &vecs_done, &exit] {
      vecs->push_back(1);
      EXPECT_EQ(vecs->size(), 1U);
      vecs_done.count_down();
      exit.wait();
    });
  }

  std::vector<int> vec;
  vecs_done.wait();
  std::unique_lock ul = vecs.lock_threads();
  vecs.for_each(ul, [&vec](const std::vector<int> &v) {
    EXPECT_EQ(v.size(), 1U);
    vec.insert(vec.end(), v.cbegin(), v.cend());
  });
  constexpr static unsigned int kThreadsUnsigned = kThreads;
  EXPECT_EQ(vec.size(), kThreadsUnsigned);
  exit.count_down();
}

TEST(PerThreadTest, Counters)
{
  PerThreadCounter<int> cnt;

  // test threads that have exited.
  std::vector<std::jthread> joins;
  joins.reserve(kThreads);
  for (int i = 0; i < kThreads; ++i) {
    joins.emplace_back([&cnt] { cnt.inc(); });
  }
  joins.clear();
  EXPECT_EQ(cnt.get(), kThreads);

  // test threads that are still active.
  std::jthread([&cnt] {
    cnt.inc();
    EXPECT_EQ(cnt.get(), kThreads + 1);
  }).join();
  cnt.inc();
  EXPECT_EQ(cnt.get(), kThreads + 2);
}

TEST(PerThreadTest, CounterResize)
{
  PerThreadCounter<int> cnt;
  cnt.inc(1);

  PerThreadCounter<int> cnt2;
  cnt2.inc(1);

  EXPECT_EQ(cnt.get(), 1);
  EXPECT_EQ(cnt2.get(), 1);
}

// A value type no other test uses, so only this test's threads hold one.
struct FaultedValue {
  int value = 0;
};

// A thread whose first touch fails to allocate holds no values, so it must not
// stay registered: it would be registered again on its next touch, and if it
// exited instead, for_each would visit its thread-local storage after the
// thread had gone.
TEST(PerThreadTest, FailedFirstTouchLeavesNoRegistration)
{
#if HOGD_SANITIZER_OWNS_OPERATOR_NEW || !defined(__cpp_exceptions)
  GTEST_SKIP() << "faulting an allocation means replacing the global operator "
                  "new, which the sanitizer runtime already defines";
#else
  PerThread<FaultedValue> values;

  // Fault the first allocation of each thread's first touch. That is the resize
  // of the thread's values, unless the list of registered threads is full and
  // has to grow first. The first thread's successful retouch leaves room in it,
  // so the second thread's fault always lands on the resize.
  for (int round = 0; round < 2; ++round) {
    bool faulted = false;
    std::latch touched(1);
    std::latch exit(1);
    std::jthread thread([&] {
      {
        test::ScopedAllocationFailure fail_first_allocation(0);
        try {
          values.populate();
        } catch (const std::bad_alloc &) {
          faulted = true;
        }
      }
      values.populate();
      touched.count_down();
      exit.wait();
    });

    touched.wait();
    int visited = 0;
    {
      std::unique_lock ul = values.lock_threads();
      values.for_each(ul, [&visited](const FaultedValue &) { ++visited; });
    }
    exit.count_down();
    thread.join();
    EXPECT_TRUE(faulted) << "round " << round;
    EXPECT_EQ(visited, 1) << "round " << round;
  }
#endif
}

} // namespace hogd
