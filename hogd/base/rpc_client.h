#pragma once

#include <cerrno>
#include <chrono>
#include <expected>
#include <format>
#include <sys/socket.h>
#include <system_error>
#include <thread>

#include "hogd/base/coropoll.h"
#include "hogd/base/log.h"
#include "hogd/base/network.h"
#include "hogd/base/status.h"
#include "hogd/base/types.h"
#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/cpumap.h"
#include "x23/err.h"
#include "x23/event.h"
#include "x23/rpc.h"
#include "x23/sockio.h"
#include "x23/srpc.h"

namespace hogd {

template<typename RpcService>
using rpc_client_t = typename RpcService::template client<
    x23::RpcStream<x23::RpcLogger>::ClientRef>;

// Unlike rpc_client_t, its calls return a status instead of throwing.
template<typename RpcService>
using rpc_try_client_t = typename RpcService::template try_client<
    x23::RpcStream<x23::RpcLogger>::ClientRef>;

inline x23::Async<ErrnoStatus<x23::RpcStream<x23::RpcLogger>::Configurator>>
// This function creates a coroutine, so be careful to only pass parameters by
// reference if you know their lifetime will outlast the coroutine.
connect_rpc(sockaddr_storage ss, x23::CoroPoll &cp, bool retry,
            size_t max_message_size)
{
  info("connect_rpc: connecting to {}", x23::HostPort(ss));
  while (true) {
    std::expected<int, x23::Errno> res = co_await cp.tcpconnect(&ss);
    if (!res) {
      if (retry && res.error().error_code() == std::errc::connection_refused) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        warn_every_n_sec(5.0F, "RPC client is not ready");
        continue;
      }
      error("could not create RPC client on {}: {}", x23::show_ipaddr(ss),
            res.error().error_code().message());
      co_return std::unexpected(res.error());
    }
    x23::UniqueFd fd = x23::UniqueFd(*res);

    auto client_config = x23::rpc_stream_logged(cp, fd.release());
    client_config->max_message_size = max_message_size;
    co_return client_config;
  }
}

template<typename RpcService>
x23::Async<hogd::ErrnoStatus<rpc_client_t<RpcService>>>
make_rpc_client(sockaddr_storage ss, x23::CoroPoll &cp, bool retry = false,
                size_t max_message_size = x23::default_max_message_size)
{
  auto stream = co_await connect_rpc(ss, cp, retry, max_message_size);
  if (!stream) {
    co_return std::unexpected(stream.error());
  }
  co_return (*stream)->template client<RpcService>();
}

template<typename RpcService>
x23::Async<hogd::ErrnoStatus<rpc_try_client_t<RpcService>>>
make_rpc_try_client(sockaddr_storage ss, x23::CoroPoll &cp, bool retry = false,
                    size_t max_message_size = x23::default_max_message_size)
{
  auto stream = co_await connect_rpc(ss, cp, retry, max_message_size);
  if (!stream) {
    co_return std::unexpected(stream.error());
  }
  auto client = (*stream)->template try_client<RpcService>();
  CHECK(client.has_value());
  co_return std::move(*client);
}

template<typename RpcService>
auto
make_rpc_client(sockaddr_storage &ss, bool retry = false,
                size_t max_message_size = x23::default_max_message_size)
{
  return make_rpc_client<RpcService>(ss, default_coropoll(), retry,
                                     max_message_size);
}

template<typename RpcService>
auto
make_rpc_client(x23::HostPort host_port, x23::CoroPoll &cp, bool retry = false,
                size_t max_message_size = x23::default_max_message_size)
{
  auto ss = host_port.to_addr(true);
  if (!ss) {
    exit_cannot_resolve(host_port, ss.error());
  }
  return make_rpc_client<RpcService>(*ss, cp, retry, max_message_size);
}

template<typename RpcService>
auto
make_rpc_client(x23::HostPort host_port, bool retry = false,
                size_t max_message_size = x23::default_max_message_size)
{
  auto ss = host_port.to_addr(true);
  if (!ss) {
    exit_cannot_resolve(host_port, ss.error());
  }
  return make_rpc_client<RpcService>(*ss, default_coropoll(), retry,
                                     max_message_size);
}

template<typename RpcService>
auto
make_srpc_client(sockaddr_storage &ss, bool retry = false,
                 size_t max_message_size = x23::default_max_message_size)
{
  while (true) {
    std::expected<x23::UniqueFd, x23::Errno> res = x23::tcpconnect(ss);
    if (!res) {
      if (retry && res.error().error_code() == std::errc::connection_refused) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        warn_every_n_sec(5.0F, "RPC client on {} is not ready",
                         x23::show_ipaddr(ss));
        continue;
      }
      error("could not connect to {}: {}", x23::show_ipaddr(ss),
            res.error().error_code().message());
      panic("connect({}): {}", x23::HostPort(ss), res.error());
    }
    x23::UniqueFd fd = std::move(*res);

    auto client_config = x23::srpc_stream_logged(fd.release());
    client_config->max_message_size_ = max_message_size;
    return client_config->template client<RpcService>();
  }
}

template<typename RpcService>
auto
make_srpc_client(x23::HostPort host_port, bool retry = false,
                 size_t max_message_size = x23::default_max_message_size)
{
  auto ss = host_port.to_addr(true);
  if (!ss) {
    exit_cannot_resolve(host_port, ss.error());
  }
  return make_srpc_client<RpcService>(*ss, retry, max_message_size);
}

// TODO(geoff): setting max_message_size isn't implemented for the srpc
// multiclient yet
template<typename RpcService>
auto
make_srpc_multiclient(sockaddr_storage &ss, bool retry = false,
                      x23::CpuMap const &map = *x23::llc_map)
{
  while (true) {
    auto client = x23::SRpcMulticlient<x23::RpcLogger>::try_make(ss, map);
    if (!client) {
      if (retry && client.error() == ECONNREFUSED) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        warn_every_n_sec(5.0F, "RPC client on {} is not ready",
                         x23::show_ipaddr(ss));
        continue;
      }
      panic("connect({}): {}", x23::HostPort(ss), client.error());
    }
    return (*client)->template client<RpcService>();
  }
}

template<typename RpcService>
auto
make_srpc_multiclient(x23::HostPort host_port, bool retry = false,
                      x23::CpuMap const &map = *x23::llc_map)
{
  auto ss = host_port.to_addr(true);
  if (!ss) {
    exit_cannot_resolve(host_port, ss.error());
  }
  return make_srpc_multiclient<RpcService>(*ss, retry, map);
}

// The result's client<RpcService>() throws when a call fails; try_client
// returns a status.
inline x23::RpcMulticlient<x23::RpcLogger>::ClientRef
connect_rpc_multiclient(sockaddr_storage &ss, x23::CoroPoll &cp,
                        bool retry = false,
                        x23::CpuMap const &map = *x23::llc_map,
                        size_t max_message_size = x23::default_max_message_size)
{
  while (true) {
    auto client = x23::RpcMulticlient<x23::RpcLogger>::try_make(
        cp, ss, map, x23::RpcLogger::default_logfd, max_message_size);
    if (!client) {
      if (retry && client.error() == ECONNREFUSED) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        warn_every_n_sec(5.0F, "RPC client on {} is not ready",
                         x23::show_ipaddr(ss));
        continue;
      }
      panic("connect({}): {}", x23::HostPort(ss), client.error());
    }
    return *std::move(client);
  }
}

inline x23::RpcMulticlient<x23::RpcLogger>::ClientRef
connect_rpc_multiclient(x23::HostPort host_port, bool retry = false,
                        x23::CpuMap const &map = *x23::llc_map,
                        size_t max_message_size = x23::default_max_message_size)
{
  auto ss = host_port.to_addr(true);
  if (!ss) {
    exit_cannot_resolve(host_port, ss.error());
  }
  return connect_rpc_multiclient(*ss, default_coropoll(), retry, map,
                                 max_message_size);
}

} // namespace hogd
