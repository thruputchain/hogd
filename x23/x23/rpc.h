// -*-C++-*-

// This module implements the asynchronous coroutine-based RPC interface.
//
// To make remote procedure calls on a stream socket, you must create
// an RpcStream with one of the two functions rpc_stream or
// rpc_stream_logged.  These functions return a "Configurator" object
// that you can use to register servers or create clients on the
// socket.  You must register servers first before clients, and you
// must destroy the configurator or call go() on it to start listening
// for incoming calls.  (This is to avoid rejecting calls for
// program/versions you are about to register.)
//
// In a .x file, consider a declaration like this:
//
//     program myprog {
//       version myvers {
//         void null(void) = 0;
//         int add1(int) = 1;
//       } = 1;
//     } = 3123123;
//
// To act as a client over a TCP socket fd, you can use the following:
//
// // globally:
// ThreadPool pool;
// CoroPoll cp(pool);
//
//     ...
//     auto cstream = rpc_stream_logged(cp, fd);
//     auto client = ctream->client(myvers{});
//     client.null()(); // First function returns async, second waits for it
//     int two = client.add1(1)();
//
// On the server side, you can run:
//
// ThreadPool pool;
// CoroPoll cp(pool);
//
// struct Impl {
//   using rpc_service = myvers;
//   Async<void> null() { co_return; }
//   Async<std::int32_t> add1(std::int32_t i) { co_return i + 1; }
// };
// Impl impl;    // global implementation of service
//
//     ...
//     rpc_stream_logged(cp, fd)->server(&impl);
//
// You can supply an extra context argument to every server method if
// you supply it as a third argument after the RPC version object:
//
// struct Context { /* ... */ };
// Context context;
//
// struct Impl {
//   using rpc_service = myvers;
//   Async<void> null(Context *c) { co_return; }
//   Async<std::int32_t> add1(std::int32_t i, Context *c) { co_return i + 1; }
// };
// Impl impl;    // global implementation of service
//
//     ...
//     rpc_stream_logged(cp, fd)->server(&impl, myvers{}, &context);
//
// To attach multiple servers:
//
//     rpc_stream_logged(cp, fd)->server(&impl, myvers{}, &context)
//                              ->server(&impl2, myothervers{}, &context);
// or
//     auto conf = rpc_stream_logged(cp, fd);
//     conf->server(&impl, myvers{}, &context);
//     conf->server(&impl2, myothervers{}, &context);
//     conf->go(); // Or let conf go out of scope to start serving
//
// Note rpc_stream and rpc_stream_logged will close the file
// descriptor when is shuts down.  A stream with no clients will close
// when the client closes the socket.  A stream with clients will
// close when the last client has been destroyed.

#pragma once

#include <atomic>
#include <cassert>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <expected>
#include <new>
#include <print>
#include <stop_token>
#include <string>
#include <sys/socket.h>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#include <x23/async.h>
#include <x23/cleanup.h>
#include <x23/corosync.h>
#include <x23/corotrace.h>
#include <x23/cpumap.h>
#include <x23/debug.h>
#include <x23/err.h>
#include <x23/event.h>
#include <x23/fileio.h>
#include <x23/mvar.h>
#include <x23/refcnt.h>
#include <x23/rpc_common.h> // IWYU pragma: export
#include <x23/rpc_msg.hh>
#include <x23/serialize.h>
#include <x23/sockio.h>
#include <x23/threadpool.h>
#include <x23/utility.h>
#include <x23/vec.h>
#include <x23/x23.h>
#include <x23/xidmap.h>

namespace x23 {

struct RpcService {
  virtual ~RpcService() = default;
  virtual std::uint32_t program() const = 0;
  virtual std::uint32_t version() const = 0;
  virtual MaybeAsync<Buf> serve(const rpc_msg &msg, BufViewEnd args) = 0;
  ProgVers getpv() const
  {
    return ProgVers{.prog = program(), .vers = version()};
  }
};

template<typename VersMeta, typename Impl, typename Logger = RpcNoLogger,
         typename... ExtraArgs>
struct RpcDispatcher : RpcService {
  using version_meta = VersMeta;
  Impl impl_;
  [[no_unique_address]] Logger logger_;
  [[no_unique_address]] std::tuple<ExtraArgs...> ea_;

  RpcDispatcher(Impl impl, Logger log, ExtraArgs... ea)
    : impl_(std::move(impl)), logger_(log), ea_(std::move(ea)...)
  {}

  std::uint32_t program() const final { return version_meta::program; }
  std::uint32_t version() const final { return version_meta::version; }

  MaybeAsync<Buf> serve(const rpc_msg &msg, BufViewEnd argdata) override
  {
    using enum msg_type;
    x23assert(msg.body.mtype() == CALL && msg.body.cbody().rpcvers == 2 &&
              msg.body.cbody().prog == program() &&
              msg.body.cbody().vers == version());
    return with_proc_meta<version_meta, MaybeAsync<Buf>>(
        msg.body.cbody().proc, [&]<typename ProcMeta>() -> MaybeAsync<Buf> {
          if constexpr (std::is_void_v<ProcMeta>)
            return proc_unavail(msg);
          else
            return ProcHandler<ProcMeta>{*this, msg}(argdata);
        });
  }

private:
  Buf proc_unavail(const rpc_msg &callmsg)
  {
    using enum accept_stat;
    rpc_msg err{.xid = callmsg.xid};
    msg_set_reply_stat(&err, PROC_UNAVAIL);
    logger_.template log_server<VersMeta>(callmsg);
    logger_.template log_server<VersMeta>(err);
    Buf ret;
    detail::make_error_record_to(&ret, err);
    return ret;
  }

  template<typename ProcMeta> struct ProcHandler {
    using arg_type = ProcMeta::arg_type;
    using return_type = ProcMeta::return_type;

    RpcDispatcher &d_;
    std::uint32_t xid_;
    const rpc_msg *callmsg_{};

    ProcHandler(RpcDispatcher &d, const rpc_msg &callmsg)
      : d_(d), xid_(callmsg.xid), callmsg_(&callmsg)
    {}

    using enum accept_stat;

    MaybeAsync<Buf> operator()(BufViewEnd argbytes)
#ifdef __cpp_exceptions
    try
#endif
    {
      arg_type args;
      if (auto status = try_deserialize(&args, argbytes); !status)
        return error(status.error());
      d_.logger_.template log_server<ProcMeta>(*callmsg_, args);
      // Argument errors retain callmsg_; handler failures do not. The
      // reader's call message does not outlive coroutine suspension.
      callmsg_ = nullptr;
      // NOLINTNEXTLINE(readability-identifier-naming)
      constexpr bool returns_void = std::is_void_v<return_type>;
      using dispatch_t = decltype(dispatch(std::move(args)));
      rpc_msg rmsg{.xid = xid_};
      msg_set_reply_stat(&rmsg, SUCCESS);

      if constexpr (!is_awaitable<dispatch_t>) {
        if constexpr (std::same_as<std::remove_cvref_t<dispatch_t>,
                                   XdrStatus<return_type>>) {
          return checked_result(rmsg, dispatch(std::move(args)));
        }
        else if constexpr (returns_void) {
          dispatch(std::move(args));
          d_.logger_.template log_server<ProcMeta>(rmsg);
          return result(rmsg);
        }
        else {
          // res outlives serialization, so a reply may borrow bytes it guards.
          static_assert(serializes_like<dispatch_t, return_type>);
          decltype(auto) res = dispatch(std::move(args));
          d_.logger_.template log_server<ProcMeta>(rmsg, res);
          return result(rmsg, res);
        }
      }
      else {
        auto awaitable = dispatch(std::move(args));
        decltype(auto) awaiter = detail::get_awaiter(awaitable);
        constexpr bool returns_status =
            std::same_as<std::remove_cvref_t<decltype(awaiter.await_resume())>,
                         XdrStatus<return_type>>;
        if (awaiter.await_ready()) {
          if constexpr (returns_status) {
            return checked_result(rmsg, awaiter.await_resume());
          }
          else if constexpr (returns_void) {
            awaiter.await_resume();
            d_.logger_.template log_server<ProcMeta>(rmsg);
            return result(rmsg);
          }
          else {
            serializes_like<return_type> auto res = awaiter.await_resume();
            d_.logger_.template log_server<ProcMeta>(rmsg, res);
            return result(rmsg, res);
          }
        }

        // Dispatch returned something awaitable and it's not ready,
        // so here we actually need to allocate a new coroutine frame.
        return [](ProcHandler self /* copy *this into coroutine */,
                  auto awaitable) noexcept -> Async<Buf> {
#ifdef __cpp_exceptions
          try
#endif
          {
            rpc_msg rmsg{.xid = self.xid_};
            msg_set_reply_stat(&rmsg, SUCCESS);
            if constexpr (returns_status) {
              auto res = co_await awaitable;
              co_return self.checked_result(rmsg, res);
            }
            else if constexpr (returns_void) {
              co_await awaitable;
              self.d_.logger_.template log_server<ProcMeta>(rmsg);
              co_return self.result(rmsg);
            }
            else {
              serializes_like<return_type> auto res = co_await awaitable;
              self.d_.logger_.template log_server<ProcMeta>(rmsg, res);
              co_return self.result(rmsg, res);
            }
          }
#ifdef __cpp_exceptions
          catch (const std::exception &e) {
            co_return self.error(e.what());
          }
#endif
        }(*this, std::move(awaitable));
      }
    }
#ifdef __cpp_exceptions
    catch (std::exception &e) {
      return error(e.what());
    }
#endif

    decltype(auto) dispatch(arg_type &&args)
    {
      return std::apply(
          [&](auto &...ea) {
            return ProcMeta::dispatch(*d_.impl_, std::move(args), ea...);
          },
          d_.ea_);
    }

    Buf checked_result(const rpc_msg &rmsg,
                       const XdrStatus<return_type> &res) const
    {
      if (!res)
        return error(res.error());
      if constexpr (std::is_void_v<return_type>) {
        d_.logger_.template log_server<ProcMeta>(rmsg);
        return result(rmsg);
      }
      else {
        d_.logger_.template log_server<ProcMeta>(rmsg, *res);
        return result(rmsg, *res);
      }
    }

    Buf result(const rpc_msg &rmsg,
               const is_xdr_serializable auto &...res) const
    {
      Buf ret;
      if (auto status = try_make_record_to(&ret, rmsg, res...); !status)
          [[unlikely]]
        ret = error(status.error());
      return ret;
    }
    Buf error(const auto &message) const
    {
      rpc_msg rmsg{.xid = xid_};
      if (callmsg_) {
        msg_set_reply_stat(&rmsg, GARBAGE_ARGS);
        if constexpr (!std::same_as<Logger, RpcNoLogger>) {
          d_.logger_.template log_server<ProcMeta>(*callmsg_);
          d_.logger_.template log_server<ProcMeta>(
              rmsg, uformat(" deserialization error: {}", message));
        }
      }
      else {
        msg_set_reply_stat(&rmsg, SYSTEM_ERR);
        std::println(stderr, "{}::{}: {}", ProcMeta::version_meta::version_name,
                     ProcMeta::proc_name, message);
        if constexpr (!std::same_as<Logger, RpcNoLogger>)
          d_.logger_.template log_server<ProcMeta>(rmsg,
                                                   uformat(" {}", message));
      }
      Buf ret;
      detail::make_error_record_to(&ret, rmsg);
      return ret;
    }
  };
};

template<typename T, typename VersMeta, typename... ExtraArgs>
concept implements_async_rpc =
    implements_rpc<T, VersMeta, MaybeAsync, ExtraArgs...>;

namespace detail {

// Reference-counted block of received bytes, which live directly
// after the object.  Records are parsed in place, and replies keep
// the chunk alive through a RecordRef.
class RecvChunk : public RefCount {
public:
  static constexpr bool kAllowRefPtrConversion = true;

  static RefPtr<RecvChunk> make(size_t capacity)
  {
    static_assert(alignof(RecvChunk) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);
    return *new (::operator new(sizeof(RecvChunk) + capacity))
        RecvChunk(capacity);
  }

  std::uint8_t *data() noexcept
  {
    return reinterpret_cast<std::uint8_t *>(this + 1);
  }
  size_t capacity() const noexcept { return capacity_; }

  // True when the caller's reference is the only one.  Only the
  // reader hands out references, so once it sees this it may
  // overwrite the chunk's contents.
  bool unique() const noexcept { return refcount() == 1; }

private:
  size_t capacity_;

  explicit RecvChunk(size_t capacity) noexcept : capacity_(capacity) {}
  ~RecvChunk() = default;
  // Hides RefCount::finalize(), which would delete an object that
  // make() did not allocate with a plain new expression.
  void finalize() noexcept
  {
    this->~RecvChunk();
    ::operator delete(this);
  }

  friend class x23::RefCount;
};

// The bytes of one received record (without the record marker), plus
// a reference to the chunk that holds them.  An empty RecordRef
// signals that the stream failed.
class RecordRef {
public:
  RecordRef() noexcept = default;
  RecordRef(RefPtr<RecvChunk> chunk, BufView bytes) noexcept
    : chunk_(std::move(chunk)), bytes_(bytes)
  {}

  bool empty() const noexcept { return bytes_.empty(); }
  // Not a BufViewEnd: the reader may be filling the rest of the chunk
  // from another thread, so nothing past the record may be read.
  BufView bytes() const noexcept { return bytes_; }

private:
  RefPtr<RecvChunk> chunk_{nullptr};
  BufView bytes_;
};

// Reader input buffer: bytes [rpos_, wpos_) are received but not yet
// consumed.  Bytes below wpos_ may only be overwritten while the
// reader holds the sole reference to the chunk.  There is no chunk
// until the first make_room().  Defined here only so that tests can
// exercise it directly.
class RecvBuf {
public:
  // Chunks are sized so that the whole allocation is 64KiB, unless a
  // single record needs more.
  static constexpr size_t kChunkSize = 0x10000 - sizeof(RecvChunk);
  // Rewind or replace the chunk rather than read less than this into
  // its tail.
  static constexpr size_t kMinRead = 0x1000;

  const RefPtr<RecvChunk> &chunk() const noexcept { return chunk_; }
  size_t nbuffered() const noexcept { return wpos_ - rpos_; }
  const std::uint8_t *rptr() const noexcept { return chunk_->data() + rpos_; }
  void consume(size_t n) noexcept { rpos_ += n; }

  std::uint8_t *wptr() noexcept { return chunk_->data() + wpos_; }
  size_t space() const noexcept { return chunk_->capacity() - wpos_; }
  void commit(size_t n) noexcept { wpos_ += n; }
  // End of the bytes received, which may be read beyond a record.
  const std::uint8_t *bufend() const noexcept { return chunk_->data() + wpos_; }

  // Ensure space() >= more, keeping the partial record at rptr()
  // contiguous.  Retains capacity and reuses the chunk once no reply
  // still references it.
  void make_room(size_t more);

private:
  RefPtr<RecvChunk> chunk_{nullptr};
  size_t rpos_{0};
  size_t wpos_{0};
};

class RpcStreamImpl : public RefCount {
public:
  static constexpr bool kAllowRefPtrConversion = true;
  size_t max_message_size = default_max_message_size;
  RefPtr<CoroPoll> cp_;

  void fail();
  int get_fd() const { return fd_.get(); }

protected:
  UniqueFd fd_;
  std::stop_source ss_;
  std::atomic<unsigned> nclients_{0};
  SrvMap<RpcService> srvmap_;

  RpcStreamImpl(CoroPoll &cp, UniqueFd fd);
  virtual ~RpcStreamImpl();
  [[nodiscard, gnu::always_inline]] XdrStatus<std::uint32_t>
  gen_call_xid(Awaitable<RecordRef> &a)
  {
    auto cs = cstate_.take();
    if (ss_.stop_requested()) [[unlikely]]
      return XdrError{XdrErrorCode::kConnectionClosed};
    return cs->xidmap_.insert(a);
  }
  Detached reader(SLOC_DECL0);
  virtual void log_message(std::string msg) = 0;

private:
  struct ClientState {
    XidMap<CpuHinted<CoroCB<RecordRef>>> xidmap_;
  };
  MVar<ClientState> cstate_;

  void send_msg(const rpc_msg &msg)
  {
    Buf record;
    detail::make_error_record_to(&record, msg);
    cp_->awrite(fd_, std::move(record));
  }

  friend class RefCount;
};
} // namespace detail

template<typename Logger = RpcNoLogger>
struct RpcStream : public detail::RpcStreamImpl {
  using super = detail::RpcStreamImpl;

  Logger logger_;
  bool reader_running_{false};

  struct ClientRef : RefPtr<RpcStream> {
    using super = RefPtr<RpcStream>;
    using super::get;
    ClientRef(RpcStream &s) : super(s)
    {
      get()->nclients_.fetch_add(1, std::memory_order_relaxed);
    }
    ClientRef(const ClientRef &s) : super(s)
    {
      get()->nclients_.fetch_add(1, std::memory_order_relaxed);
    }
    ~ClientRef()
    {
      if (get()->nclients_.fetch_sub(1, std::memory_order_relaxed) == 1)
        get()->fail();
    }
  };

  template<typename VersMeta>
  requires requires { typename VersMeta::template client<ClientRef>; }
  typename VersMeta::template client<ClientRef> client(VersMeta /*unused*/ = {})
  {
    check_max_message_size(max_message_size);
    go();
    return typename VersMeta::template client<ClientRef>{ClientRef{*this}};
  }

  template<typename VersMeta>
  [[nodiscard]] XdrStatus<typename VersMeta::template try_client<ClientRef>>
  try_client(VersMeta /*unused*/ = {})
  {
    if (auto status = try_check_max_message_size(max_message_size); !status)
      return status.error();
    go();
    return XdrStatus<typename VersMeta::template try_client<ClientRef>>{
        std::in_place, *this};
  }

  template<typename Server,
           typename VersMeta = typename std::remove_cvref_t<
               decltype(*declval<Server>())>::rpc_service,
           typename... ExtraArgs>
  requires implements_async_rpc<Server, VersMeta, ExtraArgs...>
  RpcStream *server(Server srvr, VersMeta /*unused*/ = {},
                    ExtraArgs &&...extra_args)
  {
    auto dispatch =
        new RpcDispatcher<VersMeta, Server, Logger, std::decay_t<ExtraArgs>...>(
            std::move(srvr), logger_, std::forward<ExtraArgs>(extra_args)...);
    srvmap_.emplace(dispatch->getpv(), dispatch);
    logger_.log_message("serving {}", VersMeta::version_name);
    return this;
  }
  template<typename VersMeta, typename Server, typename... ExtraArgs>
  requires implements_async_rpc<Server, VersMeta, ExtraArgs...>
  RpcStream *server(Server srvr, ExtraArgs &&...ea)
  {
    return server<Server, VersMeta, ExtraArgs...>(std::move(srvr), {},
                                                  std::forward<ExtraArgs>(
                                                      ea)...);
  }

  void go()
  {
    if (!reader_running_) {
      reader_running_ = true;
      reader();
    }
  }

  struct Configurator : public RefPtr<RpcStream> {
    using super = RefPtr<RpcStream>;
    using super::get;

    Configurator(RpcStream &s) noexcept : super(s) {}
    Configurator(Configurator &&) noexcept = default;
    Configurator(const Configurator &) = delete;
    ~Configurator()
    {
      if (RpcStream *s = get())
        s->go();
    }
  };

  template<typename ProcMeta>
  Async<XdrStatus<typename ProcMeta::return_type>>
  try_send_call(const is_xdr_serializable auto &...args)
  {
    return try_send_call<ProcMeta>(nullptr, args...);
  }

  // On kRpcFailed, error_reply receives the rejection header. It must
  // remain alive until the call completes.
  template<typename ProcMeta>
  Async<XdrStatus<typename ProcMeta::return_type>>
  try_send_call(rpc_msg *error_reply, const is_xdr_serializable auto &...args)
  {
    auto msg = call_msg<ProcMeta>();
    Buf record;
    if (auto status = try_make_record_to(&record, msg, args...); !status)
        [[unlikely]]
      co_return XdrError{XdrErrorCode::kRecordTooLarge};

    if (record.size() - 4 > max_message_size) [[unlikely]]
      co_return XdrError{XdrErrorCode::kMessageTooLarge};

    // Register the call only after serialization succeeds.
    Awaitable<detail::RecordRef> a;
    auto xid = gen_call_xid(a);
    if (!xid) [[unlikely]]
      co_return xid.error();
    putbe(record.data() + 4, msg.xid = *xid);

    logger_.template log_client<ProcMeta>(msg, std::forward_as_tuple(args...));
    cp_->awrite(fd_, std::move(record));

    // The reply stays in the reader's chunk, which rbuf keeps alive.
    detail::RecordRef rbuf;
    BufView rv;
#ifdef __cpp_exceptions
    try
#endif
    {
      rbuf = co_await a;
      if (rbuf.empty())
        co_return XdrError{XdrErrorCode::kConnectionClosed};
      auto used = try_deserialize_from(&msg, rbuf.bytes());
      if (!used)
        co_return used.error();
      rv = rbuf.bytes().subspan(*used);
    }
#ifdef __cpp_exceptions
    catch (const std::exception &e) {
      logger_.log_client_fail(msg.xid, e.what());
      co_return XdrError{XdrErrorCode::kSystemError};
    }
#endif

    if (!rpc_is_success(msg)) {
      logger_.template log_client<ProcMeta>(msg);
      if (error_reply)
        *error_reply = std::move(msg);
      co_return XdrError{XdrErrorCode::kRpcFailed};
    }

    typename ProcMeta::return_wire_type ret;
#ifdef __cpp_exceptions
    try
#endif
    {
      if (auto status = try_deserialize(&ret, rv); !status) {
        if constexpr (!std::same_as<Logger, RpcNoLogger>)
          logger_.template log_client<ProcMeta>(
              msg, uformat(" deserialization error in {}: {}",
                           ProcMeta::proc_name, status.error()));
        co_return status.error();
      }
    }
#ifdef __cpp_exceptions
    catch (const std::exception &e) {
      // Match reply-header decoding when storage allocation fails.
      if constexpr (!std::same_as<Logger, RpcNoLogger>)
        logger_.template log_client<ProcMeta>(
            msg, uformat(" deserialization error in {}: {}",
                         ProcMeta::proc_name, e.what()));
      co_return XdrError{XdrErrorCode::kSystemError};
    }
#endif

    logger_.template log_client<ProcMeta>(msg, ret);
    if constexpr (std::is_void_v<typename ProcMeta::return_type>)
      co_return XdrStatus<void>{};
    else
      co_return ret;
  }

#ifdef __cpp_exceptions
  template<typename ProcMeta>
  Async<typename ProcMeta::return_type>
  send_call(const is_xdr_serializable auto &...args)
  {
    rpc_msg error_reply;
    auto result = co_await try_send_call<ProcMeta>(&error_reply, args...);
    if (!result) [[unlikely]] {
      auto error = result.error();
      switch (error.code()) {
      case XdrErrorCode::kRecordTooLarge:
        throw XdrLengthError("{}: {}", ProcMeta::proc_name, error);
      case XdrErrorCode::kMessageTooLarge:
        throw XdrBadInput("{}: {}", ProcMeta::proc_name, error);
      case XdrErrorCode::kRpcFailed:
        throw XdrCallFailed(std::move(error_reply), ProcMeta::proc_name);
      case XdrErrorCode::kConnectionClosed:
      case XdrErrorCode::kSystemError:
        throw XdrException("{}: {}", ProcMeta::proc_name, error);
      case XdrErrorCode::kRecursionLimit:
        throw XdrBadInput("x23::Deserializer: exceeded recursion limit of {}",
                          deserialization_recursion_limit);
      default:
        throw XdrBadInput("x23::Deserializer: {}", error);
      }
    }
    if constexpr (std::is_void_v<typename ProcMeta::return_type>)
      co_return;
    else
      co_return *std::move(result);
  }
#endif

  [[nodiscard]] static std::expected<Configurator, Errno>
  try_make(CoroPoll &cp, UniqueFd fd, Logger logger = {})
  {
    if (auto err = try_set_nonblock(fd))
      return std::unexpected{err};
    return std::expected<Configurator, Errno>{
        std::in_place, *new RpcStream(cp, std::move(fd), std::move(logger))};
  }

  static Configurator make(CoroPoll &cp, UniqueFd fd, Logger logger = {})
  {
    auto result = try_make(cp, std::move(fd), std::move(logger));
    if (!result)
      result.error().raise("RpcStream::make");
    return *std::move(result);
  }

  // NOLINTNEXTLINE(portability-template-virtual-member-function)
  void log_message(std::string msg) override { logger_.log_message("{}", msg); }

private:
  RpcStream(CoroPoll &cp, UniqueFd fd, Logger logger)
    : super(cp, std::move(fd)), logger_(std::move(logger))
  {}
};

// The return type of RpcStream<Logger>::client<VersMeta>, for
// situations where you cannot use auto.
template<typename VersMeta, typename Logger = RpcNoLogger,
         typename... ExtraArgs>
using RpcClient =
    VersMeta::template client<typename RpcStream<Logger>::ClientRef,
                              ExtraArgs...>;

template<typename Logger>
struct RpcMulticlient : RefCount,
                        PerCpuSet<typename RpcStream<Logger>::ClientRef, true> {
  using super1 = RefCount;
  using super2 = PerCpuSet<typename RpcStream<Logger>::ClientRef, true>;
  using ClientRef = RefPtr<RpcMulticlient>;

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
  Async<XdrStatus<typename ProcMeta::return_type>>
  try_send_call(const is_xdr_serializable auto &...args)
  {
    return this->lookup()->template try_send_call<ProcMeta>(args...);
  }

#ifdef __cpp_exceptions
  template<typename ProcMeta>
  Async<typename ProcMeta::return_type>
  send_call(const is_xdr_serializable auto &...args)
  {
    return this->lookup()->template send_call<ProcMeta>(args...);
  }
#endif

  static ClientRef make(CoroPoll &cp, const struct sockaddr_storage &ss,
                        const CpuMap &map = *llc_map,
                        int logfd = RpcLogger::default_logfd,
                        size_t max_message_size = default_max_message_size)
  {
    auto result = try_make(cp, ss, map, logfd, max_message_size);
    if (!result)
      result.error().raise("RpcMulticlient::make({})", HostPort(ss));
    return *std::move(result);
  }

  [[nodiscard]] static std::expected<ClientRef, Errno>
  try_make(CoroPoll &cp, const struct sockaddr_storage &ss,
           const CpuMap &map = *llc_map, int logfd = RpcLogger::default_logfd,
           size_t max_message_size = default_max_message_size)
  {
    if (!try_check_max_message_size(max_message_size))
      return Errno{EINVAL};
    ClientRef ret = *new RpcMulticlient(map);
    auto status = ret->try_populate(
        [&](const CpuSet & /*unused*/)
            -> std::expected<typename super2::value_type, Errno> {
          auto conn = tcpconnect(ss);
          if (!conn)
            return conn.error();
          auto logger = RpcLogger::try_make<Logger>(conn->get(), logfd);
          if (!logger)
            return logger.error();
          auto config = RpcStream<Logger>::try_make(cp, *std::move(conn),
                                                    *std::move(logger));
          if (!config)
            return config.error();
          (*config)->max_message_size = max_message_size;
          return **config;
        });
    if (!status)
      return status.error();
    return ret;
  }

protected:
  explicit RpcMulticlient(const CpuMap &map) : super2(map) {}
};

// Create an RPC Stream attached to a file descriptor.  Returns a
// Configurator object with which you can add servers and create
// clients, e.g.,
//
//     auto conf = rpc_stream(cp, fd);
//     conf.server(&impl, myvers{});
//     myvers::client c = conf.client(myvers{});
//
// The RpcStream will close file descriptor fd.
template<typename Logger = RpcNoLogger>
typename RpcStream<Logger>::Configurator
rpc_stream(CoroPoll &cp, int fd, Logger logger = {})
{
  return RpcStream<Logger>::make(cp, UniqueFd{fd}, std::move(logger));
}

// Like rpc_stream, but creates a logging RpcStream.  The third
// argument, logfd, is where to write a plain text transcript of calls
// and replies.  When selecting whether to log at runtime, you can
// pass logfd = -1 to suppress logging and most of the logging
// overhead.
template<typename Logger = RpcLogger>
inline RpcStream<Logger>::Configurator
rpc_stream_logged(CoroPoll &cp, int fd, int logfd = RpcLogger::default_logfd)
{
  return RpcStream<Logger>::make(cp, UniqueFd{fd}, Logger(fd, logfd));
}

inline void
start_listening(CoroPoll &cp, UniqueFd &lfd, auto cb)
{
  [&cp, lfd = std::move(lfd),
   cb = std::move(cb)](this auto /*copy*/) -> Detached {
    Defer _resetfd{[&lfd, &cp] { cp.reset(lfd); }};
    while (auto c = co_await (cp.accept(lfd))) {
      UniqueFd fd{*c};
      auto err = server_trace().try_with_logger(fd, [&](auto logger) -> Errno {
        auto stream = RpcStream<decltype(logger)>::try_make(cp, std::move(fd),
                                                            std::move(logger));
        if (!stream)
          return stream.error();
        std::invoke(cb, *std::move(stream));
        return 0;
      });
      if (err) [[unlikely]]
        debug("start_listening: {}", err);
    }
  }();
}
// Listen on a TCP port, and for each incoming connection invoke a
// callback with a new configurator.  Sets logging based on the
// X23SERVER_TRACE_progname or X23SERVER_TRACE environment variable.
// See RpcTraceMode::getenv for a description of this environment
// variable.
//
// Returns a pair consisting of the port number on which it is
// listening and the listening file descriptor.  The only reasonable
// thing to do for the listening file descriptor is to poison it when
// you want to shut the server down, i.e.:
//
//   auto [port, fd] = tcp_rpc_server(cp, 0, [](auto c) {
//        c->server(&impl, myvers{});
//     });
//
//   // ...
//   // later on to shut down server
//   cp.poison(fd);
[[nodiscard]] std::expected<std::pair<uint16_t, BorrowedFd>, Errno>
try_tcp_rpc_server(CoroPoll &cp, uint16_t port, auto cb, int backlog = -1)
    requires std::invocable<decltype(cb), RpcStream<RpcNoLogger>::Configurator>
{
  if (backlog < 0)
    backlog = 5 + cp.pool_.nthreads_;
  auto lfd = try_tcplisten(port, backlog);
  if (!lfd)
    return lfd.error();
  if (port == 0) {
    sockaddr_storage bound;
    if (auto err = try_local_addr_to(&bound, *lfd))
      return err;
    auto actual = try_get_port(bound);
    if (!actual)
      return actual.error();
    port = *actual;
  }
  BorrowedFd rawfd = *lfd;
  start_listening(cp, *lfd, std::move(cb));
  return std::pair{port, rawfd};
}

[[nodiscard]] std::expected<std::pair<uint16_t, BorrowedFd>, Errno>
try_tcp_rpc_server(CoroPoll &cp, const sockaddr_storage &bind_addr, auto cb,
                   int backlog = -1)
    requires std::invocable<decltype(cb), RpcStream<RpcNoLogger>::Configurator>
{
  if (backlog < 0)
    backlog = 5 + cp.pool_.nthreads_;
  auto lfd = try_tcplisten(bind_addr, backlog);
  if (!lfd)
    return lfd.error();
  sockaddr_storage bound;
  if (auto err = try_local_addr_to(&bound, *lfd))
    return err;
  auto port = try_get_port(bound);
  if (!port)
    return port.error();
  BorrowedFd rawfd = *lfd;
  start_listening(cp, *lfd, std::move(cb));
  return std::pair{*port, rawfd};
}

// Returns setup errors, otherwise waits until the listener stops.
[[nodiscard]] Errno
try_tcp_rpc_server_wait(CoroPoll &cp, uint16_t port, auto cb, int backlog = -1)
    requires std::invocable<decltype(cb), RpcStream<RpcNoLogger>::Configurator>
{
  DestroyInhibit di;
  auto result = try_tcp_rpc_server(
      cp, port,
      [cb = std::move(cb), _di = RefPtr(di)](auto configurator) {
        std::invoke(cb, std::move(configurator));
      },
      backlog);
  if (!result)
    return result.error();
  di.destroy_wait();
  return 0;
}

[[nodiscard]] Errno
try_tcp_rpc_server_wait(CoroPoll &cp, const sockaddr_storage &bind_addr,
                        auto cb, int backlog = -1)
    requires std::invocable<decltype(cb), RpcStream<RpcNoLogger>::Configurator>
{
  DestroyInhibit di;
  auto result = try_tcp_rpc_server(
      cp, bind_addr,
      [cb = std::move(cb), _di = RefPtr(di)](auto configurator) {
        std::invoke(cb, std::move(configurator));
      },
      backlog);
  if (!result)
    return result.error();
  di.destroy_wait();
  return 0;
}

std::pair<uint16_t, BorrowedFd>
tcp_rpc_server(CoroPoll &cp, uint16_t port, auto cb, int backlog = -1)
    requires std::invocable<decltype(cb), RpcStream<RpcNoLogger>::Configurator>
{
  auto result = try_tcp_rpc_server(cp, port, std::move(cb), backlog);
  if (!result)
    result.error().raise("tcp_rpc_server");
  return *result;
}

std::pair<uint16_t, BorrowedFd>
tcp_rpc_server(CoroPoll &cp, const sockaddr_storage &bind_addr, auto cb,
               int backlog = -1)
    requires std::invocable<decltype(cb), RpcStream<RpcNoLogger>::Configurator>
{
  auto result = try_tcp_rpc_server(cp, bind_addr, std::move(cb), backlog);
  if (!result)
    result.error().raise("tcp_rpc_server");
  return *result;
}

// Similar to tcp_rpc_server, but waits until the listener stops.
void
tcp_rpc_server_wait(CoroPoll &cp, uint16_t port, auto cb, int backlog = -1)
    requires std::invocable<decltype(cb), RpcStream<RpcNoLogger>::Configurator>
{
  if (auto err = try_tcp_rpc_server_wait(cp, port, std::move(cb), backlog))
    err.raise("tcp_rpc_server_wait");
}

void
tcp_rpc_server_wait(CoroPoll &cp, const sockaddr_storage &bind_addr, auto cb,
                    int backlog = -1)
    requires std::invocable<decltype(cb), RpcStream<RpcNoLogger>::Configurator>
{
  if (auto err = try_tcp_rpc_server_wait(cp, bind_addr, std::move(cb), backlog))
    err.raise("tcp_rpc_server_wait");
}

} // namespace x23
