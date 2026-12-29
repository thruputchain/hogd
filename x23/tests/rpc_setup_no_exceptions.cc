#include <cerrno>
#include <concepts>
#include <cstdarg>
#include <cstdint>
#include <memory>
#include <utility>

#include <fcntl.h>
#include <sys/socket.h>

#include <gtest/gtest.h>

#include "death_test.h"
#include "tests/xdrtest.hh"
#include "x23/fileio.h"
#include "x23/rpc.h"

using namespace x23;

#ifdef __cpp_exceptions
#error This test requires exceptions to be disabled.
#endif

static_assert(std::constructible_from<ThreadPool, size_t>);
static_assert(std::constructible_from<CoroPoll, ThreadPool &>);
static_assert(
    !std::constructible_from<RpcStream<>, CoroPoll &, UniqueFd, RpcNoLogger>);

namespace {

class RpcSetupNoExceptions : public ::testing::Test {
protected:
  std::unique_ptr<ThreadPool> pool_;
  std::unique_ptr<CoroPoll> cp_;
  UniqueFd client_, peer_;

  void SetUp() override
  {
    auto pool = ThreadPool::try_make(8);
    ASSERT_TRUE(pool);
    pool_ = *std::move(pool);
    auto cp = CoroPoll::try_make(*pool_);
    ASSERT_TRUE(cp);
    cp_ = *std::move(cp);
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    client_.reset(fds[0]);
    peer_.reset(fds[1]);
  }
};

#ifdef __linux__
int fail_fd = -1, fail_command = -1;
#endif

} // namespace

#ifdef __linux__
extern "C" int __real_fcntl(int, int, ...);
extern "C" int
__wrap_fcntl(int fd, int command, ...)
{
  if (fd == fail_fd && command == fail_command) {
    fail_command = -1;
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

TEST(SetupNoExceptions, ConstructorsStartAndStop)
{
  ThreadPool pool(2);
  CoroPoll cp(pool);
  auto listener = stcplisten(0);
  HostPort addr(local_addr(listener));
  EXPECT_FALSE(addr.port.empty());
}

TEST(SetupNoExceptions, RaisePanicsWithErrorContext)
{
  X23_EXPECT_DEATH(Errno{EINVAL}.raise(), "Invalid argument");
  X23_EXPECT_DEATH(Errno{EINVAL}.raise("setup {}", 7), "setup 7");
  X23_EXPECT_DEATH(set_nonblock(BorrowedFd{-1}), "set_nonblock");
}

TEST_F(RpcSetupNoExceptions, InvalidDescriptorReturnsError)
{
  auto result = RpcStream<>::try_make(*cp_, UniqueFd{});
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), EBADF);
}

TEST_F(RpcSetupNoExceptions, ConfiguratorStartsReaderWhenItsOwnerIsDestroyed)
{
  int fd = client_.get();
  ASSERT_EQ(fcntl(fd, F_SETFD, FD_CLOEXEC), 0);
  RefPtr<RpcStream<>> stream{nullptr};
  {
    auto result = RpcStream<>::try_make(*cp_, std::move(client_));
    ASSERT_TRUE(result);
    stream = RefPtr{**result};
    EXPECT_EQ(stream->get_fd(), fd);
    EXPECT_FALSE(stream->reader_running_);
    int flags = fcntl(fd, F_GETFL);
    ASSERT_GE(flags, 0);
    EXPECT_NE(flags & O_NONBLOCK, 0);
    flags = fcntl(fd, F_GETFD);
    ASSERT_GE(flags, 0);
    EXPECT_NE(flags & FD_CLOEXEC, 0);
    {
      auto moved = std::move(result);
      EXPECT_FALSE(stream->reader_running_);
    }
    EXPECT_TRUE(stream->reader_running_);
  }

  auto msg = call_msg<blank_rpc_v1::proc_meta<0>>();
  Buf request;
  ASSERT_TRUE(try_make_record_to(&request, msg));
  ASSERT_TRUE(fullwrite(peer_, request));
  Buf marker, reply;
  ASSERT_TRUE(fullread(peer_, &marker, 4));
  auto length = getbe<uint32_t>(marker.data());
  ASSERT_NE(length & 0x80000000U, 0U);
  ASSERT_TRUE(fullread(peer_, &reply, length & 0x7fffffffU));
  ASSERT_TRUE(try_deserialize(&msg, reply));
  ASSERT_EQ(msg.body.mtype(), msg_type::REPLY);
  ASSERT_EQ(msg.body.rbody().stat(), reply_stat::MSG_ACCEPTED);
  EXPECT_EQ(msg.body.rbody().areply().reply_data.stat(),
            accept_stat::PROG_UNAVAIL);
  stream->fail();
}

#ifdef __linux__
TEST_F(RpcSetupNoExceptions, SocketSetupFailuresCloseTheOwnedDescriptor)
{
  Defer reset([] { fail_fd = fail_command = -1; });
  for (int command : {F_GETFL, F_SETFL}) {
    SCOPED_TRACE(command);
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    UniqueFd peer(fds[1]);
    fail_fd = fds[0];
    fail_command = command;
    auto result = RpcStream<>::try_make(*cp_, UniqueFd{fds[0]});
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), EIO);
    EXPECT_EQ(fcntl(fds[0], F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    char byte;
    EXPECT_EQ(recv(peer.get(), &byte, 1, MSG_DONTWAIT), 0);
  }
}
#endif
