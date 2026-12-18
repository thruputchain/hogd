// -*-C++-*-

#pragma once

#include <cerrno>
#include <expected>

#include <x23/sockio.h>

namespace x23::test {

// False where nothing can listen on [::1], as in IPv4-only containers. Tests
// that open IPv6 sockets skip on it; parsing IPv6 addresses never needs it.
inline bool
ipv6_loopback_available()
{
  std::expected<UniqueFd, Errno> listener =
      try_tcplisten(HostPort{"::1", 0}.to_addr().value());
  return listener || (listener.error() != EAFNOSUPPORT &&
                      listener.error() != EADDRNOTAVAIL);
}

} // namespace x23::test
