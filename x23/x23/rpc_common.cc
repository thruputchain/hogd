
#include <cstdlib>
#include <format>
#include <netdb.h>
#include <string>
#include <sys/socket.h>
#include <tuple>

#include <unistd.h>
#include <x23/rpc_common.h>
#include <x23/rpc_msg.hh>
#include <x23/sockio.h>
#include <x23/utility.h>
#include <x23/vec.h>

namespace x23 {

void
detail::make_error_record_to(Buf *bufp, const rpc_msg &msg)
{
  static_assert(xdr_size_bounds<rpc_msg>().max_ <= kMaxRecordPayloadSize);
  size_t size = xdr_size(msg);
  bufp->resize_uninitialized(sizeof(uint32_t) + size);
  Serializer s{bufp->data()};
  s(kLastFragment | uint32_t(size));
  s(msg);
}

size_t default_max_message_size = 0x100'0000;

int RpcLogger::default_logfd = -1;

// NOLINTNEXTLINE(readability-identifier-naming)
static const auto _init = ([] {
  if (RpcLogger::default_logfd == -1)
    if (char *p = getenv("X23TRACE"))
      if (int n = atoi(p))
	RpcLogger::default_logfd = n;
 }(), std::tuple{});

RpcLogger::RpcLogger(int peerfd, int logfd) noexcept : logfd_(logfd)
{
  sockaddr_storage ss;
  Str addr;
  auto err = try_remote_addr_to(&ss, peerfd);
  if (!err)
    err = try_show_addr_to(&addr, ss);
  if (!err) {
    peername_ = std::format("{} (fd {})", addr, peerfd);
    if (active()) {
      err = try_local_addr_to(&ss, peerfd);
      if (!err)
        err = try_show_addr_to(&addr, ss);
      if (!err)
        log_message("local address {}", addr);
    }
  }
  if (err)
    peername_ = std::format("(fd {}, peer lookup failed: {})", peerfd, err);
}

#ifdef __cpp_exceptions
RpcCsvLogger::RpcCsvLogger(int peerfd, int logfd)
{
  if (auto err = try_assign(peerfd, logfd))
    err.raise("RpcCsvLogger(fd {})", peerfd);
}
#endif

Errno
RpcCsvLogger::try_assign(int peerfd, int logfd)
{
  logfd_ = -1;
  srcdest_.clear();
  if (logfd < 0)
    return 0;
  srcdest_ = ",";
  for (auto getter : {try_remote_addr_to, try_local_addr_to}) {
    sockaddr_storage ss;
    if (auto err = getter(&ss, peerfd))
      return err;
    HostPort hp;
    if (auto err = hp.try_assign(ss))
      return err;
    char name[NI_MAXHOST];
    int err;
    if (is_loopback(ss)) {
      name[sizeof(name) - 1] = '\0';
      err = gethostname(name, sizeof(name) - 1);
    }
    else
      err =
          getnameinfo(reinterpret_cast<const sockaddr *>(&ss), sockaddr_len(ss),
                      name, sizeof(name), nullptr, 0, NI_NOFQDN | NI_NAMEREQD);
    if (err)
      uformat_to(&srcdest_, "{},", hp);
    else
      uformat_to(&srcdest_, "{}/{},", auto{name}, hp);
  }
  logfd_ = logfd;
  return 0;
}

std::string
msg_show_stat(const rpc_msg &msg)
{
  using enum accept_stat;
  using enum reject_stat;
  using enum msg_type;
  using enum reply_stat;
  if (msg.body.mtype() != REPLY) [[unlikely]]
    return "CALL";
  if (msg.body.rbody().stat() == MSG_ACCEPTED) [[likely]] {
    if (accept_stat stat = msg.body.rbody().areply().reply_data.stat();
        stat == PROG_MISMATCH)
      return std::format(
          "PROG_MISMATCH[low={},high={}]",
          msg.body.rbody().areply().reply_data.mismatch_info().low,
          msg.body.rbody().areply().reply_data.mismatch_info().high);
    else // NOLINT(readability-else-after-return)
      return std::format("{}", stat);
  }
  else if (reject_stat stat = msg.body.rbody().rreply().stat();
           stat == AUTH_ERROR)
    return std::format("{}", msg.body.rbody().rreply().rj_why());
  else
    return std::format("{}", stat);
}

RpcTraceMode &
server_trace()
{
  static RpcTraceMode m = RpcTraceMode::getenv<"X23SERVER_TRACE">();
  return m;
}

} // namespace x23
