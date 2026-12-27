#include <cerrno>
#include <concepts>
#include <cstdlib>
#include <cstring>
#include <format>
#include <string>
#include <string_view>
#include <utility>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include "tests/xdrtest.hh"
#include "x23/fileio.h"
#include "x23/rpc_common.h"

using namespace x23;

#ifdef __cpp_exceptions
#error This test requires exceptions to be disabled.
#endif

static_assert(!std::constructible_from<RpcCsvLogger, int, int>);

namespace {

class RpcLogNoExceptions : public ::testing::Test {
protected:
  UniqueFd log_, client_, server_;
  Str remote_, local_;

  void SetUp() override
  {
    char name[] = "rpc-log-XXXXXX";
    log_.reset(mkstemp(name));
    ASSERT_TRUE(log_);
    ASSERT_EQ(unlink(name), 0);
    sockaddr_storage addr{};
    sockaddr_in bindaddr{};
    bindaddr.sin_family = AF_INET;
    bindaddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    memcpy(&addr, &bindaddr, sizeof(bindaddr));
    auto listener = try_stcplisten(addr);
    ASSERT_TRUE(listener);
    ASSERT_EQ(try_local_addr_to(&addr, *listener), 0);
    auto connected = tcpconnect(addr);
    ASSERT_TRUE(connected);
    client_ = std::move(*connected);
    server_.reset(accept(listener->get(), nullptr, nullptr));
    ASSERT_TRUE(server_);
    ASSERT_EQ(try_remote_addr_to(&addr, client_), 0);
    ASSERT_EQ(try_show_addr_to(&remote_, addr), 0);
    ASSERT_EQ(try_local_addr_to(&addr, client_), 0);
    ASSERT_EQ(try_show_addr_to(&local_, addr), 0);
  }

  std::string contents()
  {
    EXPECT_EQ(lseek(log_.get(), 0, SEEK_SET), 0);
    std::string ret;
    EXPECT_TRUE(readall(log_, &ret));
    return ret;
  }
};

#ifdef __linux__
bool fail_remote = false, fail_local = false, fail_hostname = false;
int fail_ntop = 0;
#endif

} // namespace

#ifdef __linux__
extern "C" int __real_getpeername(int, sockaddr *, socklen_t *);
extern "C" int
__wrap_getpeername(int fd, sockaddr *addr, socklen_t *len)
{
  if (std::exchange(fail_remote, false)) {
    errno = EIO;
    return -1;
  }
  return __real_getpeername(fd, addr, len);
}

extern "C" int __real_getsockname(int, sockaddr *, socklen_t *);
extern "C" int
__wrap_getsockname(int fd, sockaddr *addr, socklen_t *len)
{
  if (std::exchange(fail_local, false)) {
    errno = EIO;
    return -1;
  }
  return __real_getsockname(fd, addr, len);
}

extern "C" const char *__real_inet_ntop(int, const void *, char *, socklen_t);
extern "C" const char *
__wrap_inet_ntop(int family, const void *src, char *dst, socklen_t len)
{
  if (fail_ntop && --fail_ntop == 0) {
    errno = EIO;
    return nullptr;
  }
  return __real_inet_ntop(family, src, dst, len);
}

extern "C" int __real_gethostname(char *, size_t);
extern "C" int
__wrap_gethostname(char *name, size_t len)
{
  if (fail_hostname) {
    errno = EIO;
    return -1;
  }
  return __real_gethostname(name, len);
}
#endif

TEST_F(RpcLogNoExceptions, LogsBothEndpoints)
{
  RpcLogger text(client_.get(), log_.get());
  EXPECT_EQ(text.peername_, std::format("{} (fd {})", remote_, client_.get()));
  EXPECT_TRUE(contents().contains(std::format("local address {}", local_)));
  RpcCsvLogger csv;
  ASSERT_EQ(csv.try_assign(client_.get(), log_.get()), 0);
  ASSERT_TRUE(csv.active());
  auto remote_pos = csv.srcdest_.find(std::string_view(remote_));
  auto local_pos = csv.srcdest_.find(std::string_view(local_));
  ASSERT_NE(remote_pos, std::string::npos);
  ASSERT_NE(local_pos, std::string::npos);
  EXPECT_LT(remote_pos, local_pos);
  csv.log_client<blank_rpc_v1::proc_meta<0>>(
      call_msg<blank_rpc_v1::proc_meta<0>>());
  EXPECT_TRUE(contents().contains("blank_rpc_v1::null\n"));
}

TEST_F(RpcLogNoExceptions, FailedReassignmentDisablesCsvUntilReconfigured)
{
  RpcCsvLogger csv;
  ASSERT_EQ(csv.try_assign(client_.get(), log_.get()), 0);
  EXPECT_EQ(csv.try_assign(-1, log_.get()), EBADF);
  EXPECT_FALSE(csv.active());
  csv.log_client_fail(1, "failed");
  EXPECT_TRUE(contents().empty());
  UniqueFd unconnected(socket(AF_INET, SOCK_STREAM, 0));
  ASSERT_TRUE(unconnected);
  EXPECT_EQ(csv.try_assign(unconnected.get(), log_.get()), ENOTCONN);
  EXPECT_FALSE(csv.active());
  ASSERT_EQ(csv.try_assign(client_.get(), log_.get()), 0);
  csv.log_client_fail(2, "usable");
  EXPECT_TRUE(contents().contains(",CLIENT,REPLY,2,"));
  ASSERT_EQ(csv.try_assign(-1, -1), 0);
  EXPECT_FALSE(csv.active());
  EXPECT_TRUE(csv.srcdest_.empty());
}

TEST_F(RpcLogNoExceptions, TextLookupFailureKeepsLoggerUsable)
{
  RpcLogger logger(-1, log_.get());
  EXPECT_TRUE(logger.peername_.contains("peer lookup failed"));
  logger.log_message("usable");
  EXPECT_TRUE(contents().contains("usable\n"));
}

TEST_F(RpcLogNoExceptions, UnixEndpointsFormatTextAndRejectCsv)
{
  int fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  UniqueFd first(fds[0]), second(fds[1]);
  RpcLogger logger(first.get(), log_.get());
  EXPECT_EQ(logger.peername_, std::format("AF_UNIX (fd {})", first.get()));
  EXPECT_TRUE(contents().contains("local address AF_UNIX\n"));
  RpcCsvLogger csv;
  EXPECT_EQ(csv.try_assign(first.get(), log_.get()), EINVAL);
  EXPECT_FALSE(csv.active());
}

#ifdef __linux__
TEST_F(RpcLogNoExceptions, AddressBackendFailuresReturnErrorsOrTextFallback)
{
  Defer reset([] {
    fail_remote = fail_local = false;
    fail_ntop = 0;
  });
  for (int stage = 0; stage < 4; ++stage) {
    SCOPED_TRACE(stage);
    auto inject = [stage] {
      fail_remote = stage == 0;
      fail_local = stage == 1;
      fail_ntop = stage >= 2 ? stage - 1 : 0;
    };
    inject();
    RpcCsvLogger csv;
    EXPECT_EQ(csv.try_assign(client_.get(), log_.get()), EIO);
    EXPECT_FALSE(csv.active());
    inject();
    RpcLogger text(client_.get(), log_.get());
    EXPECT_TRUE(text.peername_.contains("peer lookup failed"));
  }
}

TEST_F(RpcLogNoExceptions, MissingHostnameFallsBackToNumericAddresses)
{
  Defer reset([] { fail_hostname = false; });
  fail_hostname = true;
  RpcCsvLogger csv;
  ASSERT_EQ(csv.try_assign(client_.get(), log_.get()), 0);
  EXPECT_EQ(csv.srcdest_, std::format(",{},{},", remote_, local_));
}
#endif
