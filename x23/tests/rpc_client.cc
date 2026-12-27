#include <array>
#include <cerrno>
#include <cstdint>
#include <ranges>
#include <string_view>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/socket.h>

#include <gtest/gtest.h>

#include "tests/xdrtest.hh"
#include "x23/fileio.h"
#include "x23/rpc.h"
#include "x23/srpc.h"

using namespace x23;

TEST(RpcClient, StreamSetupPreservesSystemError)
{
  ThreadPool pool(8);
  CoroPoll cp(pool);
  for (auto create : {+[](CoroPoll &poll) {
                        auto stream = RpcStream<>::make(poll, UniqueFd{});
                      },
                      +[](CoroPoll &poll) {
                        RpcStream<> stream(poll, UniqueFd{}, RpcNoLogger{});
                      }}) {
    try {
      create(cp);
      FAIL() << "invalid descriptor accepted";
    } catch (const std::system_error &error) {
      EXPECT_EQ(error.code().value(), EBADF);
    }
  }
}

namespace {

struct OversizedArgs {};

void
xdr_serialize(auto &s, const OversizedArgs &)
{
  s.put_elements(std::views::repeat(uint32_t{}, kMaxRecordPayloadSize / 4));
}

rpc_msg
read_call(BorrowedFd peer)
{
  Buf marker, record;
  auto res = fullread(peer, &marker, 4);
  if (!res)
    res.error().raise("read record marker");
  auto length = getbe<uint32_t>(marker.data());
  EXPECT_NE(length & 0x80000000U, 0U);
  res = fullread(peer, &record, length & 0x7fffffffU);
  if (!res)
    res.error().raise("read call");
  rpc_msg msg;
  deserialize_from(&msg, record);
  EXPECT_EQ(msg.body.mtype(), msg_type::CALL);
  return msg;
}

} // namespace

TEST(RpcClient, RecordLengthFailureDoesNotWriteRequests)
{
  ThreadPool pool(8);
  CoroPoll cp(pool);
  using EchoMeta = blank_rpc_v1::proc_meta<1>;
  {
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    UniqueFd peer(fds[1]);
    auto stream = rpc_stream(cp, fds[0]);
    for (unsigned i = 0; i < 2; ++i)
      EXPECT_THROW(stream->send_call<EchoMeta>(OversizedArgs{})(),
                   XdrLengthError);
    char byte;
    EXPECT_EQ(recv(peer.get(), &byte, 1, MSG_DONTWAIT), -1);
    EXPECT_EQ(errno, EAGAIN);
    stream->fail();
  }
  {
    auto address = HostPort{"127.0.0.1", 0}.to_addr();
    ASSERT_TRUE(address);
    UniqueFd listener = stcplisten(*address);
    auto connection = tcpconnect(local_addr(listener));
    ASSERT_TRUE(connection);
    UniqueFd peer(accept(listener.get(), nullptr, nullptr));
    ASSERT_TRUE(peer);
    RefPtr stream(*new SRpcStream<>(std::move(*connection)));
    for (unsigned i = 0; i < 2; ++i)
      EXPECT_THROW(stream->send_call<EchoMeta>(OversizedArgs{}),
                   XdrLengthError);
    char byte;
    EXPECT_EQ(recv(peer.get(), &byte, 1, MSG_DONTWAIT), -1);
    EXPECT_EQ(errno, EAGAIN);
    stream->stop();
  }
}

TEST(RpcClient, ReplyFailuresAndCopiedClientLifetime)
{
  enum class Reply { kSuccess, kRejected, kTruncated, kEof };
  ThreadPool pool(8);
  CoroPoll cp(pool);
  UniqueFd log(open("/dev/null", O_WRONLY | O_CLOEXEC));
  ASSERT_TRUE(log);
  for (auto mode :
       {Reply::kSuccess, Reply::kRejected, Reply::kTruncated, Reply::kEof}) {
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    UniqueFd peer(fds[1]);
    auto configurator = rpc_stream_logged(cp, fds[0], log.get());
    auto moved = std::move(configurator);
    auto client = moved->client(blank_rpc_v1{});
    auto copy = client;
    auto pending = copy.echo(Data{1, 2});
    auto call = read_call(peer);
    EXPECT_EQ(call.body.cbody().proc, 1U);
    if (mode == Reply::kEof)
      peer.reset();
    else {
      msg_set_reply_stat(&call, mode == Reply::kRejected
                                    ? accept_stat::SYSTEM_ERR
                                    : accept_stat::SUCCESS);
      Buf response;
      if (mode == Reply::kSuccess)
        ASSERT_TRUE(try_make_record_to(&response, call, Data{3, 4}));
      else if (mode == Reply::kTruncated)
        ASSERT_TRUE(try_make_record_to(&response, call, uint32_t{8}));
      else
        ASSERT_TRUE(try_make_record_to(&response, call));
      ASSERT_TRUE(fullwrite(peer, response));
    }
    if (mode == Reply::kSuccess)
      EXPECT_EQ(pending(), (Data{3, 4}));
    else if (mode == Reply::kRejected) {
      try {
        pending();
        FAIL() << "RPC error reply was accepted";
      } catch (const XdrCallFailed &error) {
        EXPECT_EQ(error.m_.body.rbody().areply().reply_data.stat(),
                  accept_stat::SYSTEM_ERR);
        EXPECT_NE(std::string_view(error.what()).find("echo"),
                  std::string_view::npos);
      }
    }
    else
      EXPECT_THROW(pending(), XdrException);
    moved->fail();
  }
}

TEST(RpcClient, VoidReplyRejectsUnexpectedBody)
{
  ThreadPool pool(8);
  CoroPoll cp(pool);
  for (bool malformed : {false, true}) {
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    UniqueFd peer(fds[1]);
    auto stream = rpc_stream(cp, fds[0]);
    auto client = stream->client(blank_rpc_v1{});
    auto pending = client.null();
    auto call = read_call(peer);
    msg_set_reply_stat(&call, accept_stat::SUCCESS);
    Buf response;
    ASSERT_TRUE(malformed ? try_make_record_to(&response, call, uint32_t{1})
                          : try_make_record_to(&response, call));
    ASSERT_TRUE(fullwrite(peer, response));
    if (malformed)
      EXPECT_THROW(pending(), XdrException);
    else
      EXPECT_NO_THROW(pending());
    stream->fail();
  }
}

TEST(RpcClient, CheckedCallsReturnReplyErrors)
{
  enum class Reply { kSuccess, kVoid, kRejected, kTruncated, kVoidBytes, kEof };
  ThreadPool pool(8);
  CoroPoll cp(pool);
  UniqueFd log(open("/dev/null", O_WRONLY | O_CLOEXEC));
  ASSERT_TRUE(log);
  for (auto mode : {Reply::kSuccess, Reply::kVoid, Reply::kRejected,
                    Reply::kTruncated, Reply::kVoidBytes, Reply::kEof}) {
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    UniqueFd peer(fds[1]);
    auto stream = rpc_stream_logged(cp, fds[0], log.get());
    auto client_status = stream->try_client(blank_rpc_v1{});
    ASSERT_TRUE(client_status);
    auto client = *std::move(client_status);
    static_assert(
        std::same_as<decltype(client.echo(Data{})), Async<XdrStatus<Data>>>);
    auto copy = client;
    auto reply = [&] {
      auto call = read_call(peer);
      if (mode == Reply::kEof) {
        peer.reset();
        return;
      }
      msg_set_reply_stat(&call, mode == Reply::kRejected
                                    ? accept_stat::SYSTEM_ERR
                                    : accept_stat::SUCCESS);
      Buf response;
      if (mode == Reply::kSuccess)
        ASSERT_TRUE(try_make_record_to(&response, call, Data{3, 4}));
      else if (mode == Reply::kTruncated || mode == Reply::kVoidBytes)
        ASSERT_TRUE(try_make_record_to(&response, call, uint32_t{8}));
      else
        ASSERT_TRUE(try_make_record_to(&response, call));
      ASSERT_TRUE(fullwrite(peer, response));
    };
    if (mode == Reply::kVoid || mode == Reply::kVoidBytes) {
      auto pending = copy.null();
      reply();
      auto result = pending();
      if (mode == Reply::kVoid)
        EXPECT_TRUE(result);
      else {
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error(), XdrErrorCode::kTrailingData);
      }
    }
    else {
      rpc_msg error_reply;
      auto pending =
          mode == Reply::kRejected
              ? stream->try_send_call<blank_rpc_v1::proc_meta<1>>(&error_reply,
                                                                  Data{1, 2})
              : copy.echo(Data{1, 2});
      reply();
      auto result = pending();
      if (mode == Reply::kSuccess) {
        ASSERT_TRUE(result);
        EXPECT_EQ(*result, (Data{3, 4}));
      }
      else {
        ASSERT_FALSE(result);
        if (mode == Reply::kRejected) {
          EXPECT_EQ(result.error(), XdrErrorCode::kRpcFailed);
          EXPECT_EQ(error_reply.body.rbody().areply().reply_data.stat(),
                    accept_stat::SYSTEM_ERR);
        }
        else if (mode == Reply::kTruncated)
          EXPECT_EQ(result.error(), XdrErrorCode::kTruncated);
        else
          EXPECT_EQ(result.error(), XdrErrorCode::kConnectionClosed);
      }
    }
    stream->fail();
    auto result = copy.echo(Data{})();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), XdrErrorCode::kConnectionClosed);
  }
}

TEST(RpcClient, CheckedLengthFailuresDoNotWriteRequests)
{
  ThreadPool pool(8);
  CoroPoll cp(pool);
  int fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  UniqueFd peer(fds[1]);
  auto stream = rpc_stream(cp, fds[0]);
  using Meta = blank_rpc_v1::proc_meta<1>;
  for (unsigned i = 0; i < 2; ++i) {
    auto result = stream->try_send_call<Meta>(OversizedArgs{})();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), XdrErrorCode::kRecordTooLarge);
  }
  stream->max_message_size = 64;
  auto client_status = stream->try_client(blank_rpc_v1{});
  ASSERT_TRUE(client_status);
  auto client = *std::move(client_status);
  auto result = client.echo(Data(64, 0))();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), XdrErrorCode::kMessageTooLarge);
  char byte;
  EXPECT_EQ(recv(peer.get(), &byte, 1, MSG_DONTWAIT), -1);
  EXPECT_EQ(errno, EAGAIN);
  stream->fail();
}

TEST(RpcClient, CheckedArgumentsRequireSerializationEquivalentTypes)
{
  struct ConvertsToString {
    operator bounded_string() const { return {}; }
  };
  auto check = []<typename Client>() {
    static_assert(requires(Client &c, bounded_string &s) {
      c.echo(s);
      c.echo(std::as_const(s));
      c.echo(std::move(s));
      c.consume(s, s);
      c.number(int32_t{123});
    });
    static_assert(requires(Client &c, BoundedStr<8> &s) {
      c.echo(s);
      c.echo(std::as_const(s));
      c.echo(std::move(s));
      c.consume(s, bounded_string{});
    });
    static_assert(!requires(Client &c, BoundedStr<17> &s) { c.echo(s); });
    static_assert(!requires(Client &c, Str &s) { c.echo(s); });
    static_assert(!requires(Client &c, const char *s) { c.echo(s); });
    static_assert(!requires(Client &c, char *s) { c.echo(s); });
    static_assert(!requires(Client &c) { c.echo("literal"); });
    static_assert(!requires(Client &c, ConvertsToString s) { c.echo(s); });
    static_assert(
        !requires(Client &c, bounded_string &s) { c.consume("literal", s); });
    static_assert(
        !requires(Client &c, bounded_string &s) { c.consume(s, "literal"); });
    static_assert(!requires(Client &c) { c.number(int16_t{123}); });
  };
  check.template
  operator()<bounded_args_v1::try_client<RpcStream<>::ClientRef>>();
  check.template
  operator()<bounded_args_v1::try_client<SRpcStream<>::ClientRef>>();
  check.template operator()<
      bounded_args_v1::try_client<RpcMulticlient<RpcNoLogger>::ClientRef>>();
  check.template operator()<
      bounded_args_v1::try_client<SRpcMulticlient<RpcNoLogger>::ClientRef>>();
}

TEST(RpcClient, CheckedTypedArguments)
{
  struct Server {
    using rpc_service = bounded_args_v1;
    bounded_string echo(bounded_string value) { return value; }
    void consume(bounded_string, bounded_string) {}
    int32_t number(int32_t value) { return value; }
  };
  ThreadPool pool(8);
  CoroPoll cp(pool);
  int fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  UniqueFd peer(fds[1]);
  UniqueFd log(open("/dev/null", O_WRONLY | O_CLOEXEC));
  ASSERT_TRUE(log);
  auto stream = rpc_stream_logged(cp, fds[0], log.get());
  auto client_status = stream->try_client(bounded_args_v1{});
  ASSERT_TRUE(client_status);
  auto client = *std::move(client_status);
  const char *too_long = "0123456789abcdefg";
  auto throwing = stream->client(bounded_args_v1{});
  EXPECT_THROW(throwing.echo(too_long)(), XdrLengthError);
  char byte;
  EXPECT_EQ(recv(peer.get(), &byte, 1, MSG_DONTWAIT), -1);
  EXPECT_EQ(errno, EAGAIN);

  auto server = rpc_stream(cp, peer.release());
  server->server(std::make_unique<Server>());
  server->go();
  rpc_msg error_reply;
  bounded_args_v1::try_client<decltype(client.__send_call), rpc_msg *>
      with_header{client.__send_call};
  auto result =
      with_header.echo(bounded_string{"0123456789abcdef"}, &error_reply)();
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, bounded_string{"0123456789abcdef"});
  bounded_string value{"typed"};
  result = client.echo(value)();
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, value);
  result = client.echo(std::as_const(value))();
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, value);
  result = client.echo(BoundedStr<8>{"narrower"})();
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, bounded_string{"narrower"});
  EXPECT_EQ(throwing.echo(BoundedStr<8>{"narrower"})(),
            bounded_string{"narrower"});
  auto number = client.number(int32_t{123})();
  ASSERT_TRUE(number);
  EXPECT_EQ(*number, 123);
  EXPECT_TRUE(client.consume(bounded_string{}, bounded_string{"ok"})());
  stream->fail();
  server->fail();
}
