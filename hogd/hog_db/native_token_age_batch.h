#pragma once

#include <cstddef>

#include "db_sched.hh"
#include "hogd/base/bits.h"
#include "hogd/ramdb/constants.h"
#include "hogd/ramdb/loglet.h"
#include "x23/serialize.h"

namespace hogd {

// Budget one C++ RAMDB loglet per write on either backend. The address moves
// from the XDR value into the key, which adds a one-byte prefix.
inline constexpr size_t kNativeTokenAgesPerWrite = [] {
  constexpr size_t kRowBytes =
      align_up(sizeof(ItemHeader) + 1 +
                   x23::detail::size_of_fixed<NativeTokenAge>(),
               alignof(ItemHeader));
  return (kLogletRegionSize - 1) / kRowBytes;
}();
static_assert(kNativeTokenAgesPerWrite > 0);

} // namespace hogd
