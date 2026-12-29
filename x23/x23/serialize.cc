
#include "x23/serialize.h"

#include <x23/utility.h>

namespace x23 {

size_t deserialization_recursion_limit = 16;

std::string
XdrErrorCategory::message(int code) const
{
  using enum XdrErrorCode;
  switch (static_cast<XdrErrorCode>(code)) {
  case kMalformed:
    return "malformed input";
  case kTooLarge:
    return "value too large";
  case kRpcFailed:
    return "RPC call rejected";
  case kConnectionClosed:
    return "RPC connection closed";
  case kSystemError:
    return "RPC system error";
  default:
    return "unknown xdr error";
  }
}

} // namespace x23
