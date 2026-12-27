#include <atomic>
#include <cerrno>
#include <concepts>
#include <cstdarg>
#include <cstdint>
#include <optional>
#include <ranges>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <gtest/gtest.h>

#include "tests/xdrtest.hh"
#include "x23/fileio.h"
#include "x23/srpc.h"

using namespace x23;

#ifdef __cpp_exceptions
#error This test requires exceptions to be disabled.
#endif

static_assert(!std::constructible_from<SRpcStream<>, UniqueFd>);

namespace {

struct ZeroData {
  size_t words;
};

void
xdr_serialize(auto &s, const ZeroData &data)
{
  s.put32(data.words * sizeof(uint32_t));
  s.put_elements(std::views::repeat(uint32_t{}, data.words));
}

} // namespace

template<> struct x23::serialize_equiv<Data, ZeroData> : std::true_type {};

namespace {

using EchoMeta = blank_rpc_v1::proc_meta<1>;

struct Server {
  using rpc_service = blank_rpc_v1;
  std::atomic<unsigned> calls{};
  size_t words = 1;

  void null() { ++calls; }
  ZeroData echo(Data)
  {
    ++calls;
    return {words};
  }
};

class SRpcNoExceptions : public ::testing::Test {
protected:
  UniqueFd listener_, client_, peer_;
  sockaddr_storage bound_{};

  void SetUp() override
  {
    auto address = HostPort("127.0.0.1", 0).to_addr();
    ASSERT_TRUE(address);
    auto listener = try_stcplisten(*address);
    ASSERT_TRUE(listener);
    listener_ = std::move(*listener);
    ASSERT_EQ(try_local_addr_to(&bound_, listener_), 0);
  }

  void connect_pair()
  {
    auto client = tcpconnect(bound_);
    ASSERT_TRUE(client);
    client_ = std::move(*client);
    peer_.reset(accept(listener_.get(), nullptr, nullptr));
    ASSERT_TRUE(peer_);
  }
};

#ifdef __linux__
std::atomic<int> fail_fd{-1}, fail_command{-1}, nodelay_error{};
#endif

} // namespace

#ifdef __linux__
extern "C" int __real_fcntl(int, int, ...);
extern "C" int __real_setsockopt(int, int, int, const void *, socklen_t);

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

extern "C" int
__wrap_setsockopt(int fd, int level, int option, const void *value,
                  socklen_t size)
{
  if (fd == fail_fd && level == IPPROTO_TCP && option == TCP_NODELAY)
    if (int error = nodelay_error.exchange(0)) {
      errno = error;
      return -1;
    }
  return __real_setsockopt(fd, level, option, value, size);
}
#endif

TEST_F(SRpcNoExceptions, InvalidDescriptorReturnsError)
{
  auto result = SRpcStream<>::try_make(UniqueFd{});
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), EBADF);
}

TEST_F(SRpcNoExceptions, MovingStatusDefersStartupUntilConfigurationCompletes)
{
  ASSERT_NO_FATAL_FAILURE(connect_pair());
  ASSERT_EQ(try_set_nonblock(client_), 0);
  ASSERT_EQ(fcntl(client_.get(), F_SETFD, FD_CLOEXEC), 0);
  int fd = client_.get();
  CpuMap map(Vec<int>(CpuSet::num_cpus(), 0));
  Server impl;
  RefPtr<SRpcStream<>> stream;
  std::optional<std::expected<SRpcStream<>::Configurator, Errno>> moved;
  {
    auto result = SRpcStream<>::try_make(std::move(client_));
    ASSERT_TRUE(result);
    result->set_affinity(&map.cpuset(0));
    moved.emplace(std::move(result));
  }
  ASSERT_TRUE(*moved);
  auto &config = **moved;
  ASSERT_NE(config.s_, nullptr);
  stream = *config.s_;
  EXPECT_EQ(config.cpus_, &map.cpuset(0));
  config->server(&impl);
  int flags = fcntl(fd, F_GETFL);
  ASSERT_GE(flags, 0);
  EXPECT_EQ(flags & O_NONBLOCK, 0);
  flags = fcntl(fd, F_GETFD);
  ASSERT_GE(flags, 0);
  EXPECT_NE(flags & FD_CLOEXEC, 0);
  int nodelay{};
  socklen_t size = sizeof(nodelay);
  ASSERT_EQ(getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, &size), 0);
  EXPECT_NE(nodelay, 0);

  auto call = call_msg<EchoMeta>();
  Buf request;
  ASSERT_TRUE(try_make_record_to(&request, call, Data{}));
  ASSERT_TRUE(fullwrite(peer_, request));
  moved.reset();
  Buf marker, reply;
  ASSERT_TRUE(fullread(peer_, &marker, 4));
  auto length = getbe<uint32_t>(marker.data());
  ASSERT_NE(length & 0x80000000U, 0U);
  ASSERT_TRUE(fullread(peer_, &reply, length & 0x7fffffffU));
  Data result;
  auto used = try_deserialize_from(&call, reply);
  ASSERT_TRUE(used);
  ASSERT_TRUE(try_deserialize(&result, BufView(reply).subspan(*used)));
  ASSERT_EQ(call.body.mtype(), msg_type::REPLY);
  ASSERT_EQ(call.body.rbody().stat(), reply_stat::MSG_ACCEPTED);
  EXPECT_EQ(call.body.rbody().areply().reply_data.stat(), accept_stat::SUCCESS);
  EXPECT_EQ(result, Data(4));
  EXPECT_EQ(impl.calls, 1U);
  stream->stop();
}

#ifdef __linux__
TEST_F(SRpcNoExceptions, SetupFailuresCloseTheOwnedDescriptor)
{
  Defer reset([] {
    fail_fd = fail_command = -1;
    nodelay_error = 0;
  });
  for (auto [fault, value] : {std::pair{&nodelay_error, EIO},
                              {&fail_command, F_GETFL},
                              {&fail_command, F_SETFL}}) {
    ASSERT_NO_FATAL_FAILURE(connect_pair());
    ASSERT_EQ(try_set_nonblock(client_), 0);
    fail_fd = client_.get();
    *fault = value;
    auto result = SRpcStream<>::try_make(std::move(client_));
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), EIO);
    ASSERT_EQ(fcntl(fail_fd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    char byte;
    EXPECT_EQ(recv(peer_.get(), &byte, 1, 0), 0);
  }
}
#endif

TEST_F(SRpcNoExceptions, CheckedCallsReturnValuesAndProtocolErrors)
{
  ASSERT_NO_FATAL_FAILURE(connect_pair());
  Server impl;
  RefPtr<SRpcStream<>> server, stream;
  {
    auto config = SRpcStream<>::try_make(std::move(peer_));
    ASSERT_TRUE(config);
    server = *config->s_;
    (*config)->server(&impl);
  }
  {
    auto config = SRpcStream<>::try_make(std::move(client_));
    ASSERT_TRUE(config);
    stream = *config->s_;
  }
  auto client = stream->try_client(blank_rpc_v1{});
  ASSERT_TRUE(client);
  EXPECT_TRUE(client->null());
  auto result = client->echo(Data{1, 2});
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, Data(4));

  rpc_msg rejection;
  auto invalid = stream->try_send_call<EchoMeta>(&rejection);
  ASSERT_FALSE(invalid);
  EXPECT_EQ(invalid.error(), XdrErrorCode::kRpcFailed);
  ASSERT_EQ(rejection.body.mtype(), msg_type::REPLY);
  ASSERT_EQ(rejection.body.rbody().stat(), reply_stat::MSG_ACCEPTED);
  EXPECT_EQ(rejection.body.rbody().areply().reply_data.stat(),
            accept_stat::GARBAGE_ARGS);
  EXPECT_EQ(impl.calls, 2U);
  auto oversized = stream->try_send_call<EchoMeta>(
      ZeroData{kMaxRecordPayloadSize / sizeof(uint32_t)});
  ASSERT_FALSE(oversized);
  EXPECT_EQ(oversized.error(), XdrErrorCode::kRecordTooLarge);
  EXPECT_TRUE(client->null());
  stream->stop();
  auto closed = client->null();
  ASSERT_FALSE(closed);
  EXPECT_EQ(closed.error(), XdrErrorCode::kConnectionClosed);
  server->stop();
}

TEST_F(SRpcNoExceptions, OversizedRepliesReturnSystemErrorAndRecover)
{
  Server server;
  SRpcDispatcher<blank_rpc_v1, Server *> dispatcher(&server, {});
  auto call = call_msg<EchoMeta>();
  Buf args;
  ASSERT_TRUE(try_serialize_to(&args, Data{}));
  server.words = kMaxRecordPayloadSize / sizeof(uint32_t);
  auto reply = dispatcher.serve(call, args);
  rpc_msg result;
  ASSERT_TRUE(try_deserialize(&result, BufView(reply).subspan(4)));
  ASSERT_EQ(result.body.mtype(), msg_type::REPLY);
  ASSERT_EQ(result.body.rbody().stat(), reply_stat::MSG_ACCEPTED);
  EXPECT_EQ(result.body.rbody().areply().reply_data.stat(),
            accept_stat::SYSTEM_ERR);
  server.words = 1;
  reply = dispatcher.serve(call, args);
  Data data;
  auto used = try_deserialize_from(&result, BufView(reply).subspan(4));
  ASSERT_TRUE(used);
  ASSERT_TRUE(try_deserialize(&data, BufView(reply).subspan(4 + *used)));
  EXPECT_EQ(result.body.rbody().areply().reply_data.stat(),
            accept_stat::SUCCESS);
  EXPECT_EQ(data, Data(4));
}

TEST_F(SRpcNoExceptions, ReplyErrorsPropagateWithEveryLogger)
{
  auto check = [&](auto logger) {
    using Logger = decltype(logger);
    for (auto error : {XdrErrorCode::kTruncated, XdrErrorCode::kRpcFailed,
                       XdrErrorCode::kConnectionClosed}) {
      ASSERT_NO_FATAL_FAILURE(connect_pair());
      RefPtr<SRpcStream<Logger>> stream;
      {
        auto config = SRpcStream<Logger>::try_make(std::move(client_), logger);
        ASSERT_TRUE(config);
        stream = *config->s_;
      }
      auto client = stream->try_client(blank_rpc_v1{});
      ASSERT_TRUE(client);
      std::jthread responder([&] {
        UniqueFd peer(std::move(peer_));
        Buf marker, request;
        ASSERT_TRUE(fullread(peer, &marker, 4));
        auto length = getbe<uint32_t>(marker.data());
        ASSERT_NE(length & 0x80000000U, 0U);
        ASSERT_TRUE(fullread(peer, &request, length & 0x7fffffffU));
        rpc_msg call;
        ASSERT_TRUE(try_deserialize_from(&call, request));
        if (error == XdrErrorCode::kConnectionClosed)
          return;
        msg_set_reply_stat(&call, error == XdrErrorCode::kRpcFailed
                                      ? accept_stat::SYSTEM_ERR
                                      : accept_stat::SUCCESS);
        Buf response;
        if (error == XdrErrorCode::kTruncated)
          ASSERT_TRUE(try_make_record_to(&response, call, uint32_t{8}));
        else
          ASSERT_TRUE(try_make_record_to(&response, call));
        ASSERT_TRUE(fullwrite(peer, response));
      });
      Defer stop([&] { stream->stop(); });
      auto result = client->echo(Data{});
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error(), error);
    }
  };
  check(RpcNoLogger{});
  check(RpcLogger("test", -1));
  check(RpcCsvLogger{});
}
