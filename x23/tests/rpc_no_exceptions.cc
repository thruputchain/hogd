#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <ranges>
#include <type_traits>
#include <utility>

#include <sys/socket.h>

#include <gtest/gtest.h>

#include "tests/xdrtest.hh"
#include "x23/fileio.h"
#include "x23/rpc.h"

using namespace x23;

#ifdef __cpp_exceptions
#error This test requires exceptions to be disabled.
#endif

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

using NullMeta = blank_rpc_v1::proc_meta<0>;
using EchoMeta = blank_rpc_v1::proc_meta<1>;

struct SyncServer {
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

struct ReadyServer : SyncServer {
  MaybeAsync<void> null()
  {
    SyncServer::null();
    return {};
  }
  MaybeAsync<ZeroData> echo(Data data)
  {
    return SyncServer::echo(std::move(data));
  }
};

struct SuspendedServer : SyncServer {
  Awaitable<void> gate_;
  CoroCB<void> resume_;

  Async<void> null()
  {
    resume_ = CoroCB{gate_};
    co_await gate_;
    SyncServer::null();
  }
  Async<ZeroData> echo(Data data)
  {
    resume_ = CoroCB{gate_};
    co_await gate_;
    co_return SyncServer::echo(std::move(data));
  }
};

class RpcNoExceptions : public ::testing::Test {
protected:
  std::unique_ptr<ThreadPool> pool_;
  std::unique_ptr<CoroPoll> cp_;

  void SetUp() override
  {
    auto pool = ThreadPool::try_make(8);
    ASSERT_TRUE(pool);
    pool_ = *std::move(pool);
    auto cp = CoroPoll::try_make(*pool_);
    ASSERT_TRUE(cp);
    cp_ = *std::move(cp);
  }

  static void check_reply(const Buf &record, uint32_t xid, accept_stat status,
                          const auto &...values)
  {
    ASSERT_GE(record.size(), 4UZ);
    EXPECT_EQ(getbe<uint32_t>(record.data()),
              0x80000000U | uint32_t(record.size() - 4));
    rpc_msg msg;
    auto size = try_deserialize_from(&msg, BufView(record).subspan(4));
    ASSERT_TRUE(size);
    EXPECT_EQ(msg.xid, xid);
    ASSERT_EQ(msg.body.mtype(), msg_type::REPLY);
    ASSERT_EQ(msg.body.rbody().stat(), reply_stat::MSG_ACCEPTED);
    EXPECT_EQ(msg.body.rbody().areply().reply_data.stat(), status);
    Buf expected;
    ASSERT_TRUE(try_serialize_to(&expected, values...));
    EXPECT_TRUE(
        std::ranges::equal(BufView(record).subspan(4 + *size), expected));
  }

  static void check_dispatch(auto &server)
  {
    using Server = std::remove_reference_t<decltype(server)>;
    RpcDispatcher<blank_rpc_v1, Server *> dispatcher(&server, {});
    auto call = call_msg<EchoMeta>();
    call.xid = 123;
    Buf args;
    ASSERT_TRUE(try_serialize_to(&args, Data{}));
    auto serve = [&](BufView bytes) {
      auto pending = dispatcher.serve(call, bytes);
      if constexpr (requires { server.resume_; })
        if (!pending.await_ready())
          server.resume_();
      return pending();
    };
    check_reply(serve(args), call.xid, accept_stat::SUCCESS, Data(4));
    EXPECT_EQ(server.calls, 1U);
    check_reply(serve({}), call.xid, accept_stat::GARBAGE_ARGS);
    EXPECT_EQ(server.calls, 1U);
    server.words = kMaxRecordPayloadSize / sizeof(uint32_t);
    check_reply(serve(args), call.xid, accept_stat::SYSTEM_ERR);
    EXPECT_EQ(server.calls, 2U);
    server.words = 1;
    check_reply(serve(args), call.xid, accept_stat::SUCCESS, Data(4));
    EXPECT_EQ(server.calls, 3U);
    call.body.cbody().proc = NullMeta::proc;
    check_reply(serve({}), call.xid, accept_stat::SUCCESS);
    EXPECT_EQ(server.calls, 4U);
    call.body.cbody().proc = 1000;
    check_reply(serve({}), call.xid, accept_stat::PROC_UNAVAIL);
    EXPECT_EQ(server.calls, 4U);
  }
};

} // namespace

TEST_F(RpcNoExceptions, SyncReadyAndSuspendedDispatch)
{
  SyncServer sync;
  check_dispatch(sync);
  ReadyServer ready;
  check_dispatch(ready);
  SuspendedServer suspended;
  check_dispatch(suspended);
}

TEST_F(RpcNoExceptions, CheckedClientsCompleteRequestsAndReturnRejections)
{
  SyncServer impl;
  int fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  UniqueFd client_fd(fds[0]), server_fd(fds[1]);
  auto stream = RpcStream<>::try_make(*cp_, std::move(client_fd));
  ASSERT_TRUE(stream);
  auto server = RpcStream<>::try_make(*cp_, std::move(server_fd));
  ASSERT_TRUE(server);
  Defer stop([&] {
    (*stream)->fail();
    (*server)->fail();
  });
  (*server)->server(&impl);
  (*server)->go();
  auto client_status = (*stream)->try_client(blank_rpc_v1{});
  ASSERT_TRUE(client_status);
  auto client = *std::move(client_status);
  auto copy = client;
  EXPECT_TRUE(copy.null()());
  auto value = copy.echo(Data{1, 2})();
  ASSERT_TRUE(value);
  EXPECT_EQ(*value, Data(4));

  rpc_msg rejection;
  auto invalid = (*stream)->try_send_call<EchoMeta>(&rejection)();
  ASSERT_FALSE(invalid);
  EXPECT_EQ(invalid.error(), XdrErrorCode::kRpcFailed);
  ASSERT_EQ(rejection.body.mtype(), msg_type::REPLY);
  ASSERT_EQ(rejection.body.rbody().stat(), reply_stat::MSG_ACCEPTED);
  EXPECT_EQ(rejection.body.rbody().areply().reply_data.stat(),
            accept_stat::GARBAGE_ARGS);
  EXPECT_EQ(impl.calls, 2U);
  EXPECT_TRUE(copy.null()());

  auto oversized = (*stream)->try_send_call<EchoMeta>(
      ZeroData{kMaxRecordPayloadSize / sizeof(uint32_t)})();
  ASSERT_FALSE(oversized);
  EXPECT_EQ(oversized.error(), XdrErrorCode::kRecordTooLarge);
  (*stream)->fail();
  auto closed = copy.null()();
  ASSERT_FALSE(closed);
  EXPECT_EQ(closed.error(), XdrErrorCode::kConnectionClosed);
}

TEST_F(RpcNoExceptions, ReplyErrorsPropagateWithEveryLogger)
{
  auto check = [&](auto logger) {
    using Logger = decltype(logger);
    for (auto error : {XdrErrorCode::kTruncated, XdrErrorCode::kRpcFailed,
                       XdrErrorCode::kConnectionClosed}) {
      int fds[2];
      ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
      UniqueFd client_fd(fds[0]), peer(fds[1]);
      auto stream =
          RpcStream<Logger>::try_make(*cp_, std::move(client_fd), logger);
      ASSERT_TRUE(stream);
      Defer stop([&] { (*stream)->fail(); });
      auto client = (*stream)->try_client(blank_rpc_v1{});
      ASSERT_TRUE(client);
      auto pending = client->echo(Data{});
      Defer drain([&] {
        (*stream)->fail();
        (void)pending();
      });
      Buf marker, request;
      ASSERT_TRUE(fullread(peer, &marker, 4));
      auto length = getbe<uint32_t>(marker.data());
      ASSERT_NE(length & 0x80000000U, 0U);
      ASSERT_TRUE(fullread(peer, &request, length & 0x7fffffffU));
      rpc_msg call;
      ASSERT_TRUE(try_deserialize_from(&call, request));
      if (error == XdrErrorCode::kConnectionClosed)
        peer.reset();
      else {
        msg_set_reply_stat(&call, error == XdrErrorCode::kRpcFailed
                                      ? accept_stat::SYSTEM_ERR
                                      : accept_stat::SUCCESS);
        Buf response;
        if (error == XdrErrorCode::kTruncated)
          ASSERT_TRUE(try_make_record_to(&response, call, uint32_t{8}));
        else
          ASSERT_TRUE(try_make_record_to(&response, call));
        ASSERT_TRUE(fullwrite(peer, response));
      }
      auto result = pending();
      drain.release();
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error(), error);
    }
  };
  check(RpcNoLogger{});
  check(RpcLogger("test", -1));
  check(RpcCsvLogger{});
}
