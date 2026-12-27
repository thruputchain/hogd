#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <thread>

#include <unistd.h>

#include <gtest/gtest.h>

#include "x23/event.h"

using namespace x23;
using namespace std::chrono;

#ifdef __cpp_exceptions
#error This test requires exceptions to be disabled.
#endif

namespace {

class ManualPoll : public CoroPoll {
public:
  explicit ManualPoll(ThreadPool &pool) : CoroPoll(pool, Unstarted{}) {}
  using CoroPoll::try_check;
  using CoroPoll::try_init;
};

#ifdef __linux__
std::atomic<int> wait_error{};
#endif

} // namespace

#ifdef __linux__
extern "C" {
#if USE_EPOLL
int __real_epoll_wait(int, epoll_event *, int, int);

int
__wrap_epoll_wait(int fd, epoll_event *events, int count, int timeout)
{
  if (int err = wait_error.exchange(0)) {
    errno = err;
    return -1;
  }
  return __real_epoll_wait(fd, events, count, timeout);
}
#else
int __real_poll(pollfd *, nfds_t, int);

int
__wrap_poll(pollfd *fds, nfds_t count, int timeout)
{
  if (int err = wait_error.exchange(0)) {
    errno = err;
    return -1;
  }
  return __real_poll(fds, count, timeout);
}
#endif
}

TEST(PollStatus, InterruptedAndFailedWaitsCanBeRetried)
{
  auto pool = ThreadPool::try_make(8);
  ASSERT_TRUE(pool);
  ManualPoll cp(**pool);
  ASSERT_FALSE(cp.try_init());
  int fds[2];
  ASSERT_EQ(pipe(fds), 0);
  UniqueFd reader(fds[0]), writer(fds[1]);
  Defer reset{[&] { cp.reset(reader); }};
  auto pending = cp.read_wait(cp.read_clear(reader));
  Defer finish{[&] {
    cp.reset(reader);
    pending();
  }};
  ASSERT_FALSE(pending.operator co_await().await_ready());
  wait_error = EINTR;
  EXPECT_FALSE(cp.try_check(0));
  EXPECT_EQ(wait_error.load(), 0);
  EXPECT_FALSE(pending.operator co_await().await_ready());
  wait_error = EBADF;
  EXPECT_EQ(cp.try_check(0), EBADF);
  EXPECT_EQ(wait_error.load(), 0);
  EXPECT_FALSE(pending.operator co_await().await_ready());
  EXPECT_FALSE(cp.try_check(0));
  EXPECT_FALSE(pending.operator co_await().await_ready());
  ASSERT_EQ(::write(writer.get(), "x", 1), 1);
  EXPECT_FALSE(cp.try_check(1000));
  EXPECT_EQ(pending(), 0);
  finish.release();
}

#ifndef X23_NDEBUG
TEST(PollStatus, BackgroundLoopReportsFatalWaitFailure)
{
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  ASSERT_DEATH(
      {
        auto pool = ThreadPool::try_make(8);
        if (!pool)
          std::abort();
        wait_error = EBADF;
        auto cp = CoroPoll::try_make(**pool);
        if (!cp)
          std::abort();
        std::this_thread::sleep_for(milliseconds(100));
      },
      "CoroPoll::check");
}
#endif
#endif

TEST(PollStatus, PeerHangupAndBrokenPipeReturnIoResults)
{
  auto pool = ThreadPool::try_make(8);
  ASSERT_TRUE(pool);
  auto result = CoroPoll::try_make(**pool);
  ASSERT_TRUE(result);
  auto &cp = **result;
  {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    UniqueFd reader(fds[0]), writer(fds[1]);
    ASSERT_FALSE(try_set_nonblock(reader));
    Defer reset{[&] { cp.reset(reader); }};
    Buf out;
    auto pending = cp.read(reader, &out, 1);
    Defer finish{[&] {
      cp.poison(reader);
      pending();
    }};
    writer.reset();
    auto eof = pending();
    finish.release();
    ASSERT_TRUE(eof);
    EXPECT_EQ(*eof, 0U);
    EXPECT_TRUE(out.empty());
  }
  {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    UniqueFd reader(fds[0]), writer(fds[1]);
    ASSERT_FALSE(try_set_nonblock(writer));
    Defer reset{[&] { cp.reset(writer); }};
    reader.reset();
    Buf bytes{'x'};
    auto failed = cp.write(writer, bytes)();
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error(), EPIPE);
  }
}
