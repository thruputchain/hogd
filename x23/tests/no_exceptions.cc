#include <cstdint>
#include <limits>
#include <tuple>

#include <gtest/gtest.h>

#include "tests/xdrtest.hh"
#include "x23/serialize.h"
#include "x23/serialize_cxs.h"

#ifdef __cpp_exceptions
#error This test must be compiled with exceptions disabled.
#endif

using namespace x23;

namespace {

template<typename T>
void
round_trip(const T &value)
{
  auto wire = try_serialize(value);
  ASSERT_TRUE(wire);
  T decoded;
  ASSERT_TRUE(try_deserialize(&decoded, *wire));
  EXPECT_EQ(decoded, value);
  for (size_t size = 0; size < wire->size(); ++size)
    EXPECT_FALSE(try_deserialize(&decoded, BufView{wire->data(), size}));

  auto compact = serialize_cxs(value);
  ASSERT_TRUE(compact);
  ASSERT_TRUE(deserialize_cxs(&decoded, *compact));
  EXPECT_EQ(decoded, value);
  for (size_t size = 0; size < compact->size(); ++size)
    EXPECT_FALSE(deserialize_cxs(&decoded, compact->subspan(0, size)));
}

struct OversizedCount {
  uint64_t count_ = uint64_t(std::numeric_limits<uint32_t>::max()) + 1;
};

void
xdr_serialize(auto &s, const OversizedCount &value)
{
  s.put32(value.count_);
}

} // namespace

TEST(NoExceptions, RoundTripsAndTruncatedInputs)
{
  round_trip(Vec<BoundedStr<8>, 4>{"one", "two"});
  round_trip(Vec<Vec<uint8_t, 8>, 4>{{1, 2}, {3, 4, 5}});
  round_trip(std::tuple{true, int32_t{-123}, uint64_t{456}});
  round_trip(Ptr<int32_t>{42});
  uunion value{4};
  value.four() = "hello";
  round_trip(value);
  uunion copy{1};
  copy = value;
  EXPECT_EQ(copy, value);

  test_recursive recursive;
  recursive.elem = "root";
  recursive.next.emplace().elem = "child";
  recursive.nextvec.resize(1);
  recursive.nextvec[0].elem = "vector child";
  round_trip(recursive);

  auto wire = try_serialize(recursive);
  ASSERT_TRUE(wire);
  test_recursive decoded;
  auto status = try_deserialize(&decoded, *wire, 0);
  ASSERT_FALSE(status);
  EXPECT_EQ(status.error(), XdrErrorCode::kRecursionLimit);
  auto compact = serialize_cxs(recursive);
  ASSERT_TRUE(compact);
  auto compact_status = deserialize_cxs(&decoded, *compact, 0);
  ASSERT_FALSE(compact_status);
  EXPECT_EQ(compact_status.error(), CxsErrorCode::kRecursionLimit);
}

TEST(NoExceptions, RejectsLengthsBeforeChangingContainers)
{
  for (uint32_t count : {3U, std::numeric_limits<uint32_t>::max()}) {
    auto wire = try_serialize(count);
    ASSERT_TRUE(wire);
    Vec<uint32_t, 2> values{7};
    Vec<uint8_t, 2> bytes{8};
    BoundedStr<2> str{"ok"};
    auto check = [&](auto &value) {
      const auto before = value;
      auto status = try_deserialize(&value, *wire);
      ASSERT_FALSE(status);
      EXPECT_EQ(status.error(), XdrErrorCode::kLengthExceeded);
      EXPECT_EQ(value, before);
      auto compact = serialize_cxs(count);
      ASSERT_TRUE(compact);
      auto compact_status = deserialize_cxs(&value, *compact);
      ASSERT_FALSE(compact_status);
      EXPECT_EQ(compact_status.error(), CxsErrorCode::kLengthExceeded);
      EXPECT_EQ(value, before);
    };
    check(values);
    check(bytes);
    check(str);
  }

  Vec<uint8_t, 4> output{1, 2};
  const auto before = output;
  auto status = try_serialize_to(&output, uint32_t{3});
  ASSERT_FALSE(status);
  EXPECT_EQ(status.error(), XdrErrorCode::kLengthExceeded);
  EXPECT_EQ(output, before);
  Buf unbounded(std::from_range, before);
  status = try_serialize_to(&unbounded, OversizedCount{});
  ASSERT_FALSE(status);
  EXPECT_EQ(status.error(), XdrErrorCode::kLengthExceeded);
  EXPECT_EQ(unbounded, Buf(std::from_range, before));
}

TEST(NoExceptions, RejectsInvalidTagsPaddingAndTrailingData)
{
  auto wire = try_serialize(uint32_t{2});
  ASSERT_TRUE(wire);
  Ptr<uint32_t> ptr;
  auto status = try_deserialize(&ptr, *wire);
  ASSERT_FALSE(status);
  EXPECT_EQ(status.error(), XdrErrorCode::kNonCanonical);
  auto compact = serialize_cxs(uint32_t{2});
  ASSERT_TRUE(compact);
  auto compact_status = deserialize_cxs(&ptr, *compact);
  ASSERT_FALSE(compact_status);
  EXPECT_EQ(compact_status.error(), CxsErrorCode::kNonCanonical);

  sunion_no_void value{senum::SE_POSITIVE};
  status = try_deserialize(&value, *wire);
  ASSERT_FALSE(status);
  EXPECT_EQ(status.error(), XdrErrorCode::kBadDiscriminant);
  compact = serialize_cxs(static_cast<senum>(2));
  ASSERT_TRUE(compact);
  compact_status = deserialize_cxs(&value, *compact);
  ASSERT_FALSE(compact_status);
  EXPECT_EQ(compact_status.error(), CxsErrorCode::kBadDiscriminant);

  wire = try_serialize(Str{"abc"});
  ASSERT_TRUE(wire);
  wire->back() = 1;
  Str str;
  status = try_deserialize(&str, *wire);
  ASSERT_FALSE(status);
  EXPECT_EQ(status.error(), XdrErrorCode::kNonCanonical);
  wire->back() = 0;
  ASSERT_TRUE(try_serialize_to(&*wire, uint32_t{0}));
  status = try_deserialize(&str, *wire);
  ASSERT_FALSE(status);
  EXPECT_EQ(status.error(), XdrErrorCode::kTrailingData);
}
