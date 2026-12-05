// A server type with rpc_decode_in_pool has its calls decoded and
// dispatched in the thread pool instead of in the connection's reader.
// The reader keeps filling its receive chunks while the pool decodes
// records in them, so the echo tests check that every reply comes back
// intact, for handlers that finish at once and for handlers that
// suspend.  The last tests check where a handler runs.

#include <gtest/gtest.h>

#include <poll.h>
#include <sys/socket.h>

#include <atomic>
#include <cstdint>
#include <thread>
#include <type_traits>
#include <vector>

#include "tests/xdrtest.hh"
#include "x23/async.h"
#include "x23/rpc.h"
#include "x23/threadpool.h"

namespace x23 {
namespace {

struct InPoolSyncServer {
  using rpc_service = blank_rpc_v1;
  static constexpr bool rpc_decode_in_pool = true;
  explicit InPoolSyncServer(ThreadPool & /*unused*/) {}
  void null() {}
  Data echo(Data arg) { return arg; }
};
static_assert(is_blank_rpc_v1<InPoolSyncServer *, std::type_identity_t>);
static_assert(rpc_decodes_in_pool<InPoolSyncServer *>);

struct InPoolAsyncServer {
  using rpc_service = blank_rpc_v1;
  static constexpr bool rpc_decode_in_pool = true;
  explicit InPoolAsyncServer(ThreadPool &pool) : pool_(pool) {}
  static Async<void> null() { co_return; }
  // Suspends, so the reply is written from a later pool job.
  Async<Data> echo(Data arg)
  {
    co_await pool_.bg();
    co_return arg;
  }
  ThreadPool &pool_;
};
static_assert(is_blank_rpc_v1<InPoolAsyncServer *, Async>);
static_assert(rpc_decodes_in_pool<InPoolAsyncServer *>);

struct NotInPool {
  using rpc_service = blank_rpc_v1;
  static constexpr bool rpc_decode_in_pool = false;
  void null() {}
  Data echo(Data arg) { return arg; }
};
static_assert(!rpc_decodes_in_pool<NotInPool *>);

struct NoTrait {
  using rpc_service = blank_rpc_v1;
  void null() {}
  Data echo(Data arg) { return arg; }
};
static_assert(!rpc_decodes_in_pool<NoTrait *>);

// Many threads echo distinct payloads over one connection.  Sizes vary
// so that records straddle chunk boundaries.  Returns the number of
// replies that differ from their call.
template<typename Server>
int
echo_mismatches()
{
  ThreadPool pool(4);
  CoroPoll cp(pool);
  Server server(pool);

  int fds[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
    ADD_FAILURE() << "socketpair failed";
    return -1;
  }
  rpc_stream(cp, fds[1])->server(&server);
  auto client = rpc_stream(cp, fds[0])->client<blank_rpc_v1>();

  constexpr int kThreads = 8;
  constexpr int kCalls = 200;
  std::atomic<int> mismatches{0};
  std::vector<std::thread> callers;
  for (int t = 0; t < kThreads; t++)
    callers.emplace_back([&client, &mismatches, t] {
      for (int i = 0; i < kCalls; i++) {
        Data d(1000 + 37 * i + t, std::uint8_t(t * kCalls + i));
        if (client.echo(d)() != d)
          mismatches.fetch_add(1);
      }
    });
  for (auto &c : callers)
    c.join();
  return mismatches.load();
}

TEST(RpcDecodeInPool, SyncHandlerEchoesIntact)
{
  EXPECT_EQ(echo_mismatches<InPoolSyncServer>(), 0);
}

TEST(RpcDecodeInPool, SuspendingHandlerEchoesIntact)
{
  EXPECT_EQ(echo_mismatches<InPoolAsyncServer>(), 0);
}

// Where a sync handler runs, for a call already buffered when the
// server's reader starts on this (non-pool) thread.  The reader runs
// until its first read would block, so a call it serves itself runs
// here; a call it hands to the pool runs on a pool thread.
template<bool kInPool> struct WhereServer {
  using rpc_service = blank_rpc_v1;
  static constexpr bool rpc_decode_in_pool = kInPool;
  void null() { pool = ThreadPool::get_thread_pool(); }
  Data echo(Data arg) { return arg; }
  std::atomic<ThreadPool *> pool{nullptr};
};

// Sets *out to the pool the handler ran in.  A void function, so that
// ASSERT can stop it on a setup failure.
template<bool kInPool>
void
pool_of_handler(ThreadPool &pool, ThreadPool **out)
{
  CoroPoll cp(pool);
  WhereServer<kInPool> server;
  int fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  auto client = rpc_stream(cp, fds[0])->client<blank_rpc_v1>();
  std::thread caller([&client] { client.null()(); });

  // Wait until the call is buffered on the server's socket.  The call
  // is a few dozen bytes in one write, so it arrives whole.
  pollfd pfd{.fd = fds[1], .events = POLLIN, .revents = 0};
  const int ready = ::poll(&pfd, 1, 5000);

  // The Configurator starts the reader here when it goes out of scope.
  // Serve even if the poll failed, so that the caller finishes.
  rpc_stream(cp, fds[1])->server(&server);
  caller.join();
  ASSERT_EQ(ready, 1) << "call was not buffered before the reader started";
  *out = server.pool.load();
}

TEST(RpcDecodeInPool, OptedInCallRunsInThePool)
{
  ThreadPool pool(2);
  ThreadPool *ran_in = nullptr;
  pool_of_handler<true>(pool, &ran_in);
  EXPECT_EQ(ran_in, &pool);
}

TEST(RpcDecodeInPool, DefaultCallRunsInTheReader)
{
  ThreadPool pool(2);
  ThreadPool *ran_in = &pool;
  pool_of_handler<false>(pool, &ran_in);
  EXPECT_EQ(ran_in, nullptr);
}

} // namespace
} // namespace x23
