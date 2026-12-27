// -*-C++-*-

#pragma once

#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <system_error>
#include <utility>

#include <sys/un.h>

#include <x23/cleanup.h>
#include <x23/err.h>
#include <x23/fileio.h>
#include <x23/utility.h>
#include <x23/vec.h>

namespace x23 {

// An error category for getaddrinfo() / gai_strerror()
const std::error_category &gai_category();

// Error category for the functions getaddrinfo() and getnameinfo()
class GaiError : public ErrorBase {
public:
  GaiError(int err) noexcept : err_(err) {}
  int raw_code() const { return err_; }
  static const std::error_category &category() { return gai_category(); }
  explicit operator bool() const { return err_; }

private:
  int err_;
};

// Set or clear the TCP nodelay flag
[[nodiscard]] Errno try_set_nodelay(BorrowedFd fd, bool on = true);
#ifdef __cpp_exceptions
void set_nodelay(BorrowedFd fd, bool on = true);
#endif

// Set (on) or clear (!on) the O_NONBLOCK flag on a file descriptor
[[nodiscard]] Errno try_set_nonblock(BorrowedFd fd, bool on = true);
#ifdef __cpp_exceptions
void set_nonblock(BorrowedFd fd, bool on = true);
#endif

// Create a SOCK_STREAM socket with the close-on-exec flag set.  Uses
// SOCK_CLOEXEC where available; otherwise (e.g., macOS) sets
// FD_CLOEXEC with fcntl after socket creation.  Returns a null
// UniqueFd with errno set on failure.
UniqueFd cloexec_stream_socket(int family);

// After calling this function, closing fd (which must be a TCP
// socket) will send a RST segment instead of a FIN segment, thereby
// avoiding TIME_WAIT on the active closer.
[[nodiscard]] Errno try_enable_abortive_close(BorrowedFd fd);
#ifdef __cpp_exceptions
void enable_abortive_close(BorrowedFd fd);
#endif

// Listen on a TCP port on any IP address (allowing IPv4 and IPv6).
// In IPv4-only environments where AF_INET6 sockets are unavailable,
// falls back to an IPv4-only listener.
// stcplisten does not make the socket non-blocking
[[nodiscard]] std::expected<UniqueFd, Errno> try_stcplisten(std::uint16_t port,
                                                            int backlog = 5);
[[nodiscard]] std::expected<UniqueFd, Errno>
try_stcplisten(const sockaddr_storage &bind_addr, int backlog = 5);
#ifdef __cpp_exceptions
UniqueFd stcplisten(std::uint16_t port, int backlog = 5);
UniqueFd stcplisten(const sockaddr_storage &bind_addr, int backlog = 5);

inline UniqueFd
tcplisten(uint16_t port, int backlog = 5)
{
  auto fd = stcplisten(port, backlog);
  set_nonblock(fd);
  return fd;
}

inline UniqueFd
tcplisten(const sockaddr_storage &bind_addr, int backlog = 5)
{
  auto fd = stcplisten(bind_addr, backlog);
  set_nonblock(fd);
  return fd;
}
#endif

// Like tcplisten, but return setup errors instead of throwing.
[[nodiscard]] std::expected<UniqueFd, Errno> try_tcplisten(std::uint16_t port,
                                                           int backlog = 5);
[[nodiscard]] std::expected<UniqueFd, Errno>
try_tcplisten(const sockaddr_storage &bind_addr, int backlog = 5);

constexpr socklen_t
sockaddr_len(const sockaddr_storage &ss)
{
  switch (ss.ss_family) {
  case AF_INET:
    return sizeof(sockaddr_in);
  case AF_INET6:
    return sizeof(sockaddr_in6);
  case AF_UNIX:
    static_assert(sizeof(sockaddr_un) <= sizeof(sockaddr_storage));
    return sizeof(sockaddr_un);
  default:
    return 0;
  }
}

[[nodiscard]] Errno try_local_addr_to(sockaddr_storage *out, BorrowedFd s);
[[nodiscard]] Errno try_remote_addr_to(sockaddr_storage *out, BorrowedFd s);
[[nodiscard]] std::expected<std::uint16_t, Errno>
try_get_port(const sockaddr_storage &ss);

#ifdef __cpp_exceptions
sockaddr_storage local_addr(BorrowedFd s);
sockaddr_storage remote_addr(BorrowedFd s);
std::uint16_t get_port(const sockaddr_storage &ss);
#endif

// Returns true if ss has an IPv4 or IPv6 loopback address.  Ignores port.
bool is_loopback(const sockaddr_storage &ss);

namespace detail {
// Join a host address and port number with a colon.  If the address
// itself contains colons (because it is IPv6), then place the address
// in brackets.
Str join_addr(std::string_view host, std::string_view port);
} // namespace detail

[[nodiscard]] Errno try_show_ipaddr_to(Str *out, const sockaddr_storage &ss);
#ifdef __cpp_exceptions
Str show_ipaddr(const sockaddr_storage &ss);
#endif

struct HostPort {
  Str host;
  Str port;

  constexpr HostPort() noexcept = default;
  HostPort(Str h, Str p) noexcept : host(std::move(h)), port(std::move(p)) {}
  HostPort(Str h, uint16_t p) : host(std::move(h)), port(uformat("{}", p)) {}
  HostPort(const char *h, uint16_t p) : HostPort(Str(h), p) {}
  HostPort(const std::string &h, uint16_t p)
    : HostPort(Str(std::from_range, h), p)
  {}
#ifdef __cpp_exceptions
  HostPort(const sockaddr_storage &ss)
  {
    if (auto err = try_assign(ss))
      err.raise("HostPort(family {})", ss.ss_family);
  }
  HostPort(const sockaddr *sa)
    : HostPort(*reinterpret_cast<const sockaddr_storage *>(sa))
  {}
#endif

  [[nodiscard]] Errno try_assign(const sockaddr_storage &ss);

  // Parse a joined HostPort, returns false if it fails to parse.
  bool parse(std::string_view s);

  // Join host and port with a colon (putting brackets around an IPv6
  // host address).
  Str show() const { return detail::join_addr(host, port); }

  // Convert to socket address.  If dns is true, will use domain name
  // system to resolve host names and might block.  Otherwise, if dns
  // is false, the host must be numeric.
  std::expected<sockaddr_storage, GaiError> to_addr(bool dns = false);
  std::expected<sockaddr_storage, GaiError> to_addr(bool dns) const;
};

[[nodiscard]] Errno try_show_addr_to(Str *out, const sockaddr *sa);
[[nodiscard]] inline Errno
try_show_addr_to(
    Str *out,
    const is_one_of<sockaddr_storage, sockaddr_in, sockaddr_in6> auto &s)
{
  return try_show_addr_to(out, reinterpret_cast<const sockaddr *>(&s));
}

#ifdef __cpp_exceptions
Str show_addr(const sockaddr *);
inline Str
show_addr(const is_one_of<sockaddr_storage, sockaddr_in, sockaddr_in6> auto &s)
{
  return show_addr(reinterpret_cast<const sockaddr *>(&s));
}
#endif

} // namespace x23

template<>
struct std::formatter<x23::HostPort> : std::formatter<std::string_view> {
  using super = std::formatter<std::string_view>;
  auto format(const x23::HostPort &hp, auto &ctx) const
  {
    return super::format(hp.show(), ctx);
  }
};

namespace x23 {

// Create a TCP connection.  You can bind the socket or make the file
// descriptor non-blocking in prep_fd.
//
// The sockaddr_storage overload reports failure through std::expected and
// does not throw.  The host/port overload resolves the address first and
// throws on failure: the GaiError from address resolution, or the connect
// error re-raised as a std::system_error.
std::expected<UniqueFd, Errno>
tcpconnect(const sockaddr_storage &ss,
           std::function<void(int)> prep_fd = nullptr);
inline std::expected<UniqueFd, MultiError<Errno, GaiError>>
tcpconnect(auto host, auto port, std::function<void(int)> prep_fd = nullptr)
    requires requires { HostPort{std::move(host), std::move(port)}; }
{
  auto addr = HostPort{host, port}.to_addr();
  if (!addr)
    return addr.error();
  return tcpconnect(*addr, std::move(prep_fd));
}

} // namespace x23
