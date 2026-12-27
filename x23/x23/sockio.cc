
#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <functional>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/fcntl.h>
#include <sys/socket.h>
#include <utility>

#include "x23/cleanup.h"
#include "x23/debug.h"
#include "x23/err.h"
#include "x23/sockio.h"
#include "x23/vec.h"

namespace x23 {

const std::error_category &
gai_category()
{
  // NOLINTNEXTLINE(readability-identifier-naming)
  struct gai_category_impl : public std::error_category {
    const char *name() const noexcept override { return "DNS"; }
    std::string message(int err) const override { return gai_strerror(err); }
  };
  static const gai_category_impl cat;
  return (cat);
}

Errno
try_set_nodelay(BorrowedFd fd, bool on)
{
  int val = on;
  if (setsockopt(fd.get(), IPPROTO_TCP, TCP_NODELAY, &val, sizeof(int)) == -1)
    return Errno{};
  return 0;
}

#ifdef __cpp_exceptions
void
set_nodelay(BorrowedFd fd, bool on)
{
  if (auto err = try_set_nodelay(fd, on))
    err.raise("TCP_NODELAY");
}
#endif

// Refactor env2int calls to avoid a tsan false positive
namespace {

#ifndef NDEBUG
int
env2int(const char *var)
{
  char *s = getenv(var);
  if (!s || !*s)
    return -1;
  return atoi(s);
};

__attribute__((no_sanitize("thread"))) std::pair<int, int>
get_send_recv_buf_sizes()
{
  static const int sndsize = env2int("X23_SNDBUF"),
                   rcvsize = env2int("X23_RCVBUF");
  return {sndsize, rcvsize};
}
#endif

Errno
try_set_cloexec(BorrowedFd fd)
{
  if (int flags = fcntl(fd.get(), F_GETFD);
      flags == -1 || fcntl(fd.get(), F_SETFD, flags | FD_CLOEXEC) == -1)
    return Errno{};
  return 0;
}

Errno
try_enable_reuseaddr_if_needed(BorrowedFd fd, std::uint16_t port)
{
  if (!port)
    return 0;
  int opt = 1;
  if (setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0)
    return Errno{};
  return 0;
}

} // namespace

Errno
try_set_nonblock(BorrowedFd fd, bool on)
{
  int n = fcntl(fd.get(), F_GETFL);
  if (n == -1)
    return Errno{};
  if (bool(n & O_NONBLOCK) == on)
    return 0;
  if (on)
    n |= O_NONBLOCK;
  else
    n &= ~O_NONBLOCK;
  if (fcntl(fd.get(), F_SETFL, n) == -1)
    return Errno{};
#ifndef NDEBUG
  if (ignore_debug_env)
    return 0;

  if (on) {
    // For an async-IO torture test set the X23_SNDBUF and X23_RCVBUF
    // variables to something small.
    auto [sndsize, rcvsize] = get_send_recv_buf_sizes();
    if (sndsize > 0)
      setsockopt(fd.get(), SOL_SOCKET, SO_SNDBUF, &sndsize, sizeof(sndsize));
    if (rcvsize > 0)
      setsockopt(fd.get(), SOL_SOCKET, SO_RCVBUF, &rcvsize, sizeof(rcvsize));
  }
#endif // NDEBUG
  return 0;
}

#ifdef __cpp_exceptions
void
set_nonblock(BorrowedFd fd, bool on)
{
  if (auto err = try_set_nonblock(fd, on))
    err.raise("set_nonblock");
}
#endif

Errno
try_enable_abortive_close(BorrowedFd fd)
{
  struct linger lin;
  lin.l_onoff = 1;
  lin.l_linger = 0;
  if (setsockopt(fd.get(), SOL_SOCKET, SO_LINGER, &lin, sizeof(lin)) < 0)
    return Errno{};
  return 0;
}

#ifdef __cpp_exceptions
void
enable_abortive_close(BorrowedFd fd)
{
  if (auto err = try_enable_abortive_close(fd))
    err.raise("SO_LINGER");
}
#endif

namespace {

std::expected<UniqueFd, Errno>
try_stcplisten4(std::uint16_t port, int backlog)
{
  UniqueFd lfd(socket(AF_INET, SOCK_STREAM, 0));
  if (!lfd)
    return Errno{};
  if (auto err = try_set_cloexec(lfd))
    return err;
  if (auto err = try_enable_reuseaddr_if_needed(lfd, port))
    return err;

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(lfd.get(), reinterpret_cast<struct sockaddr *>(&addr),
           sizeof(addr)) < 0)
    return Errno{};

  if (listen(lfd.get(), backlog) < 0)
    return Errno{};
  return lfd;
}

} // namespace

std::expected<UniqueFd, Errno>
try_stcplisten(std::uint16_t port, int backlog)
{
  UniqueFd lfd(socket(AF_INET6, SOCK_STREAM, 0));
  if (!lfd) {
    // IPv4-only environments (containers/CI sandboxes without IPv6)
    // reject AF_INET6 sockets outright.
    if (errno == EAFNOSUPPORT)
      return try_stcplisten4(port, backlog);
    return Errno{};
  }
  if (auto err = try_set_cloexec(lfd))
    return err;

  int opt = 0;
  if (setsockopt(lfd.get(), IPPROTO_IPV6, IPV6_V6ONLY, &opt, sizeof(opt)) < 0)
    return Errno{};
  if (auto err = try_enable_reuseaddr_if_needed(lfd, port))
    return err;

  struct sockaddr_in6 addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin6_family = AF_INET6;
  addr.sin6_port = htons(port);
  addr.sin6_addr = in6addr_any;
  if (bind(lfd.get(), reinterpret_cast<struct sockaddr *>(&addr),
           sizeof(addr)) < 0)
    return Errno{};

  if (listen(lfd.get(), backlog) < 0)
    return Errno{};
  return lfd;
}

std::expected<UniqueFd, Errno>
try_stcplisten(const sockaddr_storage &bind_addr, int backlog)
{
  UniqueFd lfd = cloexec_stream_socket(bind_addr.ss_family);
  if (!lfd)
    return Errno{};

  auto port = try_get_port(bind_addr);
  if (!port)
    return port.error();
  int opt = 1;
  if (bind_addr.ss_family == AF_INET6)
    if (setsockopt(lfd.get(), IPPROTO_IPV6, IPV6_V6ONLY, &opt, sizeof(opt)) < 0)
      return Errno{};
  if (*port &&
      setsockopt(lfd.get(), SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0)
    return Errno{};

  if (bind(lfd.get(), reinterpret_cast<const sockaddr *>(&bind_addr),
           sockaddr_len(bind_addr)) < 0 ||
      listen(lfd.get(), backlog) < 0)
    return Errno{};
  return lfd;
}

#ifdef __cpp_exceptions
UniqueFd
stcplisten(std::uint16_t port, int backlog)
{
  auto lfd = try_stcplisten(port, backlog);
  if (!lfd)
    lfd.error().raise("listen on port {}", port);
  return std::move(*lfd);
}

UniqueFd
stcplisten(const sockaddr_storage &bind_addr, int backlog)
{
  std::expected<UniqueFd, Errno> lfd = try_stcplisten(bind_addr, backlog);
  if (!lfd)
    lfd.error().raise("listen on {}", HostPort(bind_addr));
  return std::move(*lfd);
}
#endif

std::expected<UniqueFd, Errno>
try_tcplisten(std::uint16_t port, int backlog)
{
  auto lfd = try_stcplisten(port, backlog);
  if (lfd)
    if (auto err = try_set_nonblock(*lfd))
      return err;
  return lfd;
}

std::expected<UniqueFd, Errno>
try_tcplisten(const sockaddr_storage &bind_addr, int backlog)
{
  std::expected<UniqueFd, Errno> lfd = try_stcplisten(bind_addr, backlog);
  if (lfd)
    if (auto err = try_set_nonblock(*lfd))
      return err;
  return lfd;
}

UniqueFd
cloexec_stream_socket(int family)
{
#ifdef SOCK_CLOEXEC
  return UniqueFd(socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0));
#else  // !SOCK_CLOEXEC
  UniqueFd fd(socket(family, SOCK_STREAM, 0));
  if (fd)
    if (auto err = try_set_cloexec(fd)) {
      fd.reset();
      errno = err.raw_code();
    }
  return fd;
#endif // !SOCK_CLOEXEC
}

std::expected<UniqueFd, Errno>
tcpconnect(const sockaddr_storage &ss, std::function<void(int)> prep_fd)
{
  extern bool in_thread_pool();
  x23assert(!in_thread_pool());

  UniqueFd fd(cloexec_stream_socket(ss.ss_family));
  if (!fd)
    return Errno{};
  if (prep_fd)
    prep_fd(fd.get());
  if (connect(fd.get(), reinterpret_cast<const sockaddr *>(&ss),
              sockaddr_len(ss)) == -1)
    return Errno{};
  return fd;
}

Errno
try_local_addr_to(sockaddr_storage *out, BorrowedFd s)
{
  socklen_t len{sizeof(*out)};
  if (getsockname(s.get(), reinterpret_cast<sockaddr *>(out), &len) == -1)
    return Errno{};
  return 0;
}

Errno
try_remote_addr_to(sockaddr_storage *out, BorrowedFd s)
{
  socklen_t len{sizeof(*out)};
  if (getpeername(s.get(), reinterpret_cast<sockaddr *>(out), &len) == -1)
    return Errno{};
  return 0;
}

std::expected<std::uint16_t, Errno>
try_get_port(const sockaddr_storage &ss)
{
  switch (ss.ss_family) {
  case AF_INET:
    return ntohs(reinterpret_cast<const sockaddr_in *>(&ss)->sin_port);
  case AF_INET6:
    return ntohs(reinterpret_cast<const sockaddr_in6 *>(&ss)->sin6_port);
  default:
    return Errno(EINVAL);
  }
}

#ifdef __cpp_exceptions
sockaddr_storage
local_addr(BorrowedFd s)
{
  sockaddr_storage ss;
  if (auto err = try_local_addr_to(&ss, s))
    err.raise("getsockname({})", s.get());
  return ss;
}

sockaddr_storage
remote_addr(BorrowedFd s)
{
  sockaddr_storage ss;
  if (auto err = try_remote_addr_to(&ss, s))
    err.raise("getpeername({})", s.get());
  return ss;
}

std::uint16_t
get_port(const sockaddr_storage &ss)
{
  auto port = try_get_port(ss);
  if (!port)
    port.error().raise("Invalid address family {} does not have port number",
                       ss.ss_family);
  return *port;
}
#endif

bool
is_loopback(const sockaddr_storage &ss)
{
  static const auto is_v4_loopback = [](in_addr a) {
    return ntohl(a.s_addr) >> 24 == 127;
  };

  switch (ss.ss_family) {
  case AF_INET:
    return is_v4_loopback(reinterpret_cast<const sockaddr_in *>(&ss)->sin_addr);
  case AF_INET6:
  {
    const auto *sin6 = reinterpret_cast<const sockaddr_in6 *>(&ss);
    if (IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr))
      return true;
    if (IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr))
      return is_v4_loopback(
          *reinterpret_cast<const in_addr *>(sin6->sin6_addr.s6_addr + 12));
    return false;
  }
  default:
    return false;
  }
}

namespace {

[[gnu::always_inline]] inline Errno
show_ipaddr_to(Str *out, const sockaddr_storage &ss)
{
  const void *addr;
  int family = ss.ss_family;
  switch (family) {
  case AF_INET6:
  {
    const auto *sin6 = reinterpret_cast<const sockaddr_in6 *>(&ss);
    if (IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr)) {
      family = AF_INET;
      addr = &sin6->sin6_addr.s6_addr[12];
    }
    else
      addr = &sin6->sin6_addr;
    break;
  }
  case AF_INET:
  {
    const auto *sin = reinterpret_cast<const sockaddr_in *>(&ss);
    addr = &sin->sin_addr;
    break;
  }
  default:
    return Errno(EINVAL);
  }
  out->resize_uninitialized(family == AF_INET ? INET_ADDRSTRLEN
                                              : INET6_ADDRSTRLEN);
  if (!inet_ntop(family, addr, out->data(), out->size()))
    return Errno{};
  out->resize(out->find('\0'));
  return 0;
}

} // namespace

Errno
try_show_ipaddr_to(Str *out, const sockaddr_storage &ss)
{
  return show_ipaddr_to(out, ss);
}

Errno
HostPort::try_assign(const sockaddr_storage &ss)
{
  auto p = try_get_port(ss);
  if (!p)
    return p.error();
  if (auto err = show_ipaddr_to(&host, ss))
    return err;
  port.resize_uninitialized(std::numeric_limits<uint16_t>::digits10 + 1);
  auto [end, ec] = std::to_chars(port.data(), port.data() + port.size(), *p);
  x23assert(ec == std::errc{});
  port.resize(end - port.data());
  return 0;
}

Errno
try_show_addr_to(Str *out, const sockaddr *sa)
{
  switch (sa->sa_family) {
  case AF_INET:
  case AF_INET6:
  {
    const auto &ss = *reinterpret_cast<const sockaddr_storage *>(sa);
    if (auto err = show_ipaddr_to(out, ss))
      return err;
    if (out->find(':') != Str::npos) {
      size_t size = out->size();
      out->resize_uninitialized(size + 2);
      memmove(out->data() + 1, out->data(), size);
      out->front() = '[';
      out->back() = ']';
    }
    out->push_back(':');
    size_t offset = out->size();
    out->resize_uninitialized(offset + std::numeric_limits<uint16_t>::digits10 +
                              1);
    auto [end, ec] =
        std::to_chars(out->data() + offset, out->data() + out->size(),
                      *try_get_port(ss));
    x23assert(ec == std::errc{});
    out->resize(end - out->data());
    break;
  }
  case AF_UNIX:
    *out = "AF_UNIX";
    break;
  default:
    *out = uformat("sa_family {}", sa->sa_family);
  }
  return 0;
}

#ifdef __cpp_exceptions
Str
show_ipaddr(const sockaddr_storage &ss)
{
  Str result;
  if (auto err = show_ipaddr_to(&result, ss))
    err.raise("IP address (family {})", ss.ss_family);
  return result;
}

Str
show_addr(const sockaddr *sa)
{
  Str result;
  if (auto err = try_show_addr_to(&result, sa))
    err.raise("socket address (family {})", sa->sa_family);
  return result;
}
#endif

namespace detail {
Str
join_addr(std::string_view host, std::string_view port)
{
  Str ret;
  if (host.find(':') == std::string_view::npos)
    ret.append_range(host);
  else {
    ret.push_back('[');
    ret.append_range(host);
    ret.push_back(']');
  }
  ret.push_back(':');
  ret.append_range(port);
  return ret;
}
} // namespace detail

bool
HostPort::parse(std::string_view s)
{
  auto colon = s.rfind(':');
  if (colon == std::string_view::npos || colon == 0)
    return false;

  if (s[0] == '[' && s[colon - 1] == ']')
    host = Str(std::from_range, s.substr(1, colon - 2));
  else
    host = Str(std::from_range, s.substr(0, colon));
  port = Str(std::from_range, s.substr(colon + 1));
  return true;
}

std::expected<sockaddr_storage, GaiError>
HostPort::to_addr(bool dns)
{
  return static_cast<const HostPort &>(*this).to_addr(dns);
}

std::expected<sockaddr_storage, GaiError>
HostPort::to_addr(bool dns) const
{
  addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_flags = dns ? AI_ADDRCONFIG : AI_NUMERICHOST | AI_ADDRCONFIG;
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  ManagedPtr<freeaddrinfo> ai(nullptr);

  if (int err = getaddrinfo(host.c_str(), port.c_str(), &hints, &ai))
    return GaiError{err};

  sockaddr_storage ret{};
  if (ai->ai_addrlen > sizeof(ret))
    return GaiError{EAI_MEMORY};
  memcpy(&ret, ai->ai_addr, ai->ai_addrlen);
  return ret;
}

} // namespace x23
