#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <memory>
#include <optional>
#include <semaphore>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include "x23/cleanup.h"
#include "x23/signal.h"

using namespace x23;
using namespace std::chrono;

#ifdef __cpp_exceptions
#error This consumer test requires exceptions to be disabled.
#endif

enum class Fault {
  kPipe,
  kReadCloexec,
  kWriteCloexec,
  kGetFlags,
  kSetFlags,
  kSigaction
};

namespace {

#ifdef __linux__
std::optional<Fault> fault;
std::array<int, 2> pipe_fds{-1, -1};
bool observe_pipe{};
#endif

class SignalStatus : public ::testing::Test {
protected:
  void SetUp() override { GTEST_FLAG_SET(death_test_style, "threadsafe"); }

  static void check_delivery()
  {
    std::counting_semaphore done(0);
    auto result = try_signal_cb(SIGUSR2, [&] { done.release(); });
    ASSERT_TRUE(result);
    AutoSignalCbHandle handle(*std::move(result));
    ASSERT_EQ(raise(SIGUSR2), 0);
    EXPECT_TRUE(done.try_acquire_for(seconds(5)));
  }
};

#ifdef __linux__
class SignalSetupFaults : public SignalStatus,
                          public ::testing::WithParamInterface<Fault> {};
#endif

} // namespace

#ifdef __linux__
extern "C" int __real_pipe(int *);
extern "C" int __real_fcntl(int, int, ...);
extern "C" int __real_sigaction(int, const struct sigaction *,
                                struct sigaction *);

extern "C" int
__wrap_pipe(int *fds)
{
  if (fault == Fault::kPipe) {
    fault.reset();
    errno = EMFILE;
    return -1;
  }
  int ret = __real_pipe(fds);
  if (!ret && observe_pipe)
    pipe_fds = {fds[0], fds[1]};
  return ret;
}

extern "C" int
__wrap_fcntl(int fd, int command, ...)
{
  bool fail =
      (fault == Fault::kReadCloexec && fd == pipe_fds[0] &&
       command == F_SETFD) ||
      (fault == Fault::kWriteCloexec && fd == pipe_fds[1] &&
       command == F_SETFD) ||
      (fault == Fault::kGetFlags && fd == pipe_fds[1] && command == F_GETFL) ||
      (fault == Fault::kSetFlags && fd == pipe_fds[1] && command == F_SETFL);
  if (fail) {
    fault.reset();
    errno = EIO;
    return -1;
  }
  if (command == F_GETFD || command == F_GETFL)
    return __real_fcntl(fd, command);
  if (command == F_SETFD || command == F_SETFL || command == F_DUPFD ||
      command == F_DUPFD_CLOEXEC) {
    va_list args;
    va_start(args, command);
    int value = va_arg(args, int);
    va_end(args);
    return __real_fcntl(fd, command, value);
  }
  ADD_FAILURE() << "unexpected fcntl command " << command;
  errno = EINVAL;
  return -1;
}

extern "C" int
__wrap_sigaction(int sig, const struct sigaction *action, struct sigaction *old)
{
  if (sig == SIGUSR2 && action && fault == Fault::kSigaction) {
    fault.reset();
    errno = EIO;
    return -1;
  }
  return __real_sigaction(sig, action, old);
}

TEST_P(SignalSetupFaults, FailureClosesDescriptorsAndRetryDelivers)
{
  auto run = [&] {
    fault = GetParam();
    observe_pipe = true;
    std::atomic<unsigned> rejected_calls{};
    auto result = try_signal_cb(SIGUSR2, [&] { ++rejected_calls; });
    ASSERT_FALSE(result);
    EXPECT_FALSE(fault);
    EXPECT_EQ(result.error(), GetParam() == Fault::kPipe ? EMFILE : EIO);
    if (GetParam() != Fault::kPipe && GetParam() != Fault::kSigaction)
      for (int fd : pipe_fds) {
        ASSERT_GE(fd, 0);
        EXPECT_EQ(fcntl(fd, F_GETFD), -1);
        EXPECT_EQ(errno, EBADF);
      }
    ASSERT_NO_FATAL_FAILURE(check_delivery());
    for (int fd : pipe_fds) {
      int flags = fcntl(fd, F_GETFD);
      ASSERT_GE(flags, 0);
      EXPECT_NE(flags & FD_CLOEXEC, 0);
    }
    EXPECT_EQ(fcntl(pipe_fds[0], F_GETFL) & O_NONBLOCK, 0);
    EXPECT_NE(fcntl(pipe_fds[1], F_GETFL) & O_NONBLOCK, 0);
    EXPECT_EQ(rejected_calls, 0U);
    _exit(HasFailure() ? 1 : 0);
  };
  ASSERT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

INSTANTIATE_TEST_SUITE_P(SyscallFailures, SignalSetupFaults,
                         ::testing::Values(Fault::kPipe, Fault::kReadCloexec,
                                           Fault::kWriteCloexec,
                                           Fault::kGetFlags, Fault::kSetFlags,
                                           Fault::kSigaction));
#endif

TEST_F(SignalStatus, UncatchableSignalReturnsError)
{
  auto run = [&] {
    AutoSignalCbHandle recovered;
    bool destroyed{};
    auto cleanup = std::shared_ptr<void>(nullptr, [&](void *) {
      destroyed = true;
      auto retry = try_signal_cb(SIGUSR2, [] {});
      ASSERT_TRUE(retry);
      recovered = *std::move(retry);
    });
    auto result = try_signal_cb(SIGKILL, [cleanup = std::move(cleanup)] {});
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), EINVAL);
    EXPECT_TRUE(destroyed);
    ASSERT_NO_FATAL_FAILURE(check_delivery());
    _exit(HasFailure() ? 1 : 0);
  };
  ASSERT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

TEST_F(SignalStatus, ConcurrentFirstRegistrationsAndCancellation)
{
  auto run = [&] {
    std::counting_semaphore done(0), registered(0), release(0), start(0);
    std::atomic<unsigned> calls{};
    std::vector<std::jthread> threads;
    Defer finish([&] { release.release(threads.size()); });
    for (unsigned i = 0; i < 8; ++i)
      threads.emplace_back([&] {
        start.acquire();
        auto result = try_signal_cb(SIGUSR2, [&] {
          ++calls;
          done.release();
        });
        ASSERT_TRUE(result);
        AutoSignalCbHandle handle(*std::move(result));
        registered.release();
        release.acquire();
      });
    start.release(threads.size());
    for (size_t i = 0; i < threads.size(); ++i)
      ASSERT_TRUE(registered.try_acquire_for(seconds(5)));
    ASSERT_EQ(raise(SIGUSR2), 0);
    for (size_t i = 0; i < threads.size(); ++i)
      ASSERT_TRUE(done.try_acquire_for(seconds(5)));
    release.release(threads.size());
    threads.clear();
    auto before = calls.load();
    ASSERT_NO_FATAL_FAILURE(check_delivery());
    EXPECT_EQ(calls, before);
    _exit(HasFailure() ? 1 : 0);
  };
  ASSERT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}
