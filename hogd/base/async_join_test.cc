#include "hogd/base/async_join.h"

#include <array>
#include <atomic> // NOLINT(misc-include-cleaner)
#include <chrono> // NOLINT(misc-include-cleaner)
#include <gtest/gtest.h>
#include <latch>
#include <stdexcept> // NOLINT(misc-include-cleaner)
#include <string>    // NOLINT(misc-include-cleaner)
#include <thread>    // NOLINT(misc-include-cleaner)
#include <vector>

#include "hogd/base/coropoll.h"
#include "x23/async.h"

namespace hogd {
namespace {

TEST(AsyncJoin, ReturnsResultsInOrder)
{
  std::latch second_done(1);
  auto first = [&]() -> x23::Async<int> {
    co_await default_threadpool().bg();
    second_done.wait();
    co_return 1;
  };
  auto second = [&]() -> x23::Async<int> {
    second_done.count_down();
    co_return 2;
  };
  std::array<x23::Async<int>, 2> calls{first(), second()};
  EXPECT_EQ(AsyncJoin::all(calls)(), (std::vector<int>{1, 2}));
}

#ifdef __cpp_exceptions
TEST(AsyncJoin, WaitsForRunningCallsBeforeRethrowingTheFirstException)
{
  std::latch release(1);
  std::atomic<bool> finished = false;
  auto fail = [](const char *message) -> x23::Async<void> {
    co_await default_threadpool().bg();
    throw std::runtime_error(message);
  };
  auto run = [&]() -> x23::Async<void> {
    co_await default_threadpool().bg();
    release.wait();
    finished = true;
  };
  std::vector<x23::Async<void>> calls;
  calls.push_back(fail("first"));
  calls.push_back(run());
  calls.push_back(fail("second"));
  std::jthread releaser([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    release.count_down();
  });
  std::string caught;
  try {
    AsyncJoin::all(calls)();
  } catch (const std::runtime_error &e) {
    caught = e.what();
  }
  EXPECT_EQ(caught, "first");
  EXPECT_TRUE(finished);
}
#endif // __cpp_exceptions

} // namespace
} // namespace hogd
