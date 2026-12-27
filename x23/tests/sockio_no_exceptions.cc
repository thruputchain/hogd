#include <cerrno>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include <arpa/inet.h>
#include <sys/socket.h>

#include <gtest/gtest.h>

#include "x23/sockio.h"

using namespace x23;

static_assert(!std::constructible_from<HostPort, const sockaddr_storage &>);

namespace {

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

#ifdef __linux__
bool fail_ntop = false;
#endif

} // namespace

#ifdef __linux__
extern "C" const char *__real_inet_ntop(int, const void *, char *, socklen_t);
extern "C" const char *
__wrap_inet_ntop(int family, const void *src, char *dst, socklen_t len)
{
  if (std::exchange(fail_ntop, false)) {
    errno = EIO;
    return nullptr;
  }
  return __real_inet_ntop(family, src, dst, len);
}
#endif

TEST(SocketNoExceptions, FormatsAddressesIntoReusedStorage)
{
  Str ip, joined;
  joined.reserve(INET6_ADDRSTRLEN + sizeof("[]:65535") - 1);
  const auto *storage = joined.data();
  HostPort hp;
  for (auto host : {"ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff", "192.0.2.1",
                    "2001:db8::1", "::1"}) {
    SCOPED_TRACE(host);
    for (uint16_t port : {uint16_t{0}, uint16_t{65535}}) {
      auto addr = numeric_addr(host, port);
      auto actual_port = try_get_port(addr);
      ASSERT_TRUE(actual_port);
      EXPECT_EQ(*actual_port, port);
      ASSERT_EQ(try_show_ipaddr_to(&ip, addr), 0);
      EXPECT_EQ(std::string_view(ip), host);
      ASSERT_EQ(hp.try_assign(addr), 0);
      EXPECT_EQ(std::string_view(hp.host), host);
      EXPECT_EQ(std::string_view(hp.port), std::to_string(port));
      ASSERT_EQ(try_show_addr_to(&joined, addr), 0);
      EXPECT_EQ(joined.data(), storage);
      EXPECT_EQ(std::string_view(joined), std::string_view(hp.show()));
    }
  }
  auto mapped = numeric_addr("::ffff:192.0.2.1", 80);
  ASSERT_EQ(try_show_ipaddr_to(&ip, mapped), 0);
  EXPECT_EQ(std::string_view(ip), "192.0.2.1");
  ASSERT_EQ(try_show_addr_to(&joined, mapped), 0);
  EXPECT_EQ(joined.data(), storage);
  EXPECT_EQ(std::string_view(joined), "192.0.2.1:80");
}

TEST(SocketNoExceptions, NonIpFamiliesReturnErrors)
{
  using Family = decltype(sockaddr_storage{}.ss_family);
  for (auto family : {Family{AF_UNSPEC}, Family{AF_UNIX},
                      std::numeric_limits<Family>::max()}) {
    sockaddr_storage addr{};
    addr.ss_family = family;
    auto port = try_get_port(addr);
    ASSERT_FALSE(port);
    EXPECT_EQ(port.error(), EINVAL);
    Str text("unchanged");
    EXPECT_EQ(try_show_ipaddr_to(&text, addr), EINVAL);
    EXPECT_EQ(std::string_view(text), "unchanged");
    HostPort hp("host", 123);
    EXPECT_EQ(hp.try_assign(addr), EINVAL);
    EXPECT_EQ(std::string_view(hp.host), "host");
    EXPECT_EQ(std::string_view(hp.port), "123");
    ASSERT_EQ(try_show_addr_to(&text, addr), 0);
    EXPECT_EQ(std::string_view(text),
              family == AF_UNIX ? "AF_UNIX"
                                : std::format("sa_family {}", family));
  }
}

TEST(SocketNoExceptions, LooksUpBothEndsOfConnection)
{
  auto listener = try_stcplisten(numeric_addr("127.0.0.1", 0));
  ASSERT_TRUE(listener);
  sockaddr_storage bound{}, client_local{}, client_remote{}, server_remote{};
  ASSERT_EQ(try_local_addr_to(&bound, *listener), 0);
  auto bound_port = try_get_port(bound);
  ASSERT_TRUE(bound_port);
  EXPECT_NE(*bound_port, 0);
  auto client = tcpconnect(bound);
  ASSERT_TRUE(client);
  UniqueFd server(accept(listener->get(), nullptr, nullptr));
  ASSERT_TRUE(server);
  ASSERT_EQ(try_local_addr_to(&client_local, *client), 0);
  ASSERT_EQ(try_remote_addr_to(&client_remote, *client), 0);
  ASSERT_EQ(try_remote_addr_to(&server_remote, server), 0);
  Str expected, actual;
  ASSERT_EQ(try_show_addr_to(&expected, bound), 0);
  ASSERT_EQ(try_show_addr_to(&actual, client_remote), 0);
  EXPECT_EQ(actual, expected);
  ASSERT_EQ(try_show_addr_to(&expected, client_local), 0);
  ASSERT_EQ(try_show_addr_to(&actual, server_remote), 0);
  EXPECT_EQ(actual, expected);
}

TEST(SocketNoExceptions, LookupFailuresReturnErrno)
{
  sockaddr_storage addr{};
  EXPECT_EQ(try_local_addr_to(&addr, BorrowedFd(-1)), EBADF);
  EXPECT_EQ(try_remote_addr_to(&addr, BorrowedFd(-1)), EBADF);
  auto socket = cloexec_stream_socket(AF_INET);
  ASSERT_TRUE(socket);
  EXPECT_EQ(try_remote_addr_to(&addr, socket), ENOTCONN);
  ASSERT_EQ(try_local_addr_to(&addr, socket), 0);
  auto port = try_get_port(addr);
  ASSERT_TRUE(port);
  EXPECT_EQ(*port, 0);
}

#ifdef __linux__
TEST(SocketNoExceptions, FormattingBackendErrorsReturnErrno)
{
  Defer reset([] { fail_ntop = false; });
  for (auto host : {"192.0.2.1", "2001:db8::1"}) {
    auto addr = numeric_addr(host, 80);
    Str text;
    fail_ntop = true;
    EXPECT_EQ(try_show_ipaddr_to(&text, addr), EIO);
    EXPECT_FALSE(fail_ntop);
    HostPort hp;
    fail_ntop = true;
    EXPECT_EQ(hp.try_assign(addr), EIO);
    EXPECT_FALSE(fail_ntop);
    fail_ntop = true;
    EXPECT_EQ(try_show_addr_to(&text, addr), EIO);
    EXPECT_FALSE(fail_ntop);
    ASSERT_EQ(try_show_ipaddr_to(&text, addr), 0);
    EXPECT_EQ(std::string_view(text), host);
  }
}
#endif
