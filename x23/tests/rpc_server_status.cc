#include <atomic>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <cstdarg>
#include <expected>
#include <memory>
#include <semaphore>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include "tests/xdrtest.hh"
#include "x23/rpc.h"

using namespace x23;
using namespace std::chrono;

namespace {

#ifdef __linux__
enum class Fault { kNone, kNoDelay, kLogger, kStream };
std::atomic<Fault> fault{Fault::kNone};
std::atomic<int> failed_fd{-1}, fail_fcntl_fd{-1};
std::atomic<bool> fail_local{}, observe_listener{};
std::atomic<int> observed_listener{-1};
std::binary_semaphore listening{0};
#endif

struct EchoServer {
  using rpc_service = blank_rpc_v1;
  void null() {}
  Data echo(Data value) { return value; }
};

class RpcServerStatus : public ::testing::Test {
protected:
  std::unique_ptr<ThreadPool> pool_;
  std::unique_ptr<CoroPoll> cp_;
  EchoServer impl_;
  DestroyInhibit stopped_;
  std::vector<RefPtr<detail::RpcStreamImpl>> servers_;
  std::atomic<unsigned> callbacks_{};
  BorrowedFd lfd_{-1};
  UniqueFd log_;
  RpcTraceMode saved_;
  sockaddr_storage address_{};

  void SetUp() override
  {
    saved_ = server_trace();
    auto pool = ThreadPool::try_make(8);
    ASSERT_TRUE(pool);
    pool_ = *std::move(pool);
    auto cp = CoroPoll::try_make(*pool_);
    ASSERT_TRUE(cp);
    cp_ = *std::move(cp);
    log_.reset(open("/dev/null", O_WRONLY | O_CLOEXEC));
    ASSERT_TRUE(log_);
    server_trace() = {.mode = RpcTraceMode::kNone, .fd = log_.get()};
    auto address = HostPort("127.0.0.1", 0).to_addr(/*dns=*/false);
    ASSERT_TRUE(address);
    address_ = *address;
  }

  void TearDown() override
  {
#ifdef __linux__
    fault = Fault::kNone;
    fail_fcntl_fd = -1;
    fail_local = false;
    observe_listener = false;
#endif
    if (cp_) {
      if (lfd_.get() >= 0)
        cp_->poison(lfd_);
      stopped_.destroy_wait();
      for (auto &server : servers_)
        server->fail();
      servers_.clear();
      cp_.reset();
    }
    pool_.reset();
    server_trace() = saved_;
  }

  auto callback()
  {
    return [this, keep = RefPtr(stopped_)](auto config) {
      servers_.emplace_back(*config);
      config->server(&impl_);
      ++callbacks_;
    };
  }

  void roundtrip(uint16_t port)
  {
    auto address = HostPort("127.0.0.1", port).to_addr(/*dns=*/false);
    ASSERT_TRUE(address);
    auto connection = tcpconnect(*address);
    ASSERT_TRUE(connection);
    auto config = RpcStream<>::try_make(*cp_, *std::move(connection));
    ASSERT_TRUE(config);
    Defer stop([&] { (*config)->fail(); });
    auto client = (*config)->try_client(blank_rpc_v1{});
    ASSERT_TRUE(client);
    auto reply = client->echo(Data{1, 2, 3})();
    ASSERT_TRUE(reply);
    EXPECT_EQ(*reply, (Data{1, 2, 3}));
    EXPECT_TRUE(client->null()());
  }
};

class RpcServerModes
  : public RpcServerStatus,
    public ::testing::WithParamInterface<std::tuple<RpcTraceMode::Mode, bool>> {
};

} // namespace

#ifdef __linux__
extern "C" {
int __real_getpeername(int, sockaddr *, socklen_t *);
int __real_getsockname(int, sockaddr *, socklen_t *);
int __real_setsockopt(int, int, int, const void *, socklen_t);
int __real_fcntl(int, int, ...);
int __real_listen(int, int);

int
__wrap_getpeername(int fd, sockaddr *address, socklen_t *size)
{
  auto expected = fault.load();
  if ((expected == Fault::kLogger || expected == Fault::kStream) &&
      fault.compare_exchange_strong(expected, Fault::kNone)) {
    failed_fd = fd;
    if (expected == Fault::kLogger) {
      errno = EIO;
      return -1;
    }
    fail_fcntl_fd = fd;
  }
  return __real_getpeername(fd, address, size);
}

int
__wrap_getsockname(int fd, sockaddr *address, socklen_t *size)
{
  if (fail_local.exchange(false)) {
    failed_fd = fd;
    errno = EIO;
    return -1;
  }
  return __real_getsockname(fd, address, size);
}

int
__wrap_setsockopt(int fd, int level, int option, const void *value,
                  socklen_t size)
{
  auto expected = Fault::kNoDelay;
  if (level == IPPROTO_TCP && option == TCP_NODELAY &&
      fault.compare_exchange_strong(expected, Fault::kNone)) {
    failed_fd = fd;
    errno = EIO;
    return -1;
  }
  return __real_setsockopt(fd, level, option, value, size);
}

int
__wrap_fcntl(int fd, int command, ...)
{
  int expected = fd;
  if (command == F_GETFL &&
      fail_fcntl_fd.compare_exchange_strong(expected, -1)) {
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
__wrap_listen(int fd, int backlog)
{
  int result = __real_listen(fd, backlog);
  if (result == 0 && observe_listener.exchange(false)) {
    observed_listener = fd;
    listening.release();
  }
  return result;
}
}
#endif

TEST(RpcTraceStatus, ForwardsCheckedValuesAndErrors)
{
  for (auto mode :
       {RpcTraceMode::kNone, RpcTraceMode::kTrace, RpcTraceMode::kCsv}) {
    RpcTraceMode trace{.mode = mode};
    auto result = trace.try_with_logger(
        -1,
        [value = std::make_unique<int>(42)](
            auto) mutable -> std::expected<std::unique_ptr<int>, Errno> {
          return std::move(value);
        });
    ASSERT_TRUE(result);
    EXPECT_EQ(**result, 42);
    EXPECT_EQ(trace.try_with_logger(-1, [](auto) -> Errno { return EIO; }),
              EIO);
  }
}

TEST(RpcTraceStatus, CsvInitializationFailureSkipsCallback)
{
  RpcTraceMode trace{.mode = RpcTraceMode::kCsv, .fd = STDERR_FILENO};
  bool called = false;
  EXPECT_EQ(trace.try_with_logger(-1,
                                  [&](auto) -> Errno {
                                    called = true;
                                    return 0;
                                  }),
            EBADF);
  EXPECT_FALSE(called);
#ifdef __cpp_exceptions
  EXPECT_THROW(trace.with_logger(-1, [](auto) {}), std::system_error);
  trace.mode = RpcTraceMode::kNone;
  int value = 42;
  EXPECT_EQ(&trace.with_logger(-1, [&](auto) -> int & { return value; }),
            &value);
#endif
}

TEST_P(RpcServerModes, CheckedServerCompletesRequests)
{
  auto [mode, with_address] = GetParam();
  server_trace().mode = mode;
  auto server = with_address
                    ? try_tcp_rpc_server(*cp_, address_, callback())
                    : try_tcp_rpc_server(*cp_, uint16_t{0}, callback());
  ASSERT_TRUE(server);
  lfd_ = server->second;
  EXPECT_NE(server->first, 0);
  roundtrip(server->first);
  EXPECT_EQ(callbacks_, 1U);
}

TEST_F(RpcServerStatus, SetupErrorsReturnWithoutStartingOrWaiting)
{
  // On macOS a wildcard listener can share a port with a loopback listener, so
  // occupy the wildcard address.
  auto occupied = try_tcplisten(uint16_t{0});
  ASSERT_TRUE(occupied);
  sockaddr_storage bound;
  ASSERT_FALSE(try_local_addr_to(&bound, *occupied));
  auto port = try_get_port(bound);
  ASSERT_TRUE(port);
  auto by_port = try_tcp_rpc_server(*cp_, *port, callback());
  ASSERT_FALSE(by_port);
  EXPECT_EQ(by_port.error(), EADDRINUSE);
  auto by_address = try_tcp_rpc_server(*cp_, bound, callback());
  ASSERT_FALSE(by_address);
  EXPECT_EQ(by_address.error(), EADDRINUSE);
  EXPECT_EQ(try_tcp_rpc_server_wait(*cp_, *port, callback()), EADDRINUSE);
  EXPECT_EQ(try_tcp_rpc_server_wait(*cp_, bound, callback()), EADDRINUSE);
  EXPECT_EQ(callbacks_, 0U);
#ifdef __cpp_exceptions
  EXPECT_THROW(tcp_rpc_server(*cp_, *port, callback()), std::system_error);
  EXPECT_THROW(tcp_rpc_server(*cp_, bound, callback()), std::system_error);
  EXPECT_THROW(tcp_rpc_server_wait(*cp_, *port, callback()), std::system_error);
  EXPECT_THROW(tcp_rpc_server_wait(*cp_, bound, callback()), std::system_error);
#endif
}

#ifdef __linux__
TEST_F(RpcServerStatus, AddressLookupFailureClosesListenerAndCanRetry)
{
  fail_local = true;
  auto failed = try_tcp_rpc_server(*cp_, address_, callback());
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error(), EIO);
  EXPECT_EQ(fcntl(failed_fd, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
  EXPECT_EQ(callbacks_, 0U);
  auto server = try_tcp_rpc_server(*cp_, address_, callback());
  ASSERT_TRUE(server);
  lfd_ = server->second;
  roundtrip(server->first);
}

TEST_F(RpcServerStatus, ConnectionSetupFailuresKeepListenerRunning)
{
  server_trace().mode = RpcTraceMode::kCsv;
  auto server = try_tcp_rpc_server(*cp_, address_, callback());
  ASSERT_TRUE(server);
  lfd_ = server->second;
  auto address = HostPort("127.0.0.1", server->first).to_addr(/*dns=*/false);
  ASSERT_TRUE(address);
  unsigned expected_callbacks = 0;
  for (auto failure : {Fault::kNoDelay, Fault::kLogger, Fault::kStream}) {
    SCOPED_TRACE(int(failure));
    UniqueFd client(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(client);
    timeval timeout{.tv_sec = 5};
    ASSERT_EQ(setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout,
                         sizeof(timeout)),
              0);
    fault = failure;
    ASSERT_EQ(::connect(client.get(), reinterpret_cast<sockaddr *>(&*address),
                        sockaddr_len(*address)),
              0);
    char byte;
    EXPECT_EQ(recv(client.get(), &byte, 1, 0), 0);
    EXPECT_EQ(fault, Fault::kNone);
    EXPECT_EQ(fail_fcntl_fd, -1);
    EXPECT_EQ(fcntl(failed_fd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    EXPECT_EQ(callbacks_, expected_callbacks);
    roundtrip(server->first);
    EXPECT_EQ(callbacks_, ++expected_callbacks);
  }
}

TEST_P(RpcServerModes, CheckedWaitReturnsAfterListenerStops)
{
  auto [mode, with_address] = GetParam();
  server_trace().mode = mode;
  observed_listener = -1;
  observe_listener = true;
  int status = -1;
  std::jthread waiter([&] {
    status =
        (with_address ? try_tcp_rpc_server_wait(*cp_, address_, callback())
                      : try_tcp_rpc_server_wait(*cp_, uint16_t{0}, callback()))
            .raw_code();
  });
  Defer finish([&] {
    if (int fd = observed_listener; fd >= 0)
      cp_->poison(fd);
    waiter.join();
  });
  ASSERT_TRUE(listening.try_acquire_for(seconds(5)));
  sockaddr_storage bound;
  ASSERT_FALSE(try_local_addr_to(&bound, observed_listener.load()));
  auto port = try_get_port(bound);
  ASSERT_TRUE(port);
  roundtrip(*port);
  cp_->poison(observed_listener.load());
  waiter.join();
  finish.release();
  EXPECT_EQ(status, 0);
  EXPECT_EQ(callbacks_, 1U);
}
#endif

#ifdef __cpp_exceptions
TEST_F(RpcServerStatus, ThrowingServerWrapperCompletesRequests)
{
  auto [port, fd] = tcp_rpc_server(*cp_, address_, callback());
  lfd_ = fd;
  roundtrip(port);
}
#endif

INSTANTIATE_TEST_SUITE_P(
    LoggersAndAddresses, RpcServerModes,
    ::testing::Combine(::testing::Values(RpcTraceMode::kNone,
                                         RpcTraceMode::kTrace,
                                         RpcTraceMode::kCsv),
                       ::testing::Bool()));
