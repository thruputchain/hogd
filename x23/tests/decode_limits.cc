#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <tuple>

#include "x23/serialize.h"
#include "x23/vec.h"

namespace x23 {

namespace {

std::atomic<std::uint32_t> limit{2};

using Bytes = XdrVec<std::uint8_t>;
// A one-field struct, so a vector of them is a type of its own.
using Token = std::tuple<Bytes>;
using Tokens = XdrVec<Token>;

} // namespace

template<> struct decode_limits<Tokens> {
  static std::uint32_t max_len() { return limit; }
};

namespace {

TEST(DecodeLimits, VectorIsCheckedAgainstTheCurrentLimit)
{
  limit = 2;
  Tokens out;
  EXPECT_TRUE(try_deserialize(&out, BufViewEnd(serialize(Tokens(2)))));
  EXPECT_EQ(out.size(), 2U);

  // Rejected from the length prefix alone: no element bytes follow it.
  auto status = try_deserialize(&out, BufViewEnd(serialize(std::uint32_t{3})));
  ASSERT_FALSE(status);
  EXPECT_EQ(status.error(), XdrErrorCode::kLengthExceeded);
  EXPECT_EQ(out.size(), 2U);

  limit = 3;
  EXPECT_TRUE(try_deserialize(&out, BufViewEnd(serialize(Tokens(3)))));
  EXPECT_EQ(out.size(), 3U);
}

TEST(DecodeLimits, AppliesInsideAStruct)
{
  limit = 2;
  using Query = std::tuple<std::uint32_t, Tokens>;
  Query in{7, Tokens(3)};
  Query out;
  EXPECT_FALSE(try_deserialize(&out, BufViewEnd(serialize(in))));

  limit = 3;
  EXPECT_TRUE(try_deserialize(&out, BufViewEnd(serialize(in))));
  EXPECT_EQ(serialize(out), serialize(in));
}

TEST(DecodeLimits, LeavesOtherTypesWithTheSameEncodingUnbounded)
{
  limit = 2;
  XdrVec<Bytes> out;
  EXPECT_TRUE(try_deserialize(&out, BufViewEnd(serialize(Tokens(3)))));
  EXPECT_EQ(out.size(), 3U);
}

} // namespace

} // namespace x23
