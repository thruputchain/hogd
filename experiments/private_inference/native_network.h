#pragma once
#include "types.hh"
#include <cstdint>
#include <span>

namespace hogd::private_inference {
// Dedicated development chain and native ID. Only opt-in validator builds
// install this contract, and only at genesis of this specific network.
inline constexpr NetworkHash kNetwork{0x32, 0x50, 0x43, 0x01};
inline constexpr NetworkHash kSharedNetwork{0x10, 0x44, 0x6b, 0xb5, 0x9c, 0x48,
                                            0xef, 0xc3, 0xf3, 0x52, 0x25, 0x9c,
                                            0x34, 0xb3, 0xca, 0x11, 0x74, 0xae,
                                            0x16, 0x5,  0xf7, 0xde, 0xc,  0xd0,
                                            0x32, 0x6c, 0xc8, 0x85, 0x79, 0x3c,
                                            0xd7, 0xa};
std::span<const uint8_t> installed_schedule();
inline constexpr ContractAddress kAddress{0x32, 0x50, 0x43, 0x02};
inline constexpr int32_t kNativeId = 0x32504301;
} // namespace hogd::private_inference
