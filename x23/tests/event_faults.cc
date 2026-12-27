#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <exception>
#include <system_error>
#include <thread>
#include <utility>

#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>

#include <gtest/gtest.h>

#include "x23/event.h"
#include "x23/sockio.h"

using namespace x23;

namespace {

// Inject a single syscall failure; all subsequent calls use the real kernel.
std::atomic<int> create_error{}, eventfd_error{}, ctl_error{}, wait_error{};
std::atomic<int> ctl_operation{};
std::atomic<int> fcntl_command{-1}, failed_socket_fd{-1};
std::atomic<int> nodelay_error{}, socket_error{}, peer_error{};

class ManualPoll : public CoroPoll {
public:
  explicit ManualPoll(ThreadPool &pool) : CoroPoll(pool, no_loop_thread{}) {}
  using CoroPoll::check;
};

} // namespace

extern "C" {
int __real_epoll_create1(int);
int __real_eventfd(unsigned, int);
int __real_epoll_ctl(int, int, int, epoll_event *);
int __real_epoll_wait(int, epoll_event *, int, int);
int __real_fcntl(int, int, ...);
int __real_setsockopt(int, int, int, const void *, socklen_t);
int __real_getsockopt(int, int, int, void *, socklen_t *);
int __real_getpeername(int, sockaddr *, socklen_t *);

int
__wrap_fcntl(int fd, int command, ...)
{
  int expected = command;
  if (fcntl_command.compare_exchange_strong(expected, -1)) {
    failed_socket_fd = fd;
    errno = EIO;
    return -1;
  }
  if (command == F_GETFD || command == F_GETFL)
    return __real_fcntl(fd, command);
  if (command == F_SETFD || command == F_SETFL) {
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

int
__wrap_setsockopt(int fd, int level, int opt, const void *value, socklen_t len)
{
  if (level == IPPROTO_TCP && opt == TCP_NODELAY)
    if (int err = nodelay_error.exchange(0)) {
      failed_socket_fd = fd;
      errno = err;
      return -1;
    }
  return __real_setsockopt(fd, level, opt, value, len);
}

int
__wrap_getsockopt(int fd, int level, int opt, void *value, socklen_t *len)
{
  if (level == SOL_SOCKET && opt == SO_ERROR)
    if (int err = socket_error.exchange(0)) {
      failed_socket_fd = fd;
      errno = err;
      return -1;
    }
  return __real_getsockopt(fd, level, opt, value, len);
}

int
__wrap_getpeername(int fd, sockaddr *addr, socklen_t *len)
{
  if (int err = peer_error.exchange(0)) {
    failed_socket_fd = fd;
    errno = err;
    return -1;
  }
  return __real_getpeername(fd, addr, len);
}

int
__wrap_epoll_create1(int flags)
{
  if (int err = create_error.exchange(0)) {
    errno = err;
    return -1;
  }
  return __real_epoll_create1(flags);
}

int
__wrap_eventfd(unsigned init, int flags)
{
  if (int err = eventfd_error.exchange(0)) {
    errno = err;
    return -1;
  }
  return __real_eventfd(init, flags);
}

int
__wrap_epoll_ctl(int epfd, int op, int fd, epoll_event *event)
{
  if (op == ctl_operation)
    if (int err = ctl_error.exchange(0)) {
      errno = err;
      return -1;
    }
  return __real_epoll_ctl(epfd, op, fd, event);
}

int
__wrap_epoll_wait(int epfd, epoll_event *events, int count, int timeout)
{
  if (int err = wait_error.exchange(0)) {
    errno = err;
    return -1;
  }
  return __real_epoll_wait(epfd, events, count, timeout);
}
}

TEST(EventFaults, ConstructorPropagatesSyscallFailures)
{
  ThreadPool pool(8);
  for (auto *fault : {&create_error, &eventfd_error, &ctl_error}) {
    ctl_operation = EPOLL_CTL_ADD;
    *fault = EMFILE;
    try {
      ManualPoll cp(pool);
      ADD_FAILURE() << "constructor ignored syscall failure";
    } catch (const std::system_error &err) {
      EXPECT_EQ(err.code().value(), EMFILE);
    }
    EXPECT_EQ(fault->load(), 0);
    ManualPoll recovered(pool);
    EXPECT_NO_THROW(recovered.check(0));
  }
}

TEST(EventFaults, PollInterruptionIsRetriedButOtherErrorsPropagate)
{
  ThreadPool pool(8);
  ManualPoll cp(pool);
  wait_error = EINTR;
  EXPECT_NO_THROW(cp.check(0));
  EXPECT_EQ(wait_error.load(), 0);
  wait_error = EBADF;
  try {
    cp.check(0);
    ADD_FAILURE() << "epoll_wait failure ignored";
  } catch (const std::system_error &err) {
    EXPECT_EQ(err.code().value(), EBADF);
  }
  EXPECT_NO_THROW(cp.check(0));
}

TEST(EventFaults, BackgroundLoopPreservesExceptionAtTermination)
{
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  ASSERT_EXIT(
      {
        std::set_terminate(+[] {
          auto error = std::current_exception();
          if (!error)
            std::_Exit(1);
          try {
            std::rethrow_exception(error);
          } catch (const std::system_error &e) {
            std::_Exit(e.code().value() == EBADF ? 0 : 2);
          } catch (...) {
            std::_Exit(3);
          }
        });
        ThreadPool pool(8);
        wait_error = EBADF;
        CoroPoll cp(pool);
        std::this_thread::sleep_for(std::chrono::seconds(5));
        std::_Exit(4);
      },
      ::testing::ExitedWithCode(0), "");
}

TEST(EventFaults, DeleteFailureStillCompletesPendingWait)
{
  ThreadPool pool(8);
  int fds[2];
  ASSERT_EQ(pipe(fds), 0);
  UniqueFd reader(fds[0]), writer(fds[1]);
  set_nonblock(reader);
  ManualPoll cp(pool);
  for (bool poison : {false, true}) {
    auto pending = cp.read_wait(cp.read_clear(reader));
    ctl_operation = EPOLL_CTL_DEL;
    ctl_error = EIO;
    if (poison)
      cp.poison(reader, cp.generation(reader, false));
    else
      cp.reset(reader);
    EXPECT_EQ(ctl_error.load(), 0);
    EXPECT_EQ(pending(), EBADF);
    // The injected error left the kernel registration intact.
    // Clean it up before testing the next activation.
    cp.reset(reader);
    reader.reset();
    int next[2];
    ASSERT_EQ(pipe(next), 0);
    reader.reset(next[0]);
    writer.reset(next[1]);
    set_nonblock(reader);
  }
}

TEST(EventFaults, ConnectReturnsSocketErrors)
{
  ThreadPool pool(8);
  CoroPoll cp(pool);
  auto address = HostPort{"127.0.0.1", uint16_t{0}}.to_addr(false);
  ASSERT_TRUE(address);
  auto listener = try_tcplisten(*address);
  ASSERT_TRUE(listener);
  auto bound = local_addr(*listener);
  for (auto [fault, value] : {std::pair{&fcntl_command, F_GETFL},
                              {&fcntl_command, F_SETFL},
                              {&nodelay_error, EIO},
                              {&socket_error, EIO},
                              {&peer_error, EIO}}) {
    UniqueFd fd(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(fd);
    *fault = value;
    auto result = cp.connect(fd, &bound)();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), EIO);
    EXPECT_EQ(failed_socket_fd.load(), fd.get());
    EXPECT_NE(fcntl(fd.get(), F_GETFD), -1);
    cp.reset(fd);

    failed_socket_fd = -1;
    *fault = value;
    auto owned = cp.tcpconnect(&bound)();
    ASSERT_FALSE(owned);
    EXPECT_EQ(owned.error(), EIO);
    ASSERT_GE(failed_socket_fd.load(), 0);
    EXPECT_EQ(fcntl(failed_socket_fd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
  }
  EXPECT_EQ(fcntl_command.load(), -1);
  EXPECT_EQ(nodelay_error.load(), 0);
  EXPECT_EQ(socket_error.load(), 0);
  EXPECT_EQ(peer_error.load(), 0);
}

TEST(EventFaults, ConnectRetriesPeerNotYetConnected)
{
  ThreadPool pool(8);
  ManualPoll cp(pool);
  auto address = HostPort{"127.0.0.1", uint16_t{0}}.to_addr(false);
  ASSERT_TRUE(address);
  auto listener = try_tcplisten(*address);
  ASSERT_TRUE(listener);
  auto bound = local_addr(*listener);
  UniqueFd client(socket(AF_INET, SOCK_STREAM, 0));
  ASSERT_TRUE(client);
  peer_error = ENOTCONN;
  auto connecting = cp.connect(client, &bound);
  cp.check(1000);
  pool.drain();
  EXPECT_EQ(peer_error.load(), 0);
  EXPECT_FALSE(connecting.operator co_await().await_ready());
  // The injected ENOTCONN needs a second writable wakeup.
  cp.abort(client, /*write=*/true, 0);
  EXPECT_TRUE(connecting());
  cp.reset(client);
}

TEST(EventFaults, AcceptRetriesConnectionSetupFailures)
{
  ThreadPool pool(8);
  CoroPoll cp(pool);
  auto address = HostPort{"127.0.0.1", uint16_t{0}}.to_addr(false);
  ASSERT_TRUE(address);
  auto listener = try_tcplisten(*address);
  ASSERT_TRUE(listener);
  auto bound = local_addr(*listener);
  Defer reset([&] { cp.reset(*listener); });
  for (auto [fault, value] : {
           std::pair{&nodelay_error, EIO},
#if !HAVE_ACCEPT4
           {&fcntl_command, F_GETFL},
           {&fcntl_command, F_SETFL},
           {&fcntl_command, F_SETFD},
#endif
       }) {
    UniqueFd client(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(client);
    ASSERT_EQ(::connect(client.get(), reinterpret_cast<sockaddr *>(&bound),
                        sockaddr_len(bound)),
              0);
    failed_socket_fd = -1;
    *fault = value;
    auto accepting = cp.accept(*listener);
    Defer finish([&] {
      cp.poison(*listener);
      if (auto result = accepting()) {
        UniqueFd fd(*result);
      }
    });
    ASSERT_FALSE(accepting.operator co_await().await_ready());
    ASSERT_GE(failed_socket_fd.load(), 0);
    EXPECT_EQ(fcntl(failed_socket_fd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);

    client.reset(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(client);
    ASSERT_EQ(::connect(client.get(), reinterpret_cast<sockaddr *>(&bound),
                        sockaddr_len(bound)),
              0);
    auto recovered = accepting();
    finish.release();
    ASSERT_TRUE(recovered);
    UniqueFd server(*recovered);
    EXPECT_NE(fcntl(server.get(), F_GETFL) & O_NONBLOCK, 0);
    EXPECT_NE(fcntl(server.get(), F_GETFD) & FD_CLOEXEC, 0);
    int nodelay{};
    socklen_t len = sizeof(nodelay);
    ASSERT_EQ(getsockopt(server.get(), IPPROTO_TCP, TCP_NODELAY, &nodelay,
                         &len),
              0);
    EXPECT_NE(nodelay, 0);
    cp.reset(server);
  }
}
