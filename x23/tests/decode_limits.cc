#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <tuple>

#include "x23/serialize.h"
#include "x23/vec.h"
#include "x23/x23.h"

namespace x23 {

namespace {

std::atomic<std::uint32_t> limit{2};

using Bytes = XdrVec<std::uint8_t>;
// A struct whose field 1 is bounded at runtime by `limit`.
using Bounded = std::tuple<std::uint32_t, XdrVec<Bytes>>;

} // namespace

template<> struct decode_limits<Bounded> {
  static constexpr std::array fields{1UZ};
  static std::uint32_t max_len(std::size_t) { return limit; }
};

namespace {

Bounded
with_len(std::uint32_t n)
{
  return {7, XdrVec<Bytes>(n)};
}

TEST(DecodeLimits, FieldIsCheckedAgainstTheCurrentLimit)
{
  limit = 2;
  Bounded out;
  deserialize(&out, BufViewEnd(serialize(with_len(2))));
  EXPECT_EQ(std::get<0>(out), 7U);
  EXPECT_EQ(std::get<1>(out).size(), 2U);

  // Rejected from the length prefix alone: no element bytes follow it.
  auto prefix = serialize(std::uint32_t{7}, std::uint32_t{3});
  EXPECT_THROW(deserialize(&out, BufViewEnd(prefix)), XdrLengthError);

  limit = 3;
  deserialize(&out, BufViewEnd(serialize(with_len(3))));
  EXPECT_EQ(std::get<1>(out).size(), 3U);
}

TEST(DecodeLimits, AppliesWhereverTheStructIsNested)
{
  limit = 2;
  XdrVec<Bounded> out;
  XdrVec<Bounded> in{with_len(1), with_len(3)};
  EXPECT_THROW(deserialize(&out, BufViewEnd(serialize(in))), XdrLengthError);

  limit = 3;
  deserialize(&out, BufViewEnd(serialize(in)));
  EXPECT_EQ(serialize(out), serialize(in));
}

TEST(DecodeLimits, AppliesToABoxedStruct)
{
  limit = 2;
  Box<Bounded> out;
  EXPECT_THROW(deserialize(&out, BufViewEnd(serialize(with_len(3)))),
               XdrLengthError);

  limit = 3;
  deserialize(&out, BufViewEnd(serialize(with_len(3))));
  EXPECT_EQ(std::get<1>(*out).size(), 3U);
}

} // namespace

} // namespace x23
