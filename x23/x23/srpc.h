// -*-C++-*-

// This module implements simple synchronous RPCs.  Each file
// descriptor has two threads, a read thread and a write thread.
//
// On the server side, all RPC methods run to completion in the read
// thread.  The server reads requests in batches, and wakes the write
// thread once it has finished processing a batch.
//
// On the client side, each call immediately wakes the write thread.
// Results are unmarshalled in the read thread before being returned
// to the caller.
//
// A simple example client:
//
//   UniqueFd fd = x23::tcpconnect(HostPort{"localhost", 1234}.to_addr(true));
//   auto c = x23::make_rpc_stream(fd.release())->client(blank_rpc_v1{});
//   c->null();  // makes remote procedure call
//
// A simple server:
//
//   struct Server {
//     using rpc_service = blank_rpc_v1;
//
//     void null() {}
//     Data echo(Data arg) { return arg; }
//   };
//   Server server;
//
//   int fd = accept(listen_fd, nullptr, nullptr);
//   if (fd == -1)
//     x23::Errno.raise("accept");
//   srpc_stream_logged(fd)->server(&server);
//
// You can have both clients and servers on the same SRpcStream.  By
// default, if there are any clients, then the stream will be
// destroyed when the last client reference is destroyed.  If there
// are no clients, then the server will be destroyed when it reads an
// EOF or error from the file descriptor.

#pragma once

#include <atomic>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <expected>
#include <format>
#include <functional>
#include <print>
#include <semaphore>
#include <stop_token>
#include <sys/socket.h>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>

#include <x23/cleanup.h>
#include <x23/cpumap.h>
#include <x23/debug.h>
#include <x23/mvar.h>
#include <x23/refcnt.h>
#include <x23/rpc_common.h> // IWYU pragma: export
#include <x23/rpc_msg.hh>
#include <x23/serialize.h>
#include <x23/sockio.h>
#include <x23/uiobuf.h>
#include <x23/vec.h>
#include <x23/x23.h>

namespace x23 {

struct SRpcService {
  virtual ~SRpcService() {}
  virtual std::uint32_t program() const = 0;
  virtual std::uint32_t version() const = 0;
  virtual Buf serve(const rpc_msg &msg, BufView args) = 0;
  ProgVers getpv() const
  {
    return ProgVers{.prog = program(), .vers = version()};
  }
};

class SRpcFd : public RefCount {
public:
  static inline std::atomic<bool> ignore_sigpipe_{true};

  // Note the BufView argument to CallCB is only the arguments, not
  // the rpc_msg, which has already been decoded.  (This is an
  // asymmetry with write_call, in which the Buf argument contains the
  // record length, rpc_msg, and arguments.)
  using CallCB = std::function<void(rpc_msg *, BufView)>;

  // Note don't set this larger than 0x7fffffff because we don't
  // support chunked messages.
  size_t max_message_size_;
  SrvMap<SRpcService> srvmap_{};

  SRpcFd(UniqueFd fd);
  SRpcFd(const SRpcFd &) = delete;

  template<typename... Args>
  void fail(std::format_string<Args...> fmt, Args &&...args) noexcept
  {
    Str msg = uformat("SRpcFd(fd {}): ", fd_.get()) +
              uvformat(fmt.get(), std::make_format_args(args...));
    // NOLINTNEXTLINE(readability-static-accessed-through-instance)
    debug.err("{}", msg);
    stop();
  }

  void go(const CpuSet *cpus = nullptr);
  void stop() noexcept;

protected:
  using Xid = std::uint32_t;

  struct BlockingFd {};
  SRpcFd(UniqueFd fd, BlockingFd);
  virtual ~SRpcFd();

  // Enqueue a serialized call. record must be a complete RPC record
  // including length, rpc_msg, and arguments.  However, if the XID
  // inside the rpc_msg is 0 (or not unique) it will be overwritten
  // with a unique value at the time the RPC is sent.
  void write_call(Buf record, CallCB cb);

  // Get a probably unique Xid for debug logging purposes.  It's more
  // efficient to leave the Xid as 0 and let the write_worker fill it
  // in, thereby avoiding any contention on calls_.
  Xid genxid();

private:
  static constexpr size_t kReadSize = 0x10000;

  struct PendingCalls {
    Xid lastxid_;
    std::unordered_map<Xid, CallCB> cbmap_;
  };
  MVar<PendingCalls> calls_;

  struct WriteItem {
    Buf data_;
    CallCB replycb_;
  };
  MVar<Vec<WriteItem>> write_queue_;
  std::atomic_bool write_ready_{false};

  UniqueFd fd_;
  std::stop_source ss_;
  std::thread read_thread_;
  std::thread write_thread_;

  void read_worker(const CpuSet *) noexcept;
  void input(BufView) noexcept;
  void write_worker(const CpuSet *, RefPtr<SRpcFd>) noexcept;
  void write_ready() noexcept
  {
    if (!write_ready_.exchange(true))
      write_ready_.notify_one();
  }

  friend class RefCount;
};

namespace detail {
inline auto
void_to_0tuple(auto &&f)
{
  if constexpr (std::is_void_v<decltype(f())>) {
    f();
    return std::tuple<>{};
  }
  else
    return f();
}
} // namespace detail

template<typename VersMeta, typename Impl, typename Logger = RpcNoLogger,
         typename... ExtraArgs>
struct SRpcDispatcher : SRpcService {
  using version_meta = VersMeta;
  Impl impl_;
  [[no_unique_address]] Logger logger_;
  [[no_unique_address]] std::tuple<ExtraArgs...> ea_;

  SRpcDispatcher(Impl impl, Logger log, ExtraArgs... ea)
    : impl_(std::move(impl)), logger_(log), ea_(std::move(ea)...)
  {}

  std::uint32_t program() const final { return version_meta::program; }
  std::uint32_t version() const final { return version_meta::version; }

  Buf serve(const rpc_msg &msg, BufView argdata) override
  {
    using enum msg_type;
    x23assert(msg.body.mtype() == CALL && msg.body.cbody().rpcvers == 2 &&
              msg.body.cbody().prog == program() &&
              msg.body.cbody().vers == version());
    return with_proc_meta<version_meta, Buf>(msg.body.cbody().proc,
                                             Executor{*this, msg, argdata});
  }

private:
  struct Executor {
    struct SRpcDispatcher &d_;
    const rpc_msg &callmsg_;
    const BufView argbytes_;

    template<std::same_as<void>> Buf operator()() const
    {
      using enum accept_stat;
      rpc_msg err{.xid = callmsg_.xid};
      msg_set_reply_stat(&err, PROC_UNAVAIL);
      d_.logger_.template log_server<VersMeta>(callmsg_);
      d_.logger_.template log_server<VersMeta>(err);
      Buf ret;
      detail::make_error_record_to(&ret, err);
      return ret;
    }
    template<typename ProcMeta> Buf operator()() const
    {
      using enum accept_stat;
      typename ProcMeta::arg_type args;
      rpc_msg rmsg{.xid = callmsg_.xid};
#ifdef __cpp_exceptions
      try
#endif
      {
        if (auto status = try_deserialize(&args, argbytes_); !status) {
          msg_set_reply_stat(&rmsg, GARBAGE_ARGS);
          if constexpr (!std::same_as<Logger, RpcNoLogger>) {
            d_.logger_.template log_server<ProcMeta>(callmsg_);
            d_.logger_.template log_server<ProcMeta>(
                rmsg, uformat(" deserialization error: {}", status.error()));
          }
          Buf ret;
          detail::make_error_record_to(&ret, rmsg);
          return ret;
        }
      }
#ifdef __cpp_exceptions
      catch (const std::exception &e) {
        // Storage exceptions must not escape the noexcept input boundary.
        msg_set_reply_stat(&rmsg, SYSTEM_ERR);
        if constexpr (!std::same_as<Logger, RpcNoLogger>) {
          d_.logger_.template log_server<ProcMeta>(callmsg_);
          d_.logger_.template log_server<ProcMeta>(
              rmsg, uformat(" deserialization error: {}", e.what()));
        }
        Buf ret;
        detail::make_error_record_to(&ret, rmsg);
        return ret;
      }
#endif
      d_.logger_.template log_server<ProcMeta>(callmsg_, args);
      auto error = [&](const auto &message) {
        msg_set_reply_stat(&rmsg, SYSTEM_ERR);
        std::println(stderr, "{}::{}: {}", ProcMeta::version_meta::version_name,
                     ProcMeta::proc_name, message);
        if constexpr (!std::same_as<Logger, RpcNoLogger>)
          d_.logger_.template log_server<ProcMeta>(rmsg,
                                                   uformat(" {}", message));
        Buf ret;
        detail::make_error_record_to(&ret, rmsg);
        return ret;
      };
#ifdef __cpp_exceptions
      try
#endif
      {
        auto res = detail::void_to_0tuple([&] {
          return std::apply(
              [&](auto &...ea) {
                return ProcMeta::dispatch(*d_.impl_, std::move(args), ea...);
              },
              d_.ea_);
        });
        msg_set_reply_stat(&rmsg, SUCCESS);
        if constexpr (std::same_as<decltype(res),
                                   XdrStatus<typename ProcMeta::return_type>>) {
          if (!res)
            return error(res.error());
          Buf ret;
          if constexpr (std::is_void_v<typename ProcMeta::return_type>) {
            d_.logger_.template log_server<ProcMeta>(rmsg);
            if (auto status = try_make_record_to(&ret, rmsg); !status)
                [[unlikely]]
              ret = error(status.error());
          }
          else {
            d_.logger_.template log_server<ProcMeta>(rmsg, *res);
            if (auto status = try_make_record_to(&ret, rmsg, *res); !status)
                [[unlikely]]
              ret = error(status.error());
          }
          return ret;
        }
        else {
          d_.logger_.template log_server<ProcMeta>(rmsg, res);
          Buf ret;
          if (auto status = try_make_record_to(&ret, rmsg, res); !status)
              [[unlikely]]
            ret = error(status.error());
          return ret;
        }
      }
#ifdef __cpp_exceptions
      catch (const std::exception &e) {
        return error(e.what());
      }
#endif
    }
  };
};

template<typename T, typename VersMeta, typename... ExtraArgs>
concept implements_srpc =
    implements_rpc<T, VersMeta, std::type_identity_t, ExtraArgs...>;

template<typename Logger = RpcNoLogger> struct SRpcStream : public SRpcFd {
  using super = SRpcFd;
  static constexpr bool kAllowRefPtrConversion = true;

  Logger logger_;

  SRpcStream(UniqueFd fd, Logger logger = {})
    : SRpcFd(std::move(fd)), logger_(std::move(logger))
  {}

  template<typename Server,
           typename VersMeta = typename std::remove_cvref_t<
               decltype(*declval<Server>())>::rpc_service,
           typename... ExtraArgs>
  requires implements_srpc<Server, VersMeta, ExtraArgs...>
  SRpcStream &server(Server srvr, VersMeta /*unused*/ = {},
                     ExtraArgs &&...extra_args)
  {
    auto dispatch = new SRpcDispatcher<VersMeta, Server, Logger,
                                       std::decay_t<ExtraArgs>...>(
        std::move(srvr), logger_, std::forward<ExtraArgs>(extra_args)...);
    srvmap_.emplace(dispatch->getpv(), dispatch);
    return *this;
  }
  template<typename VersMeta, typename Server, typename... ExtraArgs>
  requires implements_srpc<Server, VersMeta, ExtraArgs...>
  SRpcStream &server(Server srvr, ExtraArgs &&...ea)
  {
    return server<Server, VersMeta, ExtraArgs...>(std::move(srvr), {}, ea...);
  }

  using ClientRef = RefPtr<SRpcStream>;

  template<typename VersMeta>
  requires requires { typename VersMeta::template client<ClientRef>; }
  typename VersMeta::template client<ClientRef> client(VersMeta /*unused*/ = {})
  {
    check_max_message_size(max_message_size_);
    return typename VersMeta::template client<ClientRef>{ClientRef{*this}};
  }

  struct Configurator {
    SRpcStream *s_;
    const CpuSet *cpus_{};
    Configurator(SRpcStream *s) : s_(s) {}
    Configurator(Configurator &&other)
      : s_(std::exchange(other.s_, nullptr)), cpus_(other.cpus_)
    {}
    Configurator(const Configurator &) = delete;
    void set_affinity(const CpuSet *cpus) { cpus_ = cpus; }
    SRpcStream *operator->() const { return s_; }
    ~Configurator()
    {
      if (s_)
        s_->go(cpus_);
    }
  };

  [[nodiscard]] static std::expected<Configurator, Errno>
  try_make(UniqueFd fd, Logger logger = {})
  {
    if (auto err = try_set_nodelay(fd))
      return std::unexpected{err};
    if (auto err = try_set_nonblock(fd, /*on=*/false))
      return std::unexpected{err};
    return std::expected<Configurator, Errno>{
        std::in_place,
        new SRpcStream(std::move(fd), std::move(logger), super::BlockingFd{})};
  }

  template<typename VersMeta>
  [[nodiscard]] XdrStatus<typename VersMeta::template try_client<ClientRef>>
  try_client(VersMeta /*unused*/ = {})
  {
    if (auto status = try_check_max_message_size(max_message_size_); !status)
      return status.error();
    return XdrStatus<typename VersMeta::template try_client<ClientRef>>{
        std::in_place, *this};
  }

  template<typename ProcMeta>
  [[nodiscard]] XdrStatus<typename ProcMeta::return_type>
  try_send_call(const is_xdr_serializable auto &...args)
  {
    return try_send_call<ProcMeta>(nullptr, args...);
  }

#ifdef __cpp_exceptions
  template<typename ProcMeta>
  ProcMeta::return_type send_call(const is_xdr_serializable auto &...args)
  {
    rpc_msg error_reply;
    auto ret = try_send_call<ProcMeta>(&error_reply, args...);
    if (!ret) [[unlikely]] {
      auto name = std::format("{}::{}", ProcMeta::version_meta::version_name,
                              ProcMeta::proc_name);
      switch (ret.error().code()) {
      case XdrErrorCode::kRecordTooLarge:
        throw XdrLengthError("{}: {}", name, ret.error());
      case XdrErrorCode::kMessageTooLarge:
        throw XdrBadInput("{}: {}", name, ret.error());
      case XdrErrorCode::kRpcFailed:
        throw XdrCallFailed(std::move(error_reply), std::move(name));
      default:
        throw XdrException("{}: {}", name, ret.error());
      }
    }
    return *std::move(ret);
  }
#endif

  // On kRpcFailed, error_reply receives the decoded rejection header.
  template<typename ProcMeta>
  [[nodiscard]] XdrStatus<typename ProcMeta::return_type>
  try_send_call(rpc_msg *error_reply, const is_xdr_serializable auto &...args)
  {
    // If this fails, you tried to make a blocking RPC call from
    // within a coroutine, which can cause deadlock.
    extern bool in_thread_pool();
    x23assert(!in_thread_pool());

    auto msg = call_msg<ProcMeta>();
    const bool logging = logger_.active();
    Xid xid = logging ? genxid() : 0;
    msg.xid = xid;
    Buf record;
    if (auto status = try_make_record_to(&record, msg, args...); !status)
        [[unlikely]]
      return XdrError{XdrErrorCode::kRecordTooLarge};

    if (record.size() - 4 > max_message_size_) [[unlikely]]
      return XdrError{XdrErrorCode::kMessageTooLarge};

    XdrStatus<typename ProcMeta::return_type> ret;
    std::binary_semaphore done{0};

    write_call(std::move(record), [&](rpc_msg *msg, BufView res) {
      if (!msg) {
        if (logging)
          logger_.log_client_fail(
              xid, std::format("EOF waiting for result of {}::{}",
                               ProcMeta::version_meta::version_name,
                               ProcMeta::proc_name));
        ret = XdrError{XdrErrorCode::kConnectionClosed};
      }
      else if (!rpc_is_success(*msg)) {
        logger_.template log_client<ProcMeta>(*msg);
        if (error_reply)
          *error_reply = std::move(*msg);
        ret = XdrError{XdrErrorCode::kRpcFailed};
      }
      else
#ifdef __cpp_exceptions
        try
#endif
        {
          XdrStatus<void> status;
          if constexpr (std::is_void_v<typename decltype(ret)::value_type>) {
            std::tuple<> empty;
            status = try_deserialize(&empty, res);
          }
          else
            status = try_deserialize(&*ret, res);
          if (!status) {
            if (logging)
              logger_.template log_client<ProcMeta>(
                  *msg, uformat("deserialization error: {}", status.error()));
            ret = status.error();
          }
          else if constexpr (!std::is_void_v<
                                 typename decltype(ret)::value_type>)
            logger_.template log_client<ProcMeta>(*msg, *ret);
        }
#ifdef __cpp_exceptions
        catch (const std::exception &e) {
          // Hand storage exceptions back to the blocked caller.
          if (logging)
            logger_.template log_client<ProcMeta>(
                *msg, uformat("deserializion error: {}", e.what()));
          ret = XdrError{XdrErrorCode::kSystemError};
        }
#endif
      done.release();
    });
    logger_.template log_client<ProcMeta>(msg, std::forward_as_tuple(args...));

    done.acquire();
    return ret;
  }

private:
  SRpcStream(UniqueFd fd, Logger logger, super::BlockingFd ready)
    : super(std::move(fd), ready), logger_(std::move(logger))
  {}
};

template<typename Logger = RpcNoLogger>
typename SRpcStream<Logger>::Configurator
srpc_stream(int fd, Logger logger = {})
{
  auto result = SRpcStream<Logger>::try_make(UniqueFd{fd}, std::move(logger));
  if (!result)
    result.error().raise("srpc_stream");
  return *std::move(result);
}

template<typename Logger = RpcLogger>
inline SRpcStream<Logger>::Configurator
srpc_stream_logged(int fd, int logfd = RpcLogger::default_logfd)
{
  return srpc_stream(fd, Logger(fd, logfd));
}

template<typename Logger>
struct SRpcMulticlient : RefCount, PerCpuSet<RefPtr<SRpcStream<Logger>>, true> {
  using super1 = RefCount;
  using super2 = PerCpuSet<RefPtr<SRpcStream<Logger>>, true>;
  using ClientRef = RefPtr<SRpcMulticlient>;

  template<typename VersMeta>
  requires requires { typename VersMeta::template client<ClientRef>; }
  typename VersMeta::template client<ClientRef> client(VersMeta /*unused*/ = {})
  {
    return typename VersMeta::template client<ClientRef>{ClientRef{*this}};
  }

  template<typename VersMeta> auto try_client(VersMeta /*unused*/ = {})
  {
    return typename VersMeta::template try_client<ClientRef>{ClientRef{*this}};
  }

  template<typename ProcMeta>
  [[nodiscard]] XdrStatus<typename ProcMeta::return_type>
  try_send_call(const is_xdr_serializable auto &...args)
  {
    return this->lookup()->template try_send_call<ProcMeta>(args...);
  }

#ifdef __cpp_exceptions
  template<typename ProcMeta>
  ProcMeta::return_type send_call(const is_xdr_serializable auto &...args)
  {
    return this->lookup()->template send_call<ProcMeta>(args...);
  }
#endif

  static ClientRef make(const struct sockaddr_storage &ss,
                        const CpuMap &map = *llc_map,
                        int logfd = RpcLogger::default_logfd)
  {
    auto result = try_make(ss, map, logfd);
    if (!result)
      result.error().raise("SRpcMulticlient::make({})", HostPort(ss));
    return *std::move(result);
  }

  [[nodiscard]] static std::expected<ClientRef, Errno>
  try_make(const struct sockaddr_storage &ss, const CpuMap &map = *llc_map,
           int logfd = RpcLogger::default_logfd)
  {
    if (!try_check_max_message_size(default_max_message_size))
      return Errno{EINVAL};
    ClientRef ret = *new SRpcMulticlient(map);
    auto status = ret->try_populate(
        [&](const CpuSet &set)
            -> std::expected<typename super2::value_type, Errno> {
          auto conn = tcpconnect(ss);
          if (!conn)
            return conn.error();
          auto logger = RpcLogger::try_make<Logger>(conn->get(), logfd);
          if (!logger)
            return logger.error();
          auto config = SRpcStream<Logger>::try_make(*std::move(conn),
                                                     *std::move(logger));
          if (!config)
            return config.error();
          config->set_affinity(&set);
          return *config->operator->();
        });
    if (!status)
      return status.error();
    return ret;
  }

protected:
  explicit SRpcMulticlient(const CpuMap &map) : super2(map) {}
};

} // namespace x23
