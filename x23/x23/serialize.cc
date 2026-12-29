
#include "x23/serialize.h"

#include <x23/utility.h>

namespace x23 {

size_t deserialization_recursion_limit = 16;

std::string
XdrErrorCategory::message(int code) const
{
  using enum XdrErrorCode;
  switch (static_cast<XdrErrorCode>(code)) {
  case kTruncated:
    return "truncated input";
  case kNonCanonical:
    return "non-canonical representation";
  case kBadDiscriminant:
    return "bad union discriminant";
  case kLengthExceeded:
    return "length exceeds maximum";
  case kRecursionLimit:
    return "recursion limit exceeded";
  case kTrailingData:
    return "trailing data after value";
  case kRecordTooLarge:
    return "RPC request exceeds record limits";
  case kMessageTooLarge:
    return "RPC request exceeds message size limit";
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
