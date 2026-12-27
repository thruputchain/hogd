#include <atomic>
#include <cerrno>
#include <utility>

#include <sys/socket.h>

#include <gtest/gtest.h>

#include "debug.hh"
#include "hogd/base/rpc_client.h"
#include "x23/cleanup.h"
#include "x23/cpumap.h"
#include "x23/event.h"
#include "x23/sockio.h"
#include "x23/tests/death_test.h"
#include "x23/threadpool.h"
#include "x23/vec.h"

#ifdef __linux__
namespace hogd {
namespace {

class ConnectFault {
public:
  ConnectFault() = delete;
  static inline std::atomic_int error_{};
  static inline std::atomic_int calls_{};
};

class RpcClientSetup : public ::testing::Test {
protected:
  x23::ThreadPool pool_{2};
  x23::CoroPoll cp_{pool_};
  x23::CpuMap map_{x23::Vec<int>(x23::CpuSet::num_cpus(), 0)};
  x23::UniqueFd listener_;
  sockaddr_storage address_{};

  void SetUp() override
  {
    auto address = x23::HostPort("127.0.0.1", 0).to_addr();
    ASSERT_TRUE(address);
    auto listener = x23::try_stcplisten(*address);
    ASSERT_TRUE(listener);
    listener_ = *std::move(listener);
    ASSERT_EQ(x23::try_local_addr_to(&address_, listener_), 0);
    ConnectFault::calls_ = 0;
    ConnectFault::error_ = ECONNREFUSED;
  }

  void TearDown() override { ConnectFault::error_ = 0; }
};

} // namespace

// The linker requires these names for --wrap=connect.
// NOLINTBEGIN(bugprone-reserved-identifier,readability-identifier-naming)
extern "C" int __real_connect(int, const sockaddr *, socklen_t);
extern "C" int
__wrap_connect(int fd, const sockaddr *addr, socklen_t len)
{
  ++ConnectFault::calls_;
  if (int error = ConnectFault::error_.exchange(0)) {
    errno = error;
    return -1;
  }
  return __real_connect(fd, addr, len);
}
// NOLINTEND(bugprone-reserved-identifier,readability-identifier-naming)

TEST_F(RpcClientSetup, RpcMulticlientRetriesConnectionRefused)
{
  auto client =
      make_rpc_multiclient<Debug1>(address_, cp_, /*retry=*/true, map_);
  EXPECT_EQ(ConnectFault::calls_, 2);
}

TEST_F(RpcClientSetup, SrpcMulticlientRetriesConnectionRefused)
{
  auto client = make_srpc_multiclient<Debug1>(address_, /*retry=*/true, map_);
  EXPECT_EQ(ConnectFault::calls_, 2);
}

TEST_F(RpcClientSetup, SrpcClientRetriesConnectionRefused)
{
  auto client = make_srpc_client<Debug1>(address_, /*retry=*/true);
  EXPECT_EQ(ConnectFault::calls_, 2);
}

TEST_F(RpcClientSetup, RpcClientRetriesConnectionRefused)
{
  auto client = make_rpc_client<Debug1>(address_, cp_, /*retry=*/true)();
  ASSERT_TRUE(client);
  EXPECT_EQ(ConnectFault::calls_, 2);
}

TEST_F(RpcClientSetup, RpcClientReturnsConnectionErrorWithoutRetry)
{
  auto client = make_rpc_client<Debug1>(address_, cp_)();
  ASSERT_FALSE(client);
  EXPECT_EQ(client.error(), ECONNREFUSED);
  EXPECT_EQ(ConnectFault::calls_, 1);
}

TEST(RpcClientSetupDeathTest, SrpcMulticlientDoesNotRetryOtherErrors)
{
  auto address = x23::HostPort("127.0.0.1", 0).to_addr();
  ASSERT_TRUE(address);
  X23_EXPECT_DEATH(
      {
        x23::init_cpumaps();
        ConnectFault::error_ = EIO;
        make_srpc_multiclient<Debug1>(*address, /*retry=*/true);
      },
      "connect");
}

TEST(RpcClientSetupDeathTest, RpcMulticlientDoesNotRetryWhenDisabled)
{
  auto address = x23::HostPort("127.0.0.1", 0).to_addr();
  ASSERT_TRUE(address);
  X23_EXPECT_DEATH(
      {
        x23::ThreadPool pool(2);
        x23::CoroPoll cp(pool);
        ConnectFault::error_ = ECONNREFUSED;
        make_rpc_multiclient<Debug1>(*address, cp);
      },
      "connect");
}

} // namespace hogd
#endif
