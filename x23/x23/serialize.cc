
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
  default:
    return "unknown xdr error";
  }
}

} // namespace x23
