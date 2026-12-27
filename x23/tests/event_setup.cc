#include <array>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <system_error>

#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include "x23/event.h"

#if USE_EPOLL
#include <sys/eventfd.h>
#endif

using namespace x23;

class EventSetup : public ::testing::Test {
public:
  enum Fault {
    kNone,
#if USE_EPOLL
    kCreate,
    kEventFd,
    kRegister,
#else
    kPipe,
    kReadCloexec,
    kReadGetFlags,
    kReadSetFlags,
    kWriteCloexec,
    kWriteGetFlags,
    kWriteSetFlags,
#endif
    kThread,
  };
  static inline std::atomic<Fault> fault{kNone};
  static inline bool tracking{};
  static inline std::array<int, 2> opened{-1, -1};
  static constexpr std::array faults{
#if USE_EPOLL
      kCreate,
      kEventFd,
      kRegister,
#else
      kPipe,         kReadCloexec,   kReadGetFlags,  kReadSetFlags,
      kWriteCloexec, kWriteGetFlags, kWriteSetFlags,
#endif
  };

  static bool reject(Fault expected)
  {
    if (!fault.compare_exchange_strong(expected, kNone))
      return false;
    errno = EIO;
    return true;
  }

protected:
  ThreadPool pool_{8};

  void TearDown() override
  {
    fault = kNone;
    tracking = false;
  }

  static void arm(Fault next)
  {
    opened = {-1, -1};
    tracking = true;
    fault = next;
  }

  static void closed()
  {
    EXPECT_EQ(fault, kNone);
    tracking = false;
    for (int fd : opened)
      if (fd >= 0) {
        EXPECT_EQ(fcntl(fd, F_GETFD), -1);
        EXPECT_EQ(errno, EBADF);
      }
  }

  static void flags()
  {
    tracking = false;
    for (int fd : opened) {
      ASSERT_GE(fd, 0);
      int flags = fcntl(fd, F_GETFD);
      ASSERT_NE(flags, -1);
      EXPECT_NE(flags & FD_CLOEXEC, 0);
    }
#if USE_EPOLL
    int flags = fcntl(opened[1], F_GETFL);
    ASSERT_NE(flags, -1);
    EXPECT_NE(flags & O_NONBLOCK, 0);
#else
    for (int fd : opened) {
      int flags = fcntl(fd, F_GETFL);
      ASSERT_NE(flags, -1);
      EXPECT_NE(flags & O_NONBLOCK, 0);
    }
#endif
  }

  Async<std::expected<std::unique_ptr<CoroPoll>, Errno>> make_on_worker()
  {
    co_await pool_.bg();
    co_return CoroPoll::try_make(pool_);
  }

  Async<std::unique_ptr<CoroPoll>> make_throwing_on_worker()
  {
    co_await pool_.bg();
    co_return std::make_unique<CoroPoll>(pool_);
  }

  static void read_byte(CoroPoll &cp)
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
    ASSERT_EQ(::write(writer.get(), "x", 1), 1);
    auto result = pending();
    finish.release();
    ASSERT_TRUE(result);
    EXPECT_EQ(*result, 1U);
    ASSERT_EQ(out.size(), 1U);
    EXPECT_EQ(out[0], 'x');
  }
};

extern "C" {
#if USE_EPOLL
int __real_epoll_create1(int);
int __real_eventfd(unsigned, int);
int __real_epoll_ctl(int, int, int, epoll_event *);

int
__wrap_epoll_create1(int flags)
{
  if (EventSetup::reject(EventSetup::kCreate))
    return -1;
  int fd = __real_epoll_create1(flags);
  if (EventSetup::tracking)
    EventSetup::opened[0] = fd;
  return fd;
}

int
__wrap_eventfd(unsigned init, int flags)
{
  if (EventSetup::reject(EventSetup::kEventFd))
    return -1;
  int fd = __real_eventfd(init, flags);
  if (EventSetup::tracking)
    EventSetup::opened[1] = fd;
  return fd;
}

int
__wrap_epoll_ctl(int epfd, int op, int fd, epoll_event *event)
{
  if (op == EPOLL_CTL_ADD && EventSetup::reject(EventSetup::kRegister))
    return -1;
  return __real_epoll_ctl(epfd, op, fd, event);
}
#else
int __real_pipe(int *);
int __real_fcntl(int, int, ...);

int
__wrap_pipe(int *fds)
{
  if (EventSetup::reject(EventSetup::kPipe))
    return -1;
  int result = __real_pipe(fds);
  if (!result && EventSetup::tracking)
    EventSetup::opened = {fds[0], fds[1]};
  return result;
}

int
__wrap_fcntl(int fd, int command, ...)
{
  if (EventSetup::tracking)
    for (unsigned i = 0; i < EventSetup::opened.size(); ++i)
      if (fd == EventSetup::opened[i]) {
        using E = EventSetup;
        if ((command == F_SETFD &&
             E::reject(i ? E::kWriteCloexec : E::kReadCloexec)) ||
            (command == F_GETFL &&
             E::reject(i ? E::kWriteGetFlags : E::kReadGetFlags)) ||
            (command == F_SETFL &&
             E::reject(i ? E::kWriteSetFlags : E::kReadSetFlags)))
          return -1;
      }
  if (command == F_GETFD || command == F_GETFL)
    return __real_fcntl(fd, command);
  va_list args;
  va_start(args, command);
  int value = va_arg(args, int);
  va_end(args);
  return __real_fcntl(fd, command, value);
}
#endif

int
pthread_create(pthread_t *thread, const pthread_attr_t *attr,
               void *(*start)(void *), void *arg) noexcept
{
  static const auto real = reinterpret_cast<decltype(&pthread_create)>(
      dlsym(RTLD_NEXT, "pthread_create"));
  if (EventSetup::reject(EventSetup::kThread))
    return EAGAIN;
  return real(thread, attr, start, arg);
}
}

TEST_F(EventSetup, CheckedFailuresCloseDescriptorsAndRetry)
{
  for (auto next : faults) {
    SCOPED_TRACE(next);
    arm(next);
    auto failed = CoroPoll::try_make(pool_);
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error(), EIO);
    ASSERT_NO_FATAL_FAILURE(closed());
    arm(kNone);
    auto retry = CoroPoll::try_make(pool_);
    ASSERT_TRUE(retry);
    ASSERT_NO_FATAL_FAILURE(flags());
    ASSERT_NO_FATAL_FAILURE(read_byte(**retry));
  }
}

TEST_F(EventSetup, WorkerSetupFailuresReturnAndCloseDescriptors)
{
  for (auto next : faults) {
    SCOPED_TRACE(next);
    arm(next);
    auto failed = make_on_worker()();
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error(), EIO);
    ASSERT_NO_FATAL_FAILURE(closed());
    arm(kNone);
    auto retry = make_on_worker()();
    ASSERT_TRUE(retry);
    ASSERT_NO_FATAL_FAILURE(flags());
    ASSERT_NO_FATAL_FAILURE(read_byte(**retry));
  }
}

TEST_F(EventSetup, WorkerThreadFailureClosesDescriptors)
{
  arm(kThread);
  EXPECT_THROW(make_on_worker()(), std::system_error);
  ASSERT_NO_FATAL_FAILURE(closed());
  arm(kNone);
  auto retry = make_on_worker()();
  ASSERT_TRUE(retry);
  ASSERT_NO_FATAL_FAILURE(read_byte(**retry));
}

TEST_F(EventSetup, WorkerConstructorFailuresCloseDescriptorsAndRetry)
{
  for (auto next : faults) {
    SCOPED_TRACE(next);
    arm(next);
    try {
      auto failed = make_throwing_on_worker()();
      FAIL() << "setup failure accepted";
    } catch (const std::system_error &error) {
      EXPECT_EQ(error.code().value(), EIO);
    }
    ASSERT_NO_FATAL_FAILURE(closed());
    arm(kNone);
    auto retry = make_throwing_on_worker()();
    ASSERT_NO_FATAL_FAILURE(flags());
    ASSERT_NO_FATAL_FAILURE(read_byte(*retry));
  }
}

TEST_F(EventSetup, WorkerConstructorThreadFailureClosesDescriptors)
{
  arm(kThread);
  try {
    auto failed = make_throwing_on_worker()();
    FAIL() << "thread creation failure accepted";
  } catch (const std::system_error &error) {
    EXPECT_EQ(error.code().value(), EAGAIN);
  }
  ASSERT_NO_FATAL_FAILURE(closed());
  arm(kNone);
  auto retry = make_throwing_on_worker()();
  ASSERT_NO_FATAL_FAILURE(read_byte(*retry));
}

TEST_F(EventSetup, ConstructorFailuresCloseDescriptorsAndRetry)
{
  for (auto next : faults) {
    SCOPED_TRACE(next);
    arm(next);
    try {
      CoroPoll cp(pool_);
      FAIL() << "setup failure accepted";
    } catch (const std::system_error &error) {
      EXPECT_EQ(error.code().value(), EIO);
    }
    ASSERT_NO_FATAL_FAILURE(closed());
    arm(kNone);
    CoroPoll retry(pool_);
    ASSERT_NO_FATAL_FAILURE(flags());
    ASSERT_NO_FATAL_FAILURE(read_byte(retry));
  }
}

TEST_F(EventSetup, ThreadFailureClosesDescriptorsAndRetrySucceeds)
{
  arm(kThread);
  try {
    auto result = CoroPoll::try_make(pool_);
    FAIL() << "thread creation failure accepted";
  } catch (const std::system_error &error) {
    EXPECT_EQ(error.code().value(), EAGAIN);
  }
  ASSERT_NO_FATAL_FAILURE(closed());
  arm(kNone);
  auto retry = CoroPoll::try_make(pool_);
  ASSERT_TRUE(retry);
  ASSERT_NO_FATAL_FAILURE(flags());
  ASSERT_NO_FATAL_FAILURE(read_byte(**retry));
}
