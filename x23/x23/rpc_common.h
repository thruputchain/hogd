// -*-C++-*-

// Common types used by both synchronous and asynchronous RPC.

#pragma once

#include <cassert>
#include <chrono>
#include <compare>
#include <concepts>
#include <cstdint>
#include <expected>
#include <format>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include <x23/cleanup.h>
#include <x23/debug.h>
#include <x23/format.h>
#include <x23/nodestroy.h>
#include <x23/rpc_msg.hh>
#include <x23/serialize.h>
#include <x23/sockio.h>
#include <x23/utility.h>
#include <x23/vec.h>
#include <x23/x23.h>

namespace x23 {

struct XdrCallFailed : XdrException {
  using enum msg_type;
  rpc_msg m_;
  XdrCallFailed(const rpc_msg &m, std::string prefix = {})
    : XdrException(make_message(m, std::move(prefix))), m_(m)
  {}
  XdrCallFailed(rpc_msg &&m, std::string prefix = {})
    : XdrException(make_message(m, std::move(prefix))), m_(std::move(m))
  {}

  static std::string make_message(const rpc_msg &m, std::string ret)
  {
    if (!ret.empty())
      ret += ": ";
    using enum reply_stat;
    x23assert(m.body.mtype() == REPLY);
    if (m.body.rbody().stat() == MSG_ACCEPTED) {
      auto stat = m.body.rbody().areply().reply_data.stat();
      ret += std::format("RPC call failed ({})", stat);
    }
    else {
      auto stat = m.body.rbody().rreply().stat();
      ret += std::format("RPC call rejected ({})", stat);
    }
    return ret;
  }
};

template<typename ProcMeta>
inline rpc_msg
call_msg()
{
  using enum msg_type;
  using enum auth_flavor;
  rpc_msg msg{};
  msg.body.mtype(CALL);
  msg.body.cbody().rpcvers = 2;
  msg.body.cbody().prog = ProcMeta::version_meta::program;
  msg.body.cbody().vers = ProcMeta::version_meta::version;
  msg.body.cbody().proc = ProcMeta::proc;
  msg.body.cbody().cred.flavor = AUTH_NONE;
  msg.body.cbody().verf.flavor = AUTH_NONE;
  return msg;
}

inline void
msg_set_reply_stat(rpc_msg *msg, accept_stat stat)
{
  using enum msg_type;
  using enum reply_stat;
  msg->body.mtype(REPLY);
  msg->body.rbody().stat(MSG_ACCEPTED);
  msg->body.rbody().areply().reply_data.stat(stat);
}
inline void
msg_set_reply_stat(rpc_msg *msg, reject_stat stat)
{
  using enum reply_stat;
  using enum reject_stat;
  using enum msg_type;
  msg->body.mtype(REPLY);
  msg->body.rbody().stat(MSG_DENIED);
  msg->body.rbody().rreply().stat(stat);
  if (stat == RPC_MISMATCH)
    msg->body.rbody().rreply().mismatch_info().low =
        msg->body.rbody().rreply().mismatch_info().high = 2;
}
inline void
msg_set_reply_stat(rpc_msg *msg, auth_stat stat)
{
  using enum reject_stat;
  msg_set_reply_stat(msg, AUTH_ERROR);
  msg->body.rbody().rreply().rj_why() = stat;
}

std::string msg_show_stat(const rpc_msg &msg);

// An ONC RPC record marker is a 32-bit big-endian word whose high bit flags
// the final fragment, leaving 31 bits for the fragment payload length.  A
// single-fragment record therefore cannot carry more than this many payload
// bytes.
constexpr inline size_t kMaxRecordPayloadSize = 0x7fffffffUZ;

// The high bit of a record marker, set on a record's final fragment.
constexpr inline std::uint32_t kLastFragment = 0x8000'0000U;

// Reject a message-size cap that a single-fragment record marker cannot
// represent.  Checked once when a stream/client is created (not on the hot
// path) so an unsupported cap fails loudly at setup rather than silently
// truncating a record marker at send time.
[[nodiscard]] inline XdrStatus<void>
try_check_max_message_size(size_t max_message_size)
{
  if (max_message_size > kMaxRecordPayloadSize) [[unlikely]]
    return XdrError{XdrErrorCode::kRecordTooLarge};
  return {};
}

#ifdef __cpp_exceptions
inline void
check_max_message_size(size_t max_message_size)
{
  if (!try_check_max_message_size(max_message_size)) [[unlikely]]
    throw XdrBadInput("max_message_size {} exceeds ONC RPC single-fragment "
                      "record limit {}",
                      max_message_size, kMaxRecordPayloadSize);
}
#endif

// Append one record; length errors leave the destination unchanged.
template<size_t N, is_xdr_serializable... X>
[[nodiscard, gnu::always_inline]] inline XdrStatus<void>
try_make_record_to(Vec<uint8_t, N> *bufp, const rpc_msg &msg, const X &...x)
{
  size_t old_size = bufp->size();
  if (auto status =
          try_serialize_to<N, kMaxRecordPayloadSize + sizeof(uint32_t)>(
              bufp, std::uint32_t{}, msg, x...);
      !status) [[unlikely]]
    return status;
  putbe<std::uint32_t>(bufp->data() + old_size,
                       kLastFragment | (bufp->size() - old_size - 4));
  return {};
}

namespace detail {
// Error replies have only bounded header fields and always fit one record.
void make_error_record_to(Buf *bufp, const rpc_msg &msg);
} // namespace detail

inline bool
rpc_is_success(const rpc_msg &m)
{
  using enum accept_stat;
  using enum reply_stat;
  using enum msg_type;
  return m.body.mtype() == REPLY && m.body.rbody().stat() == MSG_ACCEPTED &&
         m.body.rbody().areply().reply_data.stat() == SUCCESS;
}

struct ProgVers {
  std::uint32_t prog;
  std::uint32_t vers;
  friend bool operator==(ProgVers, ProgVers) = default;
  friend std::strong_ordering operator<=>(ProgVers, ProgVers) = default;
};

template<typename T>
struct SrvMap : public std::map<ProgVers, std::unique_ptr<T>> {
  using super = std::map<ProgVers, std::unique_ptr<T>>;
  T *lookup(const rpc_msg &msg, rpc_msg *err) const
  {
    using enum accept_stat;
    using enum reject_stat;
    err->xid = msg.xid;
    if (msg.body.cbody().rpcvers != 2) [[unlikely]] {
      msg_set_reply_stat(err, RPC_MISMATCH);
      return nullptr;
    }

    ProgVers pv{.prog = msg.body.cbody().prog, .vers = msg.body.cbody().vers};
    auto it = super::find(pv);
    if (it != super::end())
      return it->second.get();

    it = super::lower_bound(ProgVers{.prog = pv.prog, .vers = 0});
    if (it == super::end() || it->first.prog != pv.prog)
      msg_set_reply_stat(err, PROG_UNAVAIL);
    else {
      msg_set_reply_stat(err, PROG_MISMATCH);
      auto &mmi = err->body.rbody().areply().reply_data.mismatch_info();
      mmi.low = it->first.vers;
      it = super::upper_bound(ProgVers{.prog = pv.prog, .vers = 0xffffffff});
      mmi.high = (--it)->first.vers;
    }
    return nullptr;
  }
  T *lookup(rpc_msg *msgerr) const { return lookup(*msgerr, msgerr); }
};

// Invoke f<Vers::proc_meta<procno>> if such a type exists, otherwise
// invoke f<void>.
template<typename Vers, typename R = void, typename F>
R
with_proc_meta(std::uint32_t procno, F &&f)
{
  return [procno,
          &f]<size_t... I>(std::index_sequence<I...>) -> decltype(auto) {
    // Don't want invokers destroyed at the end of the program
    static const auto invokers = NoDestroy(std::unordered_map{std::pair{
        Vers::valid_procnos[I], +[](F &&f) -> R {
          return std::forward<F>(f)
              .template operator()<
                  typename Vers::template proc_meta<Vers::valid_procnos[I]>>();
        }}...});
    if (auto it = invokers->find(procno); it != invokers->end())
      return it->second(std::forward<F>(f));
    return std::forward<F>(f).template operator()<void>();
  }(std::make_index_sequence<Vers::valid_procnos.size()>{});
}

struct RpcLogger {
  static int default_logfd;
  int logfd_ = default_logfd;
  std::string peername_;

  RpcLogger() noexcept = default;
  RpcLogger(std::string peername, int logfd = default_logfd) noexcept
    : logfd_(logfd), peername_(std::move(peername))
  {}
  RpcLogger(int peerfd, int logfd = default_logfd) noexcept;

  template<typename Logger>
  [[nodiscard]] static std::expected<Logger, Errno> try_make(int peerfd,
                                                             int logfd)
  {
    if constexpr (requires(Logger &logger) {
                    { logger.try_assign(peerfd, logfd) } -> std::same_as<Errno>;
                  }) {
      Logger logger;
      if (auto err = logger.try_assign(peerfd, logfd))
        return err;
      return logger;
    }
    else
      return Logger{peerfd, logfd};
  }

  bool active() const { return logfd_ >= 0; }

  template<typename Meta>
  static void append_proc(is_bytevec auto *out, const rpc_msg &msg)
  {
    if constexpr (requires {
                    { Meta::proc_name } -> decays_to<const char *>;
                  })
      uformat_to(out, "{}::{}", Meta::version_meta::version_name,
                 Meta::proc_name);
    else if (msg.body.mtype() != msg_type::CALL)
      uformat_to(out, "");
    else if constexpr (requires {
                         { Meta::version_name } -> decays_to<const char *>;
                       })
      uformat_to(out, "{}::<proc#{}>", Meta::version_name,
                 msg.body.cbody().proc);
    else
      uformat_to(out, "<prog#{},vers#{}>::<proc#{}>", msg.body.cbody().prog,
                 msg.body.cbody().vers, msg.body.cbody().proc);
  }

  template<typename Meta = void>
  static std::string make_log_message(bool am_server,
                                      const std::string &peername,
                                      const rpc_msg &msg, const auto &...pl)
      requires (sizeof...(pl) <= 1)
  {
    using enum msg_type;
    std::string ret =
        std::format("{} {} xid={} {}", peername,
                    am_server == (msg.body.mtype() == CALL) ? "==>" : "<==",
                    msg.xid, msg.body.mtype());
    if (msg.body.mtype() == CALL) {
      ret += ' ';
      append_proc<Meta>(&ret, msg);
    }
    else if (!rpc_is_success(msg))
      uformat_to(&ret, " FAIL {}", msg_show_stat(msg));
    if constexpr (sizeof...(pl) > 0) {
      ret += ' ';
      if constexpr (requires { show(pl..., 0, std::move(ret)); })
        ret = show(pl..., 0, std::move(ret));
      else
        [&]<typename Arg>(const Arg &) { ret += type_name<Arg>(); }(pl...);
    }
    if (ret.back() != '\n')
      ret += '\n';
    return ret;
  }

  template<typename Meta = void>
  void log_client(const rpc_msg &msg, const auto &...pl)
      requires (sizeof...(pl) <= 1)
  {
    if (logfd_ < 0)
      return;
    auto logmsg = make_log_message<Meta>(false, peername_, msg, pl...);
    [[maybe_unused]] size_t r = write(logfd_, logmsg.data(), logmsg.size());
    assert(r == logmsg.size());
  }
  void log_client_fail(std::uint32_t xid, std::string_view text)
  {
    if (logfd_ < 0)
      return;
    auto logmsg = std::format("{} CALL xid={} ==> {}\n", peername_, xid, text);
    [[maybe_unused]] size_t r = write(logfd_, logmsg.data(), logmsg.size());
    assert(r == logmsg.size());
  }
  template<typename Meta = void>
  void log_server(const rpc_msg &msg, const auto &...pl)
      requires (sizeof...(pl) <= 1)
  {
    if (logfd_ < 0)
      return;
    auto logmsg = make_log_message<Meta>(true, peername_, msg, pl...);
    [[maybe_unused]] size_t r = write(logfd_, logmsg.data(), logmsg.size());
    assert(r == logmsg.size());
  }

  template<typename... Args>
  void log_message(std::format_string<Args...> fmt, Args &&...args)
  {
    if (logfd_ < 0)
      return;
    std::string msg = peername_ + ' ';
    uvformat_to(&msg, fmt.get(), std::make_format_args(args...));
    msg += '\n';
    [[maybe_unused]] size_t r = write(logfd_, msg.data(), msg.size());
    assert(r == msg.size());
  }
};

struct RpcCsvLogger {
  int logfd_{-1};
  std::string srcdest_;

  RpcCsvLogger() noexcept = default;
#ifdef __cpp_exceptions
  RpcCsvLogger(int peerfd, int = RpcLogger::default_logfd);
#endif
  // Disables logging on failure.
  [[nodiscard]] Errno try_assign(int peerfd, int = RpcLogger::default_logfd);
  bool active() const { return logfd_ >= 0; }

  static double timestamp()
  {
    return std::chrono::duration<double>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
  }

  template<typename Meta>
  void do_log(bool server, const rpc_msg &msg, const auto &...pl)
      requires (sizeof...(pl) <= 1)
  {
    if (logfd_ < 0)
      return;
    auto logmsg = std::format("{:.9f},{},{},{}{}", timestamp(),
                              server ? "SERVER" : "CLIENT", msg.body.mtype(),
                              msg.xid, srcdest_);
    RpcLogger::append_proc<Meta>(&logmsg, msg);
    logmsg += '\n';
    [[maybe_unused]] size_t r = write(logfd_, logmsg.data(), logmsg.size());
    assert(r == logmsg.size());
  }

  template<typename Meta = void>
  void log_client(const rpc_msg &msg, const auto &...pl)
      requires (sizeof...(pl) <= 1)
  {
    do_log<Meta>(false, msg, pl...);
  }

  void log_client_fail(std::uint32_t xid, std::string_view text)
  {
    if (logfd_ < 0)
      return;
    auto logmsg =
        std::format("{:.9f},CLIENT,REPLY,{}{}\n", timestamp(), xid, srcdest_);
    [[maybe_unused]] size_t r = write(logfd_, logmsg.data(), logmsg.size());
    assert(r == logmsg.size());
  }

  template<typename Meta = void>
  void log_server(const rpc_msg &msg, const auto &...pl)
      requires (sizeof...(pl) <= 1)
  {
    do_log<Meta>(true, msg, pl...);
  }

  template<typename... Args>
  void log_message(std::format_string<Args...> fmt, Args &&...args)
  {}
};

struct RpcNoLogger {
  RpcNoLogger() noexcept = default;
  RpcNoLogger(const std::string & /*unused*/,
              int /*unused*/ = RpcLogger::default_logfd) noexcept
  {}
  RpcNoLogger(int /*unused*/,
              int /*unused*/ = RpcLogger::default_logfd) noexcept
  {}
  static constexpr bool active() { return false; }
  template<typename = void>
  void log_client(const rpc_msg &msg, const auto &...pl)
      requires (sizeof...(pl) <= 1)
  {}
  void log_client_fail(std::uint32_t xid, std::string_view text) {}
  template<typename = void>
  void log_server(const rpc_msg &msg, const auto &...pl)
      requires (sizeof...(pl) <= 1)
  {}
  template<typename... Args>
  void log_message(std::format_string<Args...> fmt, Args &&...args)
  {}
};

extern size_t default_max_message_size;

struct RpcTraceMode {
  enum Mode {
    kNone = 0,
    kTrace = 1,
    kCsv = 2,
  };

  Mode mode{kNone};
  int fd{-1};

  [[nodiscard]] auto try_with_logger(BorrowedFd peerfd, auto fn)
      -> std::invoke_result_t<decltype(fn), RpcNoLogger>
      requires std::convertible_to<
          Errno, std::invoke_result_t<decltype(fn), RpcNoLogger>>
  {
    switch (mode) {
    case kTrace:
      return std::invoke(std::move(fn), RpcLogger{peerfd.get(), fd});
    case kCsv:
    {
      RpcCsvLogger logger;
      if (auto err = logger.try_assign(peerfd.get(), fd))
        return err;
      return std::invoke(std::move(fn), std::move(logger));
    }
    default:
      return std::invoke(std::move(fn), RpcNoLogger{peerfd.get(), fd});
    }
  }

#ifdef __cpp_exceptions
  decltype(auto) with_logger(BorrowedFd peerfd, auto fn)
      requires std::invocable<decltype(fn), RpcNoLogger>
  {
    switch (mode) {
    case kTrace:
      return std::invoke(std::move(fn), RpcLogger{peerfd.get(), fd});
    case kCsv:
      return std::invoke(std::move(fn), RpcCsvLogger{peerfd.get(), fd});
    default:
      return std::invoke(std::move(fn), RpcNoLogger{peerfd.get(), fd});
    }
  }
#endif

  // Parses environment variables to set the RPC connection tracing
  // mode.  If env_var is "ENV_VAR" and the name of the program is
  // "progname", then First checks ENV_VAR_progname, and if that
  // doesn't exists, then checks ENV_VAR.  The contents of the
  // environment variable is as follows:
  //
  //   * If the first character of the enrivonment variable is a ','
  //     character, then the more abbreviated CSV mode is selected,
  //     and the remaining characters are parsed as usual.
  //
  //   * If the environment variable starts "-," (minus, comma), then
  //     no per-call logging will take place.
  //
  //   * If the environment variable is a decimal number, this is
  //     taken as a file descriptor number and logged output is
  //     written to this file descriptor.
  //
  //   * If the environment variable starts with a '.' or '/'
  //     character, this is interpreted as a filename into which to
  //     write the log data.  If the name contains "%f", it is
  //     replaced by the name of the executable.  If the name contains
  //     "%p" it is replaced by the process ID.  If the name contains
  //     "%%" it is replaced by a single '%' character.
  //
  // For settings where environment variables could be untrusted, set
  // disable_env = true to disable this behavior globally.
  template<FixedStr EnvVar> static RpcTraceMode getenv()
  {
    RpcTraceMode ret;
    ret.fd = DebugFd<EnvVar>::fd();
    if (ret.fd >= 0) {
      const char *env_val = DebugFd<EnvVar>::env_val.c_str();
      if (*env_val == ',')
        ret.mode = kCsv;
      else if (*env_val == '-' && env_val[1] == ',')
        ret.mode = kNone;
      else
        ret.mode = kTrace;
    }
    return ret;
  }
};

RpcTraceMode &server_trace();

} // namespace x23
