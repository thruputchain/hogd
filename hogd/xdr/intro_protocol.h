// -*-C++-*-

#pragma once

#include <algorithm>
#include <string>
#include <string_view>

#include "hogd/base/log.h"
#include "hogd/version.h"
#include "hogd/xdr/protocol_token.h"
#include "network.hh"

namespace hogd {

namespace detail {

/// A token as log-safe text. The client's bytes are opaque on the wire, so
/// anything that is not printable ASCII becomes '?'.
inline std::string
printable_token(const ProtocolCommit &protocol)
{
  std::string text(protocol_text(protocol));
  std::ranges::replace_if(
      text, [](char c) { return c < 0x20 || c > 0x7e; }, '?');
  return text;
}

} // namespace detail

/// Logs a gateway intro whose protocol token differs from this build's. The
/// token says which build the client came from. The ONC-RPC program version
/// decides compatibility, so the intro is accepted either way.
inline void
note_intro_protocol(std::string_view program, const ProtocolCommit &client)
{
  if (client == version::kHogdProtocol()) {
    return;
  }
  debug("{} intro accepted with different protocol_token (client={}, "
        "server={}); compatibility is enforced by ONC-RPC program version",
        program, detail::printable_token(client),
        protocol_text(version::kHogdProtocol()));
}

} // namespace hogd
