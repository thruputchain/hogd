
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
  try {
    peername_ =
        std::format("{} (fd {})", show_addr(remote_addr(peerfd)), peerfd);
    if (active())
      log_message("local address {}", show_addr(local_addr(peerfd)));
  } catch (const std::exception &e) {
    peername_ =
        std::format("(fd {}, peer lookup failed: {})", peerfd, e.what());
  } catch (...) {
    peername_ = std::format("(fd {}, peer lookup failed)", peerfd);
  }
}

RpcCsvLogger::RpcCsvLogger(int peerfd, int logfd) : logfd_(logfd)
{
  if (logfd_ < 0)
    return;
  srcdest_ = ",";
  for (auto getter : {remote_addr, local_addr}) {
    char name[NI_MAXHOST];
    sockaddr_storage ss = getter(peerfd);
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
      uformat_to(&srcdest_, "{},", HostPort{ss});
    else
      uformat_to(&srcdest_, "{}/{},", auto{name}, HostPort{ss});
  }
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
