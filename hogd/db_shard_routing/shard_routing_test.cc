#include "hogd/db_shard_routing/shard_routing.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <span>
#include <vector>

#include "types.hh"

#include "hogd/base/types.h"

namespace hogd {
namespace {

ContractAddress
address_from(auto &&byte_at)
{
  ContractAddress address{};
  for (size_t i = 0; i < address.size(); ++i)
    address[i] = static_cast<uint8_t>(byte_at(i));
  return address;
}

size_t
shard_of(ContractAddress const &address, size_t shard_count)
{
  return shard_of_address(std::as_bytes(std::span(address)), shard_count);
}

struct Expected {
  const char *name;
  ContractAddress address;
  // The shard of `address` for 2, 3, 4 and 7 shards.
  std::array<size_t, 4> shards;
};

// A separate Python SipHash-2-4, checked against the reference test vectors,
// computed these values. If this test fails, someone changed how
// shard_of_address picks a shard. A validator that runs the new code would
// look for stored data on the wrong shard.
TEST(ShardRouting, FixedValues)
{
  const std::vector<Expected> cases = {
      {.name = "zero",
       .address = address_from([](size_t) { return 0; }),
       .shards = {1, 2, 1, 6}},
      {.name = "0 to 31",
       .address = address_from([](size_t i) { return i; }),
       .shards = {1, 2, 1, 3}},
      {.name = "all 0xff",
       .address = address_from([](size_t) { return 0xff; }),
       .shards = {1, 2, 1, 4}},
      {.name = "37 * i + 11",
       .address = address_from([](size_t i) { return (i * 37) + 11; }),
       .shards = {1, 0, 3, 6}},
      {.name = "first byte 1",
       .address = address_from([](size_t i) { return i == 0 ? 1 : 0; }),
       .shards = {1, 2, 3, 6}},
      {.name = "last byte 1",
       .address = address_from([](size_t i) { return i == 31 ? 1 : 0; }),
       .shards = {0, 2, 2, 4}},
  };
  constexpr std::array<size_t, 4> kShardCounts = {2, 3, 4, 7};
  for (const Expected &c : cases) {
    for (size_t i = 0; i < kShardCounts.size(); ++i) {
      EXPECT_EQ(shard_of(c.address, kShardCounts[i]), c.shards[i])
          << c.name << " with " << kShardCounts[i] << " shards";
    }
  }
}

TEST(ShardRouting, OneShardHoldsAllData)
{
  for (size_t b = 0; b < 256; ++b) {
    ContractAddress address = address_from([b](size_t i) { return b + i; });
    EXPECT_EQ(shard_of(address, 1), 0U);
  }
}

// Each shard gets about the same number of addresses, within 10%.
TEST(ShardRouting, SpreadsAddressesEvenly)
{
  constexpr size_t kShards = 4;
  constexpr size_t kAddresses = 40'000;
  std::array<size_t, kShards> counts{};
  for (size_t n = 0; n < kAddresses; ++n) {
    ContractAddress address = address_from(
        [n](size_t i) { return i < sizeof(n) ? (n >> (8 * i)) : 0; });
    ++counts[shard_of(address, kShards)];
  }
  for (size_t count : counts) {
    EXPECT_GT(count, kAddresses / kShards * 9 / 10);
    EXPECT_LT(count, kAddresses / kShards * 11 / 10);
  }
}

} // namespace
} // namespace hogd
