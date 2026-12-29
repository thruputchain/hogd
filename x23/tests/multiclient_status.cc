#include <algorithm>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <cstdarg>
#include <expected>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include "tests/xdrtest.hh"
#include "x23/rpc.h"
#include "x23/srpc.h"

using namespace x23;
using namespace std::chrono;

struct DataView {
  const Data &data;
  friend void xdr_serialize(auto &serializer, const DataView &view)
  {
    serializer(BufView(view.data));
  }
};

template<> struct x23::serialize_equiv<Data, DataView> : std::true_type {};

namespace {

enum class Fault { kNone, kConnect, kNoDelay, kLogger, kStream };
#ifdef __linux__
thread_local bool capture;
thread_local Fault fault;
thread_local std::vector<int> created;

struct FaultInjection {
  FaultInjection() = delete;
  static bool target(int fd, Fault kind)
  {
    return capture && fault == kind && created.size() == 2 &&
           created.back() == fd;
  }
};
#endif

struct EchoServer {
  using rpc_service = blank_rpc_v1;
  void null() {}
  Data echo(Data value) { return value; }
};

template<typename L, bool Sync> struct Mode {
  using Logger = L;
  static constexpr bool kSync = Sync;
};

template<typename M> class MulticlientStatus : public ::testing::Test {
protected:
  using Logger = M::Logger;
  std::unique_ptr<ThreadPool> pool_;
  std::unique_ptr<CoroPoll> cp_;
  std::unique_ptr<CpuMap> map_;
  UniqueFd listener_, log_;
  BorrowedFd lfd_{-1};
  sockaddr_storage address_{};
  DestroyInhibit stopped_;
  EchoServer impl_;
  std::vector<RefPtr<detail::RpcStreamImpl>> servers_;
  size_t saved_limit_ = default_max_message_size;

  void SetUp() override
  {
    auto pool = ThreadPool::try_make(8);
    ASSERT_TRUE(pool);
    pool_ = *std::move(pool);
    auto cp = CoroPoll::try_make(*pool_);
    ASSERT_TRUE(cp);
    cp_ = *std::move(cp);
#if HAVE_SCHED_SETAFFINITY
    Vec<int> buckets(CpuSet::num_cpus(), 2);
    unsigned found = 0;
    for (unsigned cpu = 0; cpu < buckets.size(); ++cpu)
      if (allowed_cpus->isset(cpu))
        buckets[cpu] = found++ == 1 ? 1 : 0;
#else
    Vec<int> buckets{0};
#endif
    map_ = std::make_unique<CpuMap>(std::move(buckets));
    auto addr = HostPort("127.0.0.1", 0).to_addr();
    ASSERT_TRUE(addr);
    auto listener = try_tcplisten(*addr, 16);
    ASSERT_TRUE(listener);
    listener_ = *std::move(listener);
    ASSERT_FALSE(try_local_addr_to(&address_, listener_));
    log_.reset(open("/dev/null", O_WRONLY | O_CLOEXEC));
    ASSERT_TRUE(log_);
#ifdef __linux__
    capture = false;
    fault = Fault::kNone;
    created.clear();
#endif
  }

  void TearDown() override
  {
#ifdef __linux__
    capture = false;
    fault = Fault::kNone;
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
    default_max_message_size = saved_limit_;
  }

  void serve()
  {
    lfd_ = listener_;
    start_listening(*cp_, listener_,
                    [this, keep = RefPtr(stopped_)](auto config) {
                      servers_.emplace_back(*config);
                      config->server(&impl_);
                    });
  }

  auto make()
  {
    if constexpr (M::kSync)
      return SRpcMulticlient<Logger>::try_make(address_, *map_, log_.get());
    else
      return RpcMulticlient<Logger>::try_make(*cp_, address_, *map_,
                                              log_.get());
  }

#ifdef __cpp_exceptions
  auto throwing_make()
  {
    if constexpr (M::kSync)
      return SRpcMulticlient<Logger>::make(address_, *map_, log_.get());
    else
      return RpcMulticlient<Logger>::make(*cp_, address_, *map_, log_.get());
  }
#endif

  void roundtrip(auto &client)
  {
    auto reply = [&] {
      if constexpr (M::kSync)
        return client.echo(Data{1, 2, 3});
      else
        return client.echo(Data{1, 2, 3})();
    }();
    ASSERT_TRUE(reply);
    EXPECT_EQ(*reply, (Data{1, 2, 3}));
    if constexpr (M::kSync)
      EXPECT_TRUE(client.null());
    else
      EXPECT_TRUE(client.null()());
  }

  void verify(auto &multi)
  {
    unsigned count = 0;
    for (auto &stream : *multi) {
      auto client = stream->try_client(blank_rpc_v1{});
      ASSERT_TRUE(client);
      roundtrip(*client);
      ++count;
    }
    unsigned expected = 0;
    for (unsigned i = 0; i < map_->nbuckets(); ++i)
      expected += map_->cpuset(i).valid();
    EXPECT_EQ(count, expected);
    auto client = multi->try_client(blank_rpc_v1{});
    roundtrip(client);
  }

#ifdef __linux__
  void wait_closed(const std::vector<int> &fds)
  {
    for (int fd : fds) {
      auto deadline = steady_clock::now() + seconds(5);
      int flags;
      while ((flags = fcntl(fd, F_GETFD)) >= 0 &&
             steady_clock::now() < deadline)
        std::this_thread::yield();
      EXPECT_EQ(flags, -1);
      EXPECT_EQ(errno, EBADF);
    }
  }

  void failure(Fault kind)
  {
    if (map_->nbuckets() < 2 || !map_->cpuset(1).valid())
      GTEST_SKIP() << "Partial setup needs two available CPU buckets";
    capture = true;
    fault = kind;
    auto failed = make();
    capture = false;
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error(), EIO);
    ASSERT_EQ(created.size(), 2UZ);
    wait_closed(created);
    created.clear();
    fault = Fault::kNone;
    capture = true;
    auto retry = make();
    capture = false;
    ASSERT_TRUE(retry);
    ASSERT_EQ(created.size(), 2UZ);
    retry->reset();
    wait_closed(created);
  }
#endif
};

using Modes = ::testing::Types<
    Mode<RpcNoLogger, /*sync=*/false>, Mode<RpcLogger, /*sync=*/false>,
    Mode<RpcCsvLogger, /*sync=*/false>, Mode<RpcNoLogger, /*sync=*/true>,
    Mode<RpcLogger, /*sync=*/true>, Mode<RpcCsvLogger, /*sync=*/true>>;
TYPED_TEST_SUITE(MulticlientStatus, Modes);

} // namespace

#ifdef __linux__
extern "C" {
int __real_socket(int, int, int);
int __real_connect(int, const sockaddr *, socklen_t);
int __real_setsockopt(int, int, int, const void *, socklen_t);
int __real_getpeername(int, sockaddr *, socklen_t *);
int __real_fcntl(int, int, ...);

int
__wrap_socket(int family, int type, int protocol)
{
  int fd = __real_socket(family, type, protocol);
  if (capture && fd >= 0)
    created.push_back(fd);
  return fd;
}

int
__wrap_connect(int fd, const sockaddr *address, socklen_t size)
{
  if (FaultInjection::target(fd, Fault::kConnect)) {
    errno = EIO;
    return -1;
  }
  return __real_connect(fd, address, size);
}

int
__wrap_setsockopt(int fd, int level, int option, const void *value,
                  socklen_t size)
{
  if (level == IPPROTO_TCP && option == TCP_NODELAY &&
      FaultInjection::target(fd, Fault::kNoDelay)) {
    errno = EIO;
    return -1;
  }
  return __real_setsockopt(fd, level, option, value, size);
}

int
__wrap_getpeername(int fd, sockaddr *address, socklen_t *size)
{
  if (FaultInjection::target(fd, Fault::kLogger)) {
    errno = EIO;
    return -1;
  }
  return __real_getpeername(fd, address, size);
}

int
__wrap_fcntl(int fd, int command, ...)
{
  if (command == F_GETFL && FaultInjection::target(fd, Fault::kStream)) {
    errno = EIO;
    return -1;
  }
  if (command == F_GETFL || command == F_GETFD)
    return __real_fcntl(fd, command);
  if (command == F_SETFL || command == F_SETFD) {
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
}
#endif

TYPED_TEST(MulticlientStatus, CheckedFactoryServesEveryCpuBucket)
{
  this->serve();
  auto result = this->make();
  ASSERT_TRUE(result);
  this->verify(*result);
}

TYPED_TEST(MulticlientStatus, SerializesCustomArgumentViews)
{
  this->serve();
  auto result = this->make();
  ASSERT_TRUE(result);
  Data payload{1, 2, 3};
  DataView view{payload};
  auto client = (*result)->try_client(blank_rpc_v1{});
  auto reply = [&] {
    if constexpr (TypeParam::kSync)
      return client.echo(view);
    else
      return client.echo(view)();
  }();
  ASSERT_TRUE(reply);
  EXPECT_EQ(*reply, payload);
  auto throwing_client = (*result)->client(blank_rpc_v1{});
  auto value = [&] {
    if constexpr (TypeParam::kSync)
      return throwing_client.echo(view);
    else
      return throwing_client.echo(view)();
  }();
  EXPECT_EQ(value, payload);
  if constexpr (TypeParam::kSync)
    throwing_client.null();
  else
    throwing_client.null()();
}

TYPED_TEST(MulticlientStatus, InvalidMessageLimitFailsBeforeConnecting)
{
  default_max_message_size = kMaxRecordPayloadSize + 1;
#ifdef __linux__
  capture = true;
#endif
  auto result = this->make();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), EINVAL);
#ifdef __linux__
  EXPECT_TRUE(created.empty());
#endif
#ifdef __cpp_exceptions
  EXPECT_THROW(this->throwing_make(), std::system_error);
#endif
}

#ifdef __linux__
TYPED_TEST(MulticlientStatus, ConnectionFailureClosesEarlierConnections)
{
  this->failure(Fault::kConnect);
}
TYPED_TEST(MulticlientStatus, SocketOptionFailureClosesEarlierConnections)
{
  if constexpr (TypeParam::kSync)
    this->failure(Fault::kNoDelay);
  else
    GTEST_SKIP() << "TCP_NODELAY is configured by SRPC stream setup";
}
TYPED_TEST(MulticlientStatus, StreamSetupFailureClosesEarlierConnections)
{
  this->failure(Fault::kStream);
}
TYPED_TEST(MulticlientStatus, CsvSetupFailureClosesEarlierConnections)
{
  if constexpr (std::same_as<typename TypeParam::Logger, RpcCsvLogger>)
    this->failure(Fault::kLogger);
  else
    GTEST_SKIP() << "Only CSV logger initialization returns an error";
}
#endif

#ifdef __cpp_exceptions
TYPED_TEST(MulticlientStatus, ThrowingFactoryServesEveryCpuBucket)
{
  this->serve();
  auto multi = this->throwing_make();
  this->verify(multi);
}
#endif

TYPED_TEST(MulticlientStatus, ConnectionRefusedIsReturned)
{
  this->listener_.reset();
  auto result = this->make();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), ECONNREFUSED);
#ifdef __cpp_exceptions
  EXPECT_THROW(this->throwing_make(), std::system_error);
#endif
}

TYPED_TEST(MulticlientStatus, MessageLimitIsAppliedToCalls)
{
  default_max_message_size = 128;
  this->serve();
  auto result = this->make();
  ASSERT_TRUE(result);
  auto client = (*result)->try_client(blank_rpc_v1{});
  Data payload;
  payload.resize(256);
  auto reply = [&] {
    if constexpr (TypeParam::kSync)
      return client.echo(payload);
    else
      return client.echo(payload)();
  }();
  ASSERT_FALSE(reply);
  EXPECT_EQ(reply.error(), XdrErrorCode::kMessageTooLarge);
  this->roundtrip(client);
}

TEST(PerCpuSetStatus, FailureStopsPopulationAndPreservesOwnership)
{
  struct Entry {
    int &alive;
    explicit Entry(int &n) : alive(n) { ++alive; }
    ~Entry() { --alive; }
  };
  CpuMap map(Vec<int>{0, 1, 2});
  int alive = 0;
  unsigned calls = 0;
  {
    PerCpuSet<std::unique_ptr<Entry>> values(map);
    auto result = values.try_populate(
        [&](const CpuSet &) -> std::expected<std::unique_ptr<Entry>, Errno> {
          if (++calls == 2)
            return Errno{EIO};
          return std::make_unique<Entry>(alive);
        });
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), EIO);
    EXPECT_EQ(calls, 2U);
    EXPECT_EQ(alive, 1);
    ASSERT_TRUE(values.lookup(0));
    EXPECT_EQ(&values.lookup(0)->alive, &alive);
  }
  EXPECT_EQ(alive, 0);
  {
    PerCpuSet<std::unique_ptr<Entry>> values(map);
    auto result = values.try_populate(
        [&](const CpuSet &) -> std::expected<std::unique_ptr<Entry>, Errno> {
          return std::make_unique<Entry>(alive);
        });
    ASSERT_TRUE(result);
    EXPECT_EQ(alive, int(map.nbuckets()));
  }
  EXPECT_EQ(alive, 0);
}
