#include <array>
#include <cstdint>
#include <limits>
#include <ranges>
#include <tuple>
#include <variant>

#include <sys/mman.h>

#include <gtest/gtest.h>

#include "tests/xdrtest.hh"
#include "x23/cleanup.h"
#include "x23/serialize.h"

using namespace x23;

namespace {

struct WireCount {
  size_t count;
};

void
xdr_serialize(auto &s, const WireCount &x)
{
  s.put32(x.count);
}

// Repeated values exercise enormous output sizes without enormous inputs.
struct HugeChunks {
  std::array<size_t, 2> counts;
};

void
xdr_serialize(auto &s, const HugeChunks &x)
{
  for (size_t count : x.counts)
    s.put_elements(std::views::repeat(uint64_t{}, count));
}

struct RepeatedEmpty {
  using value_type = std::tuple<>;
  std::ranges::repeat_view<value_type, size_t> values;

  static constexpr size_t max_size() { return kMaxXdrSize; }
  auto size() const { return values.size(); }
  auto begin() const { return values.begin(); }
  auto end() const { return values.end(); }
};

template<size_t N> struct DeclaredBytes : BufView {
  static constexpr size_t kMaxSize = N;
};

struct CountVisits {
  int *visits;
};

void
xdr_serialize(auto &s, const CountVisits &x)
{
  ++*x.visits;
  s.put32(-1);
}

} // namespace

template<> struct x23::xdr_meta<RepeatedEmpty> {
  static constexpr XdrCategory category = XdrCategory::kVec;
};

template<size_t N> struct x23::xdr_meta<DeclaredBytes<N>> {
  static constexpr XdrCategory category = XdrCategory::kOpaqueVec;
};

TEST(Serialize, IntegerStoresRespectByteOrderAndAlignment)
{
  auto check = []<typename T>(T value,
                              const std::array<uint8_t, sizeof(T)> &expected) {
    for (size_t offset = 1; offset <= sizeof(T); ++offset) {
      std::array<uint8_t, 2 * sizeof(T) + 1> storage;
      storage.fill(0xa5);
      putbe(storage.data() + offset, value);
      EXPECT_TRUE(
          std::ranges::equal(std::span(storage).subspan(offset, sizeof(T)),
                             expected));
      EXPECT_TRUE(std::ranges::all_of(std::span(storage).first(offset),
                                      [](uint8_t b) { return b == 0xa5; }));
      EXPECT_TRUE(
          std::ranges::all_of(std::span(storage).subspan(offset + sizeof(T)),
                              [](uint8_t b) { return b == 0xa5; }));
    }
  };
  check(uint8_t{0x81}, {0x81});
  check(uint16_t{0x1234}, {0x12, 0x34});
  check(uint32_t{0x89abcdef}, {0x89, 0xab, 0xcd, 0xef});
  check(int32_t{-2}, {0xff, 0xff, 0xff, 0xfe});
  check(uint64_t{0x0123456789abcdef},
        {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef});
  check(int64_t{-2}, {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe});
}

TEST(Serialize, ExpectedBytesAndAppend)
{
  auto encoded = try_serialize(uint32_t{0x12345678}, Str("abc"));
  ASSERT_TRUE(encoded);
  const Buf expected{0x12, 0x34, 0x56, 0x78, 0, 0, 0, 3, 'a', 'b', 'c', 0};
  EXPECT_EQ(*encoded, expected);

  Buf appended{0xa5};
  ASSERT_TRUE(try_serialize_to(&appended,
                               std::tuple{uint32_t{0x12345678}, Str("abc")}));
  EXPECT_EQ(appended.front(), 0xa5);
  EXPECT_TRUE(std::ranges::equal(appended.subspan(1), expected));
  auto empty = try_serialize();
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty->empty());

  int visits = 0;
  auto negative = try_serialize(CountVisits{&visits});
  ASSERT_TRUE(negative);
  EXPECT_EQ(*negative, (Buf{0xff, 0xff, 0xff, 0xff}));

  auto view = try_serialize(std::array{DeclaredBytes<0>{BufView("abc", 3)}});
  ASSERT_TRUE(view);
  EXPECT_EQ(*view, (Buf{0, 0, 0, 3, 'a', 'b', 'c', 0}));
}

TEST(Serialize, RejectsWireCountOverflowAndStops)
{
  auto boundary = try_serialize(WireCount{kMaxXdrSize});
  ASSERT_TRUE(boundary);
  EXPECT_EQ(*boundary, (Buf{0xff, 0xff, 0xff, 0xff}));
  if constexpr (SIZE_MAX > kMaxXdrSize) {
    int visits = 0;
    auto result =
        try_serialize(WireCount{kMaxXdrSize + 1}, CountVisits{&visits});
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), XdrErrorCode::kLengthExceeded);
    EXPECT_EQ(visits, 0);
    EXPECT_THROW(serialize(WireCount{kMaxXdrSize + 1}), XdrLengthError);
    auto nested = try_serialize(std::tuple{
        RepeatedEmpty{std::views::repeat(std::tuple{}, kMaxXdrSize + 1)}});
    ASSERT_FALSE(nested);
    EXPECT_EQ(nested.error(), XdrErrorCode::kLengthExceeded);
  }
}

TEST(Serialize, RejectsOutputSizeOverflowBeforeAllocation)
{
  for (const auto &counts :
       {std::array{Buf::max_size() / sizeof(uint64_t) + 1, 0UZ},
        std::array{Buf::max_size() / sizeof(uint64_t), 1UZ},
        std::array{std::numeric_limits<size_t>::max() / sizeof(uint64_t) + 1,
                   0UZ}}) {
    auto result = try_serialize(HugeChunks{counts});
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), XdrErrorCode::kLengthExceeded);
  }
  auto padded =
      try_serialize(HugeChunks{{Buf::max_size() / sizeof(uint64_t), 0}},
                    BufView("abc", 3));
  ASSERT_FALSE(padded);
  EXPECT_EQ(padded.error(), XdrErrorCode::kLengthExceeded);
}

TEST(Serialize, AppendLengthFailureLeavesBufferUnchanged)
{
  const Buf prefix{1, 2, 3, 4, 5, 6, 7, 8};
  Buf output = prefix;
  auto *data = output.data();
  const HugeChunks value{{Buf::max_size() / sizeof(uint64_t), 0}};
  auto status = try_serialize_to(&output, value);
  ASSERT_FALSE(status);
  EXPECT_EQ(status.error(), XdrErrorCode::kLengthExceeded);
  EXPECT_EQ(output, prefix);
  EXPECT_EQ(output.data(), data);
  EXPECT_THROW(serialize_to(&output, value), XdrLengthError);
  EXPECT_EQ(output, prefix);
}

TEST(Serialize, HonorsDestinationBoundIncludingPadding)
{
  Vec<uint8_t, 12> output;
  ASSERT_TRUE(try_serialize_to(&output, uint32_t{7}, BufView("abc", 3)));
  EXPECT_EQ(output,
            (Vec<uint8_t, 12>{0, 0, 0, 7, 0, 0, 0, 3, 'a', 'b', 'c', 0}));
  const auto saved = output;
  auto result = try_serialize_to(&output, uint32_t{});
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), XdrErrorCode::kLengthExceeded);
  EXPECT_EQ(output, saved);

  Vec<uint8_t, 7> unaligned;
  result = try_serialize_to(&unaligned, BufView("abc", 3));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), XdrErrorCode::kLengthExceeded);
  EXPECT_TRUE(unaligned.empty());
  EXPECT_EQ(unaligned.capacity(), 0U);

  Vec<uint8_t, 40> after_range{0xa5};
  const Vec<u_4_12, 2> unions(2);
  result = try_serialize_to(&after_range, unions, std::array<uint64_t, 3>{});
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), XdrErrorCode::kLengthExceeded);
  EXPECT_EQ(after_range, (Vec<uint8_t, 40>{0xa5}));
  ASSERT_TRUE(
      try_serialize_to(&after_range, unions, std::array<uint64_t, 2>{}));
  EXPECT_EQ(after_range.size(), 37U);

  Vec<uint8_t, 12> view_output{0xa5};
  const std::array views{DeclaredBytes<4>{BufView("abcdefghi", 9)}};
  result = try_serialize_to(&view_output, views);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), XdrErrorCode::kLengthExceeded);
  EXPECT_EQ(view_output, (Vec<uint8_t, 12>{0xa5}));
}

TEST(Serialize, LimitsAppendedBytesIndependentlyOfDestinationCapacity)
{
  Buf output{1, 2, 3, 4, 5, 6, 7, 8};
  const auto prefix = output;
  ASSERT_TRUE((try_serialize_to<Buf::kMaxSize, 8>(&output, uint64_t{42})));
  EXPECT_TRUE(std::ranges::equal(output.subspan(0, prefix.size()), prefix));
  EXPECT_EQ(output.size(), prefix.size() + 8);
  EXPECT_EQ(getbe<uint64_t>(output.data() + prefix.size()), 42U);
  const auto saved = output;
  auto status =
      try_serialize_to<Buf::kMaxSize, 8>(&output, uint64_t{42}, uint32_t{7});
  ASSERT_FALSE(status);
  EXPECT_EQ(status.error(), XdrErrorCode::kLengthExceeded);
  EXPECT_EQ(output, saved);
}

TEST(Serialize, BoundedByteRangesUseActualSizeForTightDestinations)
{
  auto check = []<typename X>() {
    const std::array values{X(3, 'a'), X(4, 'b')};
    const Buf expected{0xa5, 0, 0, 0, 3,   'a', 'a', 'a', 0,
                       0,    0, 0, 4, 'b', 'b', 'b', 'b'};
    Vec<uint8_t, 17> output{0xa5};
    ASSERT_TRUE(try_serialize_to(&output, values));
    EXPECT_TRUE(std::ranges::equal(output, expected));

    Vec<uint8_t, 16> too_small{0xa5};
    auto *data = too_small.data();
    auto capacity = too_small.capacity();
    int visits = 0;
    auto status = try_serialize_to(&too_small, values, CountVisits{&visits});
    ASSERT_FALSE(status);
    EXPECT_EQ(status.error(), XdrErrorCode::kLengthExceeded);
    EXPECT_EQ(too_small, (Vec<uint8_t, 16>{0xa5}));
    EXPECT_EQ(too_small.data(), data);
    EXPECT_EQ(too_small.capacity(), capacity);
    EXPECT_EQ(visits, 0);
  };
  check.template operator()<Vec<uint8_t, 8>>();
  check.template operator()<BoundedStr<8>>();
  check.template operator()<Vec<uint8_t, kMaxXdrSize>>();
  check.template operator()<BoundedStr<kMaxXdrSize>>();
}

TEST(Serialize, ByteVectorsRespectWireBounds)
{
  EXPECT_EQ(detail::xdr_size_bounds<Buf>(),
            (detail::xdr_size_bounds<Vec<uint8_t, kMaxXdrSize>>()));
  EXPECT_EQ(detail::xdr_size_bounds<Str>(),
            detail::xdr_size_bounds<BoundedStr<kMaxXdrSize>>());
  if constexpr (SIZE_MAX > kMaxXdrSize) {
    EXPECT_EQ(detail::xdr_size_bounds<Buf>(),
              (detail::SizeBounds{4, kMaxXdrSize + 5}));
  }
  EXPECT_EQ(serialize(Vec<BoundedStr<0>, 64>(64)), serialize(Vec<Buf, 64>(64)));
  Vec<Str, 100> strings;
  Vec<Buf, 100> buffers;
  Vec<Box<Buf>, 100> boxed_buffers;
  Vec<Vec<uint8_t, kMaxXdrSize>, 100> wire_buffers;
  for (size_t i = 0; i < 99; ++i) {
    strings.emplace_back(i % 7, 'a' + i % 26);
    buffers.emplace_back(std::from_range, strings.back());
    boxed_buffers.emplace_back(buffers.back());
    wire_buffers.emplace_back(std::from_range, strings.back());
  }
  auto encoded = try_serialize(strings);
  ASSERT_TRUE(encoded);
  auto bytes = try_serialize(buffers);
  ASSERT_TRUE(bytes);
  EXPECT_EQ(*bytes, *encoded);
  EXPECT_EQ(serialize(boxed_buffers), *encoded);
  auto bounded = try_serialize(wire_buffers);
  ASSERT_TRUE(bounded);
  EXPECT_EQ(*bounded, *encoded);
  Vec<Str, 100> decoded;
  ASSERT_TRUE(try_deserialize(&decoded, *encoded));
  EXPECT_EQ(decoded, strings);
}

TEST(Serialize, ByteVectorLengthErrorsPrecedePayloadAccess)
{
  if constexpr (SIZE_MAX > kMaxXdrSize) {
    const size_t length = kMaxXdrSize + 1;
    // Reserve real address space without committing or reading payload pages.
    void *mapping =
        mmap(nullptr, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED)
      GTEST_SKIP() << "could not reserve address space for oversized view";
    Defer unmap([&] { munmap(mapping, length); });
    const Buf prefix{0xa5};
    for (size_t index : {0UZ, 31UZ, 32UZ, 63UZ, 64UZ, 129UZ}) {
      std::array<BufView, 130> values;
      values.fill(BufView("x", 1));
      values[index] = BufView(mapping, length);
      Buf output = prefix;
      auto *data = output.data();
      int visits = 0;
      auto status = try_serialize_to(&output, values, CountVisits{&visits});
      ASSERT_FALSE(status);
      EXPECT_EQ(status.error(), XdrErrorCode::kLengthExceeded);
      EXPECT_EQ(output, prefix);
      EXPECT_EQ(output.data(), data);
      EXPECT_EQ(visits, 0);
    }
    Vec<uint8_t, 16> output;
    std::array values{BufView(mapping, kMaxXdrSize),
                      BufView(mapping, kMaxXdrSize)};
    auto status = try_serialize_to(&output, values);
    ASSERT_FALSE(status);
    EXPECT_EQ(status.error(), XdrErrorCode::kLengthExceeded);
    EXPECT_TRUE(output.empty());
    EXPECT_EQ(output.capacity(), 0U);
  }
}

TEST(Serialize, SizeBoundsSaturate)
{
  using detail::SizeBounds;
  constexpr auto limit = detail::kNoBound;
  EXPECT_EQ((SizeBounds{4} + 8), (SizeBounds{12}));
  EXPECT_EQ((SizeBounds{4, limit} + SizeBounds{8}), (SizeBounds{12, limit}));
  EXPECT_EQ((SizeBounds{4, limit} + 1), (SizeBounds{5, limit}));
  EXPECT_EQ((SizeBounds{4, 8} * 3), (SizeBounds{12, 24}));
  EXPECT_EQ((SizeBounds{0, limit} * 2), (SizeBounds{0, limit}));
  EXPECT_EQ((SizeBounds{0} * 2), (SizeBounds{0}));
  EXPECT_EQ(SizeBounds(4, 8).zero_to(3), (SizeBounds{0, 24}));
  EXPECT_EQ(SizeBounds(0, limit).zero_to(0), (SizeBounds{0}));
}

TEST(Serialize, EmptyAndByteViews)
{
  EXPECT_EQ(xdr_size(std::monostate{}), 0UZ);
  EXPECT_TRUE(serialize(std::monostate{}).empty());
  for (size_t size = 0; size <= 8; ++size) {
    Buf bytes(size, 0xa5);
    auto encoded = serialize(BufView(bytes));
    EXPECT_EQ(encoded, serialize(bytes));
    EXPECT_EQ(encoded.size(), (size + 7) & ~3UZ);
    for (size_t i = 4 + size; i < encoded.size(); ++i)
      EXPECT_EQ(encoded[i], 0);
    BufView view;
    deserialize(&view, BufView(encoded));
    EXPECT_EQ(view.size(), size);
    EXPECT_TRUE(std::ranges::equal(view, bytes));
    if (size) {
      EXPECT_EQ(view.data(), encoded.data() + 4);
    }
  }
}

TEST(Serialize, VariableSizeSpansAndProjections)
{
  std::array<Str, 2> strings{"a", "bcdef"};
  span<Str> dynamic(strings);
  span<Str, 2> fixed(strings);
  EXPECT_EQ(serialize(dynamic), serialize(Vec<Str>(std::from_range, strings)));
  EXPECT_EQ(serialize(fixed), serialize(strings));
  EXPECT_EQ(xdr_size(dynamic), 24UZ);
  EXPECT_EQ(xdr_size(fixed), 20UZ);
  struct Record {
    Str text;
    int ignored;
  };
  std::array<Record, 2> records{{{"a", 10}, {"bcdef", 20}}};
  ProjectedView<Record, &Record::text> projected(records);
  ProjectedView<Record, &Record::text, 2> projected_fixed(records);
  EXPECT_EQ(serialize(projected), serialize(dynamic));
  EXPECT_EQ(serialize(projected_fixed), serialize(fixed));
  EXPECT_EQ(xdr_size(projected), 24UZ);
  EXPECT_EQ(xdr_size(projected_fixed), 20UZ);
}

TEST(SerializeDeathTest, InvalidUnionIsRejected)
{
  uunion value;
  union_set_discriminant(value, 99U);
  ASSERT_FALSE(union_valid(value));
  EXPECT_DEATH((void)try_serialize(value), "invalid discriminant");
  EXPECT_DEATH(serialize(value), "invalid discriminant");
}

TEST(Deserialize, InvalidBooleanAndTrailingData)
{
  bool value = false;
  for (uint32_t invalid : {2U, 0xffffffffU}) {
    auto bytes = serialize(invalid);
    EXPECT_THROW(deserialize(&value, BufView(bytes)), XdrBadInput);
  }
  auto bytes = serialize(uint32_t{1}, uint32_t{2});
  uint32_t out = 0;
  EXPECT_THROW(deserialize(&out, BufView(bytes)), XdrBadInput);
  EXPECT_EQ(deserialize_from(&out, BufView(bytes)), 4UZ);
  EXPECT_EQ(out, 1U);
}

TEST(Deserialize, TruncatedFixedAndVariableArrays)
{
  std::array<uint64_t, 2> integers{1, 2}, out{};
  auto bytes = serialize(integers);
  for (size_t size = 0; size < bytes.size(); size += 4)
    EXPECT_THROW(deserialize(&out, BufView(bytes.data(), size)), XdrBadInput);
  deserialize(&out, BufView(bytes));
  EXPECT_EQ(out, integers);

  std::array<Str, 2> strings{"a", "bcdef"}, result;
  bytes = serialize(strings);
  for (size_t size = 0; size < bytes.size(); size += 4)
    EXPECT_THROW(deserialize(&result, BufView(bytes.data(), size)),
                 XdrBadInput);
  deserialize(&result, BufView(bytes));
  EXPECT_EQ(result, strings);
}

TEST(Deserialize, ReadableTailStillRejectsLogicalTruncation)
{
  auto bytes = serialize(std::array<uint64_t, 2>{1, 2});
  std::array<uint64_t, 2> out{};
  BufViewEnd truncated(BufView(bytes.data(), 8), bytes.data() + bytes.size());
  EXPECT_EQ(truncated.bufend(), bytes.data() + bytes.size());
  EXPECT_THROW(deserialize(&out, truncated), XdrBadInput);
  // The optimized decoder may use readable tail space, but must reject it
  // when checking the logical input length at the end.
  EXPECT_EQ(out[1], 2U);
}

TEST(DeserializeDeathTest, CheckDetectsDecoderOverrunWithoutReadingMemory)
{
  std::array<uint8_t, 8> storage{};
  detail::Deserializer<false> decoder(storage.data(), storage.data() + 4,
                                      storage.data() + 4,
                                      deserialization_recursion_limit);
  decoder.p = storage.data() + 8;
  EXPECT_DEATH((void)decoder.check(), "buffer overrun");
}
