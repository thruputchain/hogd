#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <string>
#include <thread>
#include <tuple>

#include "hogd/base/inflight_calls.h"
#include "hogd/base/thread_pool_probe.h"
#include "x23/threadpool.h"

namespace hogd {
namespace {

TEST(InflightCallsTest, CountsRunningAndFinishedCalls)
{
  InflightCalls calls;
  EXPECT_EQ(calls.describe("propose"), "propose 0 running, 0 finished");
  {
    const InflightCalls::Call first(calls);
    const std::string one = calls.describe("propose");
    EXPECT_EQ(one.rfind("propose 1 running (oldest ", 0), 0U) << one;
    EXPECT_NE(one.find("s), 0 finished"), std::string::npos) << one;
    {
      const InflightCalls::Call second(calls);
      const std::string two = calls.describe("propose");
      EXPECT_EQ(two.rfind("propose 2 running (oldest ", 0), 0U) << two;
    }
    EXPECT_NE(calls.describe("propose").find("1 finished"), std::string::npos);
  }
  EXPECT_EQ(calls.describe("propose"), "propose 0 running, 2 finished");
}

TEST(InflightCounterTest, CountsRunningAndFinishedCalls)
{
  InflightCounter counter;
  EXPECT_EQ(counter.describe("hog_db"), "hog_db 0 running, 0 finished");
  {
    const InflightCounter::Call first(counter);
    const InflightCounter::Call second(counter);
    EXPECT_EQ(counter.describe("hog_db"), "hog_db 2 running, 0 finished");
  }
  const std::string done = counter.describe("hog_db");
  EXPECT_TRUE(done.starts_with("hog_db 0 running, 2 finished, last finished "))
      << done;
  EXPECT_TRUE(done.ends_with("s ago")) << done;
}

// Polls [probe] until its report starts with [prefix], or gives up.
std::string
describe_until(ThreadPoolProbe &probe, const std::string &prefix)
{
  std::string report;
  for (int i = 0; i < 500; i++) {
    report = probe.describe();
    if (report.starts_with(prefix)) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return report;
}

TEST(ThreadPoolProbeTest, ReportsAStarvedPool)
{
  x23::ThreadPool pool(1);
  ThreadPoolProbe probe(pool, std::chrono::milliseconds(20));
  EXPECT_EQ(probe.describe(), "first probe job posted");
  const std::string healthy =
      describe_until(probe, "the last probe job started ");
  EXPECT_EQ(healthy.rfind("the last probe job started ", 0), 0U) << healthy;

  // Occupy the only worker, so the next probe job cannot start.
  std::promise<void> started;
  std::promise<void> release;
  std::shared_future<void> released = release.get_future().share();
  pool.spawn([&started, released] {
    started.set_value();
    released.wait();
  });
  started.get_future().wait();
  // Posts a job behind the blocked one, or reports one already waiting.
  std::ignore = probe.describe();
  const std::string starved = describe_until(probe, "the probe job posted ");
  EXPECT_EQ(starved.rfind("the probe job posted ", 0), 0U) << starved;
  EXPECT_NE(starved.find("has not started: every worker is busy or blocked"),
            std::string::npos)
      << starved;
  EXPECT_NE(starved.find("ThreadPool "), std::string::npos) << starved;

  release.set_value();
  const std::string recovered =
      describe_until(probe, "the last probe job started ");
  EXPECT_EQ(recovered.rfind("the last probe job started ", 0), 0U) << recovered;
}

} // namespace
} // namespace hogd
