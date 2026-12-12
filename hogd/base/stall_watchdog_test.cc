#include <gtest/gtest.h>

#include <chrono>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "hogd/base/stall_watchdog.h"
#include "x23/async.h"
#include "x23/corosync.h"

namespace hogd {
namespace {

using std::chrono::seconds;
using Clock = StallWatchdog::Clock;

// Warnings from one scan at [now]. Scans run with times well past the real
// clock, so the watchdog thread (which uses the real clock) stays quiet.
std::vector<std::string>
scan_at(Clock::time_point now)
{
  std::vector<std::string> warnings;
  StallWatchdog::scan_for_test(now, [&](std::string message) {
    warnings.push_back(std::move(message));
  });
  return warnings;
}

TEST(StallWatchdogTest, QuietBeforeThreshold)
{
  const Clock::time_point t0 = Clock::now();
  StallWatchdog watchdog("quiet op");
  EXPECT_TRUE(scan_at(t0 + seconds(4)).empty());
}

TEST(StallWatchdogTest, WarnsAtThresholdThenEachTimeTheAgeDoubles)
{
  const Clock::time_point t0 = Clock::now();
  StallWatchdog watchdog("transfers for block 7");

  std::vector<std::string> warnings = scan_at(t0 + seconds(6));
  ASSERT_EQ(warnings.size(), 1U);
  EXPECT_NE(warnings[0].find("transfers for block 7 still running after"),
            std::string::npos)
      << warnings[0];

  EXPECT_TRUE(scan_at(t0 + seconds(9)).empty());
  EXPECT_EQ(scan_at(t0 + seconds(11)).size(), 1U);
  EXPECT_TRUE(scan_at(t0 + seconds(19)).empty());
  EXPECT_EQ(scan_at(t0 + seconds(21)).size(), 1U);
  // A late scan warns once, not once per missed doubling.
  EXPECT_EQ(scan_at(t0 + seconds(100)).size(), 1U);
  EXPECT_TRUE(scan_at(t0 + seconds(150)).empty());
}

TEST(StallWatchdogTest, CustomThreshold)
{
  const Clock::time_point t0 = Clock::now();
  StallWatchdog watchdog("fast op", {}, std::chrono::milliseconds(500));
  EXPECT_EQ(scan_at(t0 + seconds(1)).size(), 1U);
}

TEST(StallWatchdogTest, ReportsStageAndDescription)
{
  const Clock::time_point t0 = Clock::now();
  StallWatchdog watchdog("propose height 2",
                         [] { return std::string("global_lock_ free"); });
  watchdog.stage("wait transfer data");

  std::vector<std::string> warnings = scan_at(t0 + seconds(6));
  ASSERT_EQ(warnings.size(), 1U);
  EXPECT_NE(warnings[0].find("in stage 'wait transfer data' for"),
            std::string::npos)
      << warnings[0];
  EXPECT_NE(warnings[0].find(": global_lock_ free"), std::string::npos)
      << warnings[0];
}

TEST(StallWatchdogTest, SurvivesAThrowingDescription)
{
  const Clock::time_point t0 = Clock::now();
  StallWatchdog watchdog("op", []() -> std::string {
    throw std::runtime_error("boom");
  });
  std::vector<std::string> warnings = scan_at(t0 + seconds(6));
  ASSERT_EQ(warnings.size(), 1U);
  EXPECT_NE(warnings[0].find("<describe failed: boom>"), std::string::npos)
      << warnings[0];
}

TEST(StallWatchdogTest, UnregistersOnDestruction)
{
  const Clock::time_point t0 = Clock::now();
  {
    StallWatchdog watchdog("short op");
  }
  EXPECT_TRUE(scan_at(t0 + seconds(60)).empty());
}

TEST(LockOwnerTraceTest, NamesTheHolder)
{
  LockOwnerTrace trace;
  EXPECT_EQ(trace.describe(), "free");
  trace.acquired("process_transfers");
  EXPECT_EQ(trace.describe().rfind("held by process_transfers for ", 0), 0U)
      << trace.describe();
  trace.released();
  EXPECT_EQ(trace.describe(), "free");
}

// Holds [lock] as "first holder", relabels, then releases it through
// reset_and_return(), saving what [trace] said while it was held.
x23::Async<int>
hold_and_return(x23::CoroLock &lock, LockOwnerTrace &trace,
                std::vector<std::string> &seen)
{
  TracedCoroGuard g(trace, "first holder");
  co_await g(lock);
  seen.push_back(trace.describe());
  g.relabel("relabeled holder");
  seen.push_back(trace.describe());
  co_await g.reset_and_return(7);
  ADD_FAILURE() << "reset_and_return() did not end the coroutine";
  co_return 0;
}

TEST(TracedCoroGuardTest, ResetAndReturnClearsTheHolder)
{
  x23::CoroLock lock;
  LockOwnerTrace trace;
  std::vector<std::string> seen;
  EXPECT_EQ(hold_and_return(lock, trace, seen)(), 7);
  ASSERT_EQ(seen.size(), 2U);
  EXPECT_TRUE(seen[0].starts_with("held by first holder for ")) << seen[0];
  EXPECT_TRUE(seen[1].starts_with("held by relabeled holder for ")) << seen[1];
  EXPECT_EQ(trace.describe(), "free");
  // The lock was released too: a second holder gets it at once.
  seen.clear();
  EXPECT_EQ(hold_and_return(lock, trace, seen)(), 7);
  EXPECT_EQ(trace.describe(), "free");
}

} // namespace
} // namespace hogd
