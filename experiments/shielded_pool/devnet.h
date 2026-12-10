#pragma once
#include "types.hh"
#include <cstddef>

namespace hogd::shielded_pool {
inline constexpr std::size_t kMaxPublicationBundles = 32;
inline constexpr NetworkHash kNetwork{0x5a, 0x4b, 0x50, 2};
inline constexpr ContractAddress kAddress{0x5a, 0x4b, 0x50, 2};
inline constexpr int32_t kNativeId = 0x5a4b5001;
} // namespace hogd::shielded_pool
