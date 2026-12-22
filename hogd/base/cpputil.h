// cpputil.h - low-level utilities for c++

#pragma once

#include <algorithm>
#include <cstddef>
#include <string_view>

namespace hogd {

// StringLiteral provides a string structural type that can be passed as a
// template parameter. It stores UTF-8 (`char8_t`) code units, so callers must
// pass a `u8""` literal: the stored bytes are then the standard's UTF-8
// encoding rather than the implementation-defined ordinary execution-charset
// encoding (`-fexec-charset`), which matters wherever the literal is hashed
// into protocol data (see hogd issues #2573, #2579).
template<std::size_t N> struct StringLiteral {
  char8_t buf[N];

  constexpr StringLiteral(const char8_t (&str)[N]) { std::copy_n(str, N, buf); }
  constexpr std::u8string_view get() const
  {
    return std::u8string_view(buf, N - 1);
  }
};
template<size_t N> StringLiteral(const char8_t (&)[N]) -> StringLiteral<N>;

} // namespace hogd
