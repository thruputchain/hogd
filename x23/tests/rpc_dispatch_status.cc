#include <cstdint>
#include <expected>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>

#include "tests/xdrtest.hh"

// Service concepts must also work with only the generated header included.
static_assert(!x23::satisfies_rpc_return<int32_t, Data>);

#include "x23/rpc.h"
#include "x23/srpc.h"

using namespace x23;

namespace {

template<template<typename> typename Return> struct Server {
  using rpc_service = blank_rpc_v1;
  bool fail{};
  unsigned calls{};

  Return<XdrStatus<void>> null()
  {
    ++calls;
    if (fail)
      return XdrStatus<void>{
          std::unexpected(XdrError{XdrErrorCode::kRpcFailed})};
    return XdrStatus<void>{};
  }
  Return<XdrStatus<Data>> echo(Data data)
  {
    ++calls;
    if (fail)
      return XdrStatus<Data>{
          std::unexpected(XdrError{XdrErrorCode::kRpcFailed})};
    data.push_back(42);
    return XdrStatus<Data>{std::move(data)};
  }
};

struct SuspendedServer : Server<std::type_identity_t> {
  Awaitable<void> gate_;
  CoroCB<void> resume_;

  Async<XdrStatus<void>> null()
  {
    resume_ = CoroCB{gate_};
    co_await gate_;
    co_return Server::null();
  }
  Async<XdrStatus<Data>> echo(Data data)
  {
    resume_ = CoroCB{gate_};
    co_await gate_;
    co_return Server::echo(std::move(data));
  }
};

struct RefServer : Server<std::type_identity_t> {
  XdrStatus<void> void_result_;
  XdrStatus<Data> value_result_;

  const XdrStatus<void> &null()
  {
    void_result_ = Server::null();
    return void_result_;
  }
  const XdrStatus<Data> &echo(Data data)
  {
    value_result_ = Server::echo(std::move(data));
    return value_result_;
  }
};

static_assert(
    is_blank_rpc_v1<Server<std::type_identity_t> *, std::type_identity_t>);
static_assert(is_blank_rpc_v1<Server<MaybeAsync> *, MaybeAsync>);
static_assert(is_blank_rpc_v1<SuspendedServer *, MaybeAsync>);

template<template<typename, typename, typename...> typename Dispatcher,
         typename Impl>
void
check_dispatch(Impl &server)
{
  Dispatcher<blank_rpc_v1, Impl *, RpcNoLogger> dispatcher(&server, {});
  for (bool fail : {false, true}) {
    server.fail = fail;
    for (bool returns_void : {false, true}) {
      auto call = call_msg<blank_rpc_v1::proc_meta<1>>();
      call.xid = 123;
      Buf args;
      if (returns_void)
        call.body.cbody().proc = 0;
      else
        ASSERT_TRUE(try_serialize_to(&args, Data{7}));
      auto serve = [&](BufView bytes) {
        auto result = dispatcher.serve(call, bytes);
        if constexpr (is_awaitable<decltype(result)>) {
          if constexpr (requires { server.resume_; }) {
            EXPECT_FALSE(result.await_ready());
            server.resume_();
          }
          return result();
        }
        else
          return result;
      };
      auto before = server.calls;
      auto reply = serve(args);
      EXPECT_EQ(server.calls, before + 1);
      ASSERT_GE(reply.size(), 4UZ);
      EXPECT_EQ(getbe<uint32_t>(reply.data()),
                0x80000000U | uint32_t(reply.size() - 4));
      rpc_msg msg;
      auto size = try_deserialize_from(&msg, BufView(reply).subspan(4));
      ASSERT_TRUE(size);
      EXPECT_EQ(msg.xid, call.xid);
      ASSERT_EQ(msg.body.mtype(), msg_type::REPLY);
      ASSERT_EQ(msg.body.rbody().stat(), reply_stat::MSG_ACCEPTED);
      EXPECT_EQ(msg.body.rbody().areply().reply_data.stat(),
                fail ? accept_stat::SYSTEM_ERR : accept_stat::SUCCESS);
      auto body = BufView(reply).subspan(4 + *size);
      if (fail || returns_void)
        EXPECT_TRUE(body.empty());
      else {
        Data data;
        ASSERT_TRUE(try_deserialize(&data, body));
        EXPECT_EQ(data, (Data{7, 42}));
      }
    }
  }

  auto call = call_msg<blank_rpc_v1::proc_meta<1>>();
  auto before = server.calls;
  auto pending = dispatcher.serve(call, BufView{});
  auto reply = [&] {
    if constexpr (is_awaitable<decltype(pending)>) {
      EXPECT_TRUE(pending.await_ready());
      return pending();
    }
    else
      return pending;
  }();
  rpc_msg msg;
  ASSERT_TRUE(try_deserialize(&msg, BufView(reply).subspan(4)));
  EXPECT_EQ(msg.body.rbody().areply().reply_data.stat(),
            accept_stat::GARBAGE_ARGS);
  EXPECT_EQ(server.calls, before);
}

} // namespace

TEST(RpcDispatchStatus, SyncReadyAndSuspendedHandlers)
{
  Server<std::type_identity_t> sync;
  check_dispatch<RpcDispatcher>(sync);
  Server<MaybeAsync> ready;
  check_dispatch<RpcDispatcher>(ready);
  SuspendedServer suspended;
  check_dispatch<RpcDispatcher>(suspended);
  RefServer ref;
  check_dispatch<RpcDispatcher>(ref);
}

TEST(RpcDispatchStatus, SynchronousDispatcher)
{
  Server<std::type_identity_t> server;
  check_dispatch<SRpcDispatcher>(server);
  RefServer ref;
  check_dispatch<SRpcDispatcher>(ref);
}
