#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <format>
#include <string_view>
#include <system_error>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <gtest/gtest.h>

#include "x23/sockio.h"

using namespace x23;

namespace {

#ifdef __linux__
std::atomic<int> fail_fcntl_command{-1}, failed_fcntl_fd{-1};
enum class ListenFault {
  kNone,
  kSocket,
  kIpv6Only,
  kReuseaddr,
  kBind,
  kListen
};
ListenFault listen_fault = ListenFault::kNone;
bool ipv4_only = false;
int failed_listen_fd = -1, socket_calls = 0;

bool
fail_listen_call(ListenFault fault, int fd)
{
  if (listen_fault != fault)
    return false;
  listen_fault = ListenFault::kNone;
  failed_listen_fd = fd;
  errno = EIO;
  return true;
}
#endif

sockaddr_storage
numeric_addr(const char *host, uint16_t port)
{
  sockaddr_storage result{};
  if (strchr(host, ':')) {
    sockaddr_in6 addr{};
    addr.sin6_family = AF_INET6;
    addr.sin6_port = htons(port);
    EXPECT_EQ(inet_pton(AF_INET6, host, &addr.sin6_addr), 1);
    memcpy(&result, &addr, sizeof(addr));
  }
  else {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    EXPECT_EQ(inet_pton(AF_INET, host, &addr.sin_addr), 1);
    memcpy(&result, &addr, sizeof(addr));
  }
  return result;
}

} // namespace

#ifdef __linux__
extern "C" int __real_fcntl(int, int, ...);
extern "C" int __real_socket(int, int, int);
extern "C" int __real_setsockopt(int, int, int, const void *, socklen_t);
extern "C" int __real_bind(int, const sockaddr *, socklen_t);
extern "C" int __real_listen(int, int);

extern "C" int
__wrap_socket(int family, int type, int protocol)
{
  ++socket_calls;
  if (ipv4_only && family == AF_INET6) {
    errno = EAFNOSUPPORT;
    return -1;
  }
  if (fail_listen_call(ListenFault::kSocket, -1))
    return -1;
  return __real_socket(family, type, protocol);
}

extern "C" int
__wrap_setsockopt(int fd, int level, int option, const void *value,
                  socklen_t len)
{
  if ((level == IPPROTO_IPV6 && option == IPV6_V6ONLY &&
       fail_listen_call(ListenFault::kIpv6Only, fd)) ||
      (level == SOL_SOCKET && option == SO_REUSEADDR &&
       fail_listen_call(ListenFault::kReuseaddr, fd)))
    return -1;
  return __real_setsockopt(fd, level, option, value, len);
}

extern "C" int
__wrap_bind(int fd, const sockaddr *addr, socklen_t len)
{
  if (fail_listen_call(ListenFault::kBind, fd))
    return -1;
  return __real_bind(fd, addr, len);
}

extern "C" int
__wrap_listen(int fd, int backlog)
{
  if (fail_listen_call(ListenFault::kListen, fd))
    return -1;
  return __real_listen(fd, backlog);
}

extern "C" int
__wrap_fcntl(int fd, int command, ...)
{
  int expected = command;
  if (fail_fcntl_command.compare_exchange_strong(expected, -1)) {
    failed_fcntl_fd = fd;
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
#endif

TEST(HostPort, ParseAndFormat)
{
  HostPort hp;
  ASSERT_TRUE(hp.parse("127.0.0.1:1234"));
  EXPECT_EQ(std::string_view(hp.host), "127.0.0.1");
  EXPECT_EQ(std::string_view(hp.port), "1234");
  EXPECT_EQ(std::string_view(hp.show()), "127.0.0.1:1234");
  EXPECT_EQ(std::format("{}", hp), "127.0.0.1:1234");

  ASSERT_TRUE(hp.parse("[2001:db8::1]:65535"));
  EXPECT_EQ(std::string_view(hp.host), "2001:db8::1");
  EXPECT_EQ(std::string_view(hp.port), "65535");
  EXPECT_EQ(std::string_view(hp.show()), "[2001:db8::1]:65535");

  ASSERT_TRUE(hp.parse("example.test:http"));
  EXPECT_EQ(std::string_view(hp.host), "example.test");
  EXPECT_EQ(std::string_view(hp.port), "http");
  for (auto input : {"", "example.test", ":80"}) {
    EXPECT_FALSE(hp.parse(input));
    EXPECT_EQ(std::string_view(hp.host), "example.test");
    EXPECT_EQ(std::string_view(hp.port), "http");
  }
}

TEST(SocketAddress, NumericRoundTrip)
{
  for (auto host : {"192.0.2.1", "2001:db8::1", "::1"}) {
    SCOPED_TRACE(host);
    auto addr = numeric_addr(host, 4321);
    HostPort hp(addr);
    EXPECT_EQ(std::string_view(hp.host), host);
    EXPECT_EQ(std::string_view(hp.port), "4321");
    EXPECT_EQ(get_port(addr), 4321);
    EXPECT_EQ(std::string_view(show_ipaddr(addr)), host);
    EXPECT_EQ(std::string_view(show_addr(addr)), std::string_view(hp.show()));
    EXPECT_EQ(sockaddr_len(addr), addr.ss_family == AF_INET
                                      ? sizeof(sockaddr_in)
                                      : sizeof(sockaddr_in6));
  }

  auto mapped = numeric_addr("::ffff:192.0.2.1", 80);
  EXPECT_EQ(std::string_view(show_ipaddr(mapped)), "192.0.2.1");
  EXPECT_EQ(std::string_view(show_addr(mapped)), "192.0.2.1:80");
}

TEST(SocketAddress, LoopbackRanges)
{
  for (auto host : {"127.0.0.1", "127.42.0.99", "::1", "::ffff:127.0.0.1",
                    "::ffff:127.255.255.254"}) {
    SCOPED_TRACE(host);
    EXPECT_TRUE(is_loopback(numeric_addr(host, 0)));
  }
  for (auto host : {"0.0.0.0", "126.255.255.255", "128.0.0.1", "192.0.2.1",
                    "::", "2001:db8::1", "::ffff:192.0.2.1"}) {
    SCOPED_TRACE(host);
    EXPECT_FALSE(is_loopback(numeric_addr(host, 0)));
  }
}

TEST(SocketAddress, OtherFamilies)
{
  sockaddr_storage addr{};
  addr.ss_family = AF_UNIX;
  EXPECT_EQ(sockaddr_len(addr), sizeof(sockaddr_un));
  EXPECT_EQ(std::string_view(show_addr(addr)), "AF_UNIX");
  EXPECT_FALSE(is_loopback(addr));
  EXPECT_THROW(get_port(addr), std::system_error);
  EXPECT_THROW(show_ipaddr(addr), std::system_error);

  addr.ss_family = AF_UNSPEC;
  EXPECT_EQ(sockaddr_len(addr), socklen_t{0});
  EXPECT_EQ(std::string_view(show_addr(addr)), "sa_family 0");
  EXPECT_FALSE(is_loopback(addr));
  EXPECT_THROW(get_port(addr), std::system_error);
  EXPECT_THROW(show_ipaddr(addr), std::system_error);
}

TEST(SocketOptions, NonblockPreservesFlags)
{
  UniqueFd fd(socket(AF_INET, SOCK_STREAM, 0));
  ASSERT_TRUE(fd);
  int flags = fcntl(fd.get(), F_GETFL);
  ASSERT_NE(flags, -1);
  for (bool checked : {false, true})
    for (bool on : {false, true, true, false, false}) {
      errno = EIO;
      if (checked)
        EXPECT_EQ(try_set_nonblock(fd, on), 0);
      else
        set_nonblock(fd, on);
      EXPECT_EQ(fcntl(fd.get(), F_GETFL), on ? flags | O_NONBLOCK : flags);
    }
}

TEST(SocketOptions, NoDelayAndAbortiveClose)
{
  for (bool checked : {false, true}) {
    UniqueFd fd(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(fd);
    for (bool on : {true, false}) {
      errno = EIO;
      if (checked)
        EXPECT_EQ(try_set_nodelay(fd, on), 0);
      else
        set_nodelay(fd, on);
      int value = -1;
      socklen_t len = sizeof(value);
      ASSERT_EQ(getsockopt(fd.get(), IPPROTO_TCP, TCP_NODELAY, &value, &len),
                0);
      // Enabled boolean socket options need not read back as exactly 1.
      EXPECT_EQ(value != 0, on);
    }
    errno = EIO;
    if (checked)
      EXPECT_EQ(try_enable_abortive_close(fd), 0);
    else
      enable_abortive_close(fd);
    linger value{};
    socklen_t len = sizeof(value);
    ASSERT_EQ(getsockopt(fd.get(), SOL_SOCKET, SO_LINGER, &value, &len), 0);
    EXPECT_NE(value.l_onoff, 0);
    EXPECT_EQ(value.l_linger, 0);
  }
}

TEST(TcpListen, AddressInUse)
{
  UniqueFd first = stcplisten(numeric_addr("127.0.0.1", 0));
  const sockaddr_storage taken = local_addr(first);

  auto second = try_tcplisten(taken);
  ASSERT_FALSE(second);
  EXPECT_EQ(second.error(), EADDRINUSE);

  try {
    stcplisten(taken);
    ADD_FAILURE() << "stcplisten bound an address that is in use";
  } catch (const std::system_error &e) {
    EXPECT_EQ(e.code(), std::errc::address_in_use);
    EXPECT_TRUE(std::string_view(e.what()).starts_with(
        std::format("listen on {}", HostPort(taken))))
        << e.what();
  }
}

TEST(SocketOptions, InvalidDescriptor)
{
  BorrowedFd fd(-1);
  EXPECT_EQ(try_set_nonblock(fd), EBADF);
  EXPECT_EQ(try_set_nodelay(fd), EBADF);
  EXPECT_EQ(try_enable_abortive_close(fd), EBADF);
  EXPECT_THROW(set_nonblock(fd), std::system_error);
  EXPECT_THROW(set_nodelay(fd), std::system_error);
  EXPECT_THROW(enable_abortive_close(fd), std::system_error);
  EXPECT_THROW(local_addr(fd), std::system_error);
  EXPECT_THROW(remote_addr(fd), std::system_error);
}

TEST(TcpListen, CheckedListenerSetsFlags)
{
  auto fd = try_tcplisten(numeric_addr("127.0.0.1", 0));
  ASSERT_TRUE(fd);
  EXPECT_NE(fcntl(fd->get(), F_GETFL) & O_NONBLOCK, 0);
  EXPECT_NE(fcntl(fd->get(), F_GETFD) & FD_CLOEXEC, 0);
}

TEST(TcpListen, CheckedBlockingListenerAcceptsConnections)
{
  auto listener = try_stcplisten(numeric_addr("127.0.0.1", 0));
  ASSERT_TRUE(listener);
  EXPECT_EQ(fcntl(listener->get(), F_GETFL) & O_NONBLOCK, 0);
  EXPECT_NE(fcntl(listener->get(), F_GETFD) & FD_CLOEXEC, 0);
  auto client = tcpconnect(local_addr(*listener));
  ASSERT_TRUE(client);
  UniqueFd server(accept(listener->get(), nullptr, nullptr));
  EXPECT_TRUE(server);
  auto second = try_stcplisten(local_addr(*listener));
  ASSERT_FALSE(second);
  EXPECT_EQ(second.error(), EADDRINUSE);
}

TEST(TcpListen, CheckedListenerRejectsNonIpAddress)
{
  sockaddr_storage addr{};
  addr.ss_family = AF_UNIX;
  auto result = try_stcplisten(addr);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), EINVAL);
}

TEST(TcpListen, CheckedPortListenerAcceptsIpv4)
{
  for (bool nonblock : {false, true}) {
    auto listener =
        nonblock ? try_tcplisten(uint16_t{0}) : try_stcplisten(uint16_t{0});
    ASSERT_TRUE(listener);
    EXPECT_EQ((fcntl(listener->get(), F_GETFL) & O_NONBLOCK) != 0, nonblock);
    EXPECT_NE(fcntl(listener->get(), F_GETFD) & FD_CLOEXEC, 0);
    auto bound = local_addr(*listener);
    if (bound.ss_family == AF_INET6) {
      int v6only = -1;
      socklen_t len = sizeof(v6only);
      ASSERT_EQ(getsockopt(listener->get(), IPPROTO_IPV6, IPV6_V6ONLY, &v6only,
                           &len),
                0);
      EXPECT_EQ(v6only, 0);
    }
    auto client = tcpconnect(numeric_addr("127.0.0.1", get_port(bound)));
    ASSERT_TRUE(client);
    // connect can return before the listener has queued the connection.
    pollfd pfd{.fd = listener->get(), .events = POLLIN, .revents = 0};
    ASSERT_EQ(poll(&pfd, 1, 10'000), 1);
    UniqueFd server(accept(listener->get(), nullptr, nullptr));
    EXPECT_TRUE(server);
  }
}

#ifdef __linux__
TEST(TcpListen, CheckedPortListenerFallsBackToIpv4)
{
  ipv4_only = true;
  Defer reset([] { ipv4_only = false; });
  for (bool nonblock : {false, true}) {
    socket_calls = 0;
    auto listener =
        nonblock ? try_tcplisten(uint16_t{0}) : try_stcplisten(uint16_t{0});
    ASSERT_TRUE(listener);
    EXPECT_EQ(socket_calls, 2);
    EXPECT_EQ((fcntl(listener->get(), F_GETFL) & O_NONBLOCK) != 0, nonblock);
    EXPECT_NE(fcntl(listener->get(), F_GETFD) & FD_CLOEXEC, 0);
    auto bound = local_addr(*listener);
    EXPECT_EQ(bound.ss_family, AF_INET);
    auto client = tcpconnect(numeric_addr("127.0.0.1", get_port(bound)));
    ASSERT_TRUE(client);
    pollfd pfd{.fd = listener->get(), .events = POLLIN, .revents = 0};
    ASSERT_EQ(poll(&pfd, 1, 10'000), 1);
    UniqueFd server(accept(listener->get(), nullptr, nullptr));
    EXPECT_TRUE(server);
  }
}

TEST(TcpListen, PortSetupFailuresReturnErrorAndCloseSocket)
{
  Defer reset([] {
    ipv4_only = false;
    listen_fault = ListenFault::kNone;
    fail_fcntl_command = -1;
  });
  UniqueFd ipv6(socket(AF_INET6, SOCK_STREAM, 0));
  ASSERT_TRUE(ipv6 || errno == EAFNOSUPPORT);
  auto reserved = stcplisten(uint16_t{0});
  const auto port = get_port(local_addr(reserved));
  for (bool fallback : {false, true}) {
    if (!fallback && !ipv6)
      continue;
    ipv4_only = fallback;
    for (auto fault :
         {ListenFault::kSocket, ListenFault::kIpv6Only, ListenFault::kReuseaddr,
          ListenFault::kBind, ListenFault::kListen}) {
      if (fallback && fault == ListenFault::kIpv6Only)
        continue;
      SCOPED_TRACE(std::format("fallback {} fault {}", fallback, int(fault)));
      listen_fault = fault;
      socket_calls = 0;
      auto result = try_stcplisten(fault == ListenFault::kReuseaddr ? port : 0);
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error(), EIO);
      ASSERT_EQ(listen_fault, ListenFault::kNone);
      EXPECT_EQ(socket_calls, fallback ? 2 : 1);
      if (fault != ListenFault::kSocket) {
        ASSERT_GE(failed_listen_fd, 0);
        EXPECT_EQ(fcntl(failed_listen_fd, F_GETFD), -1);
        EXPECT_EQ(errno, EBADF);
      }
    }
    for (int command : {F_GETFD, F_SETFD, F_GETFL, F_SETFL}) {
      fail_fcntl_command = command;
      auto result = try_tcplisten(uint16_t{0});
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error(), EIO);
      EXPECT_EQ(fail_fcntl_command.load(), -1);
      ASSERT_GE(failed_fcntl_fd.load(), 0);
      EXPECT_EQ(fcntl(failed_fcntl_fd, F_GETFD), -1);
      EXPECT_EQ(errno, EBADF);
    }
  }
}

TEST(TcpListen, ThrowingPortWrapperPreservesErrorCode)
{
  listen_fault = ListenFault::kBind;
  Defer reset([] { listen_fault = ListenFault::kNone; });
  try {
    stcplisten(uint16_t{0});
    ADD_FAILURE() << "stcplisten ignored bind failure";
  } catch (const std::system_error &err) {
    EXPECT_EQ(err.code().value(), EIO);
  }
  EXPECT_EQ(listen_fault, ListenFault::kNone);
  ASSERT_GE(failed_listen_fd, 0);
  EXPECT_EQ(fcntl(failed_listen_fd, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
}

TEST(SocketOptions, FcntlFailures)
{
  UniqueFd fd(socket(AF_INET, SOCK_STREAM, 0));
  ASSERT_TRUE(fd);
  for (int command : {F_GETFL, F_SETFL}) {
    SCOPED_TRACE(command);
    fail_fcntl_command = command;
    EXPECT_EQ(try_set_nonblock(fd), EIO);
    EXPECT_EQ(fail_fcntl_command.load(), -1);
    EXPECT_EQ(fcntl(fd.get(), F_GETFL) & O_NONBLOCK, 0);
    fail_fcntl_command = command;
    try {
      set_nonblock(fd);
      ADD_FAILURE() << "set_nonblock ignored fcntl failure";
    } catch (const std::system_error &err) {
      EXPECT_EQ(err.code().value(), EIO);
    }
    EXPECT_EQ(fail_fcntl_command.load(), -1);
  }
}

TEST(TcpListen, NonblockFailureClosesListener)
{
  for (int command : {F_GETFL, F_SETFL}) {
    SCOPED_TRACE(command);
    fail_fcntl_command = command;
    auto fd = try_tcplisten(numeric_addr("127.0.0.1", 0));
    ASSERT_FALSE(fd);
    EXPECT_EQ(fd.error(), EIO);
    EXPECT_EQ(fail_fcntl_command.load(), -1);
    ASSERT_GE(failed_fcntl_fd.load(), 0);
    EXPECT_EQ(fcntl(failed_fcntl_fd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
  }
}

#ifndef SOCK_CLOEXEC
TEST(SocketOptions, CloexecFailureClosesSocketAndPreservesErrno)
{
  for (int command : {F_GETFD, F_SETFD}) {
    fail_fcntl_command = command;
    auto fd = cloexec_stream_socket(AF_INET);
    EXPECT_FALSE(fd);
    EXPECT_EQ(errno, EIO);
    EXPECT_EQ(fail_fcntl_command.load(), -1);
    ASSERT_GE(failed_fcntl_fd.load(), 0);
    EXPECT_EQ(fcntl(failed_fcntl_fd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
  }
}
#endif
#endif
