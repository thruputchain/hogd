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
inline constexpr NetworkHash kReducedNetwork{0x87, 0x68, 0xba, 0x18, 0x5d, 0xbe,
                                             0x96, 0x1f, 0x63, 0x1c, 0x67, 0x79,
                                             0x26, 0x88, 0x75, 0xb5, 0xb4, 0xd8,
                                             0x45, 0xd2, 0x54, 0xc5, 0x78, 0xe5,
                                             0x88, 0x40, 0x7c, 0x7f, 0xd9, 0xda,
                                             0xfd, 0x78};
inline constexpr NetworkHash kLongNetwork{0x02, 0x34, 0xb3, 0x76, 0x8d, 0x5f,
                                          0x42, 0xb9, 0xf6, 0xc6, 0x8b, 0x3c,
                                          0x27, 0x17, 0x24, 0xb2, 0x9f, 0x2b,
                                          0x50, 0x84, 0xd9, 0xe6, 0x89, 0x5d,
                                          0x5f, 0x58, 0x09, 0xc7, 0x86, 0x50,
                                          0x47, 0x30};
inline constexpr size_t kLongScheduleBytes = 268346040460;
void verify_schedule(NetworkHash const &network);
inline bool
is_shared_network(NetworkHash const &network)
{
  return network == kSharedNetwork || network == kReducedNetwork ||
         network == kLongNetwork;
}

inline constexpr ContractAddress kAddress{0x32, 0x50, 0x43, 0x02};
inline constexpr int32_t kNativeId = 0x32504301;
} // namespace hogd::private_inference
