#include <atomic>
#include <exception>
#include <expected>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "death_test.h"
#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/dag.h"
#include "x23/threadpool.h"

using namespace x23;

namespace {

template<typename T>
concept HasExceptionSetter =
    requires(T &value, std::exception_ptr p) { value.set_exception(p); };
static_assert(!HasExceptionSetter<Awaitable<int>>);

using Status = std::expected<int, int>;

Async<std::expected<std::unique_ptr<int>, int>>
checked_result(Async<Status> input, bool &continued, int &cleanups)
{
  Defer cleanup([&] { ++cleanups; });
  auto status = co_await input;
  int value = co_await status;
  continued = true;
  co_return std::make_unique<int>(value + 1);
}

CoResume
checked_callback(Status status, Callback<Status> cb SLOC_DECL)
{
  co_return co_await status;
}

MaybeAsync<std::unique_ptr<int>>
move_only_result(ThreadPool &pool, int value)
{
  co_await pool.bg();
  co_return std::make_unique<int>(value);
}

} // namespace

TEST(AsyncNoExceptionsDeathTest, ResumeWithoutResultPanics)
{
  constexpr auto kMessage = "without a result";
  X23_EXPECT_DEATH(Awaitable<long>{}.await_resume(), kMessage);
  X23_EXPECT_DEATH(Awaitable<std::string>{}.await_resume(), kMessage);
  X23_EXPECT_DEATH(Awaitable<void>{}.await_resume(), kMessage);
}

TEST(AsyncNoExceptions, ExpectedErrorsReturnEarlyAndCleanUp)
{
  for (bool suspended : {false, true})
    for (Status input : {Status{41}, Status{std::unexpected{7}}}) {
      auto [pending, complete] = make_async<Status>();
      if (!suspended)
        complete(input);
      bool continued = false;
      int cleanups = 0;
      {
        auto task = checked_result(std::move(pending), continued, cleanups);
        if (suspended) {
          EXPECT_FALSE(task.operator co_await().await_ready());
          EXPECT_EQ(cleanups, 0);
          complete(input);
        }
        auto result = task();
        EXPECT_EQ(continued, input.has_value());
        ASSERT_EQ(result.has_value(), input.has_value());
        if (result)
          EXPECT_EQ(**result, 42);
        else
          EXPECT_EQ(result.error(), 7);
      }
      EXPECT_EQ(cleanups, 1);
    }
}

TEST(AsyncNoExceptions, CallbackExpectedResultsAndSourceLocation)
{
  for (Status input : {Status{41}, Status{std::unexpected{7}}}) {
    Status result;
    int called = 0;
    {
      auto start = checked_callback(input, Callback{[&](Status value) {
                                      result = value;
                                      ++called;
                                    }});
      EXPECT_EQ(called, 0);
    }
    EXPECT_EQ(called, 1);
    EXPECT_EQ(result, input);
  }
}

TEST(AsyncNoExceptions, CallbackCompletesSuspendedVoid)
{
  auto [pending, complete] = make_async<void>();
  int called = 0;
  pending(Callback{[&] { ++called; }});
  EXPECT_EQ(called, 0);
  complete();
  EXPECT_EQ(called, 1);
}

TEST(AsyncNoExceptions, MaybeAsyncMovesResultsAcrossWorkers)
{
  auto result = ThreadPool::try_make(8);
  ASSERT_TRUE(result);
  auto &pool = **result;
  constexpr int kTasks = 2048;
  std::vector<MaybeAsync<std::unique_ptr<int>>> pending;
  std::vector<std::unique_ptr<int>> results(kTasks);
  for (int i = 0; i < kTasks; ++i)
    pending.push_back(move_only_result(pool, i));
  for (int i = 0; i < kTasks; ++i)
    results[i] = pending[i]();
  for (int i = 0; i < kTasks; ++i) {
    ASSERT_TRUE(results[i]);
    EXPECT_EQ(*results[i], i);
  }
  MaybeAsync<std::unique_ptr<int>> ready(std::make_unique<int>(42));
  EXPECT_EQ(*ready(), 42);
}

TEST(AsyncNoExceptions, DetachedFramesFinishAcrossWorkers)
{
  auto result = ThreadPool::try_make(8);
  ASSERT_TRUE(result);
  auto &pool = **result;
  std::atomic_int completed{};
  constexpr int kTasks = 2048;
  for (int i = 0; i < kTasks; ++i)
    [](ThreadPool &pool, std::atomic_int &completed) -> Detached {
      co_await pool.bg();
      ++completed;
    }(pool, completed);
  pool.drain();
  EXPECT_EQ(completed.load(), kTasks);
}

TEST(AsyncNoExceptions, DagDependenciesProduceResults)
{
  auto result = ThreadPool::try_make(8);
  ASSERT_TRUE(result);
  auto &pool = **result;
  Dag dag("results", pool);
  auto first = dag.cpu<int>("first", [] { return 7; });
  auto second = dag.async<int>("second", dag.after(first), [&]() -> Async<int> {
    co_await pool.bg();
    co_return first.get() * 6;
  });
  dag.run()();
  ASSERT_TRUE(dag.ok());
  ASSERT_TRUE(second.ready());
  EXPECT_EQ(second.get(), 42);
}

TEST(AsyncNoExceptions, DagCancellationRunsCleanupAndSkipsDependents)
{
  auto result = ThreadPool::try_make(8);
  ASSERT_TRUE(result);
  auto &pool = **result;
  Dag dag("cancel", pool);
  std::atomic_int cleaned{};
  bool downstream = false;
  auto cleanup = dag.cleanup("release", [&]() -> Async<void> {
    co_await pool.bg();
    ++cleaned;
  });
  auto first = dag.cpu<void>("acquire", [&] { cleanup.arm(); });
  auto cancel = dag.cpu<void>("cancel", dag.after(first), [&] {
    dag.fail(DagFailureKind::Cancelled, "cancel");
  });
  dag.cpu<void>("downstream", dag.after(cancel), [&] { downstream = true; });
  dag.run()();
  EXPECT_FALSE(dag.ok());
  EXPECT_EQ(dag.failure().kind, DagFailureKind::Cancelled);
  EXPECT_EQ(cleaned.load(), 1);
  EXPECT_TRUE(dag.cleanup_failures().empty());
  EXPECT_FALSE(downstream);
}
