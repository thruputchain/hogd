#pragma once
#include "types.hh"
#include <cstdint>

namespace hogd::private_inference {
// Dedicated development chain and native ID. Only opt-in validator builds
// install this contract, and only at genesis of this specific network.
inline constexpr NetworkHash kNetwork{0x32, 0x50, 0x43, 0x01};
inline constexpr ContractAddress kAddress{0x32, 0x50, 0x43, 0x02};
inline constexpr int32_t kNativeId = 0x32504301;
} // namespace hogd::private_inference
