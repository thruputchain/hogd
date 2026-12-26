#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <ostream>
#include <random>

#include <utility>
#include <x23/async.h>
#include <x23/format.h>
#include <x23/serialize.h>
#include <x23/vec.h>
#include <x23/x23.h>

#include "tests/xdrtest.hh"

std::default_random_engine rnd;

// This causes googletest to pretty-print XDR structures
void
PrintTo(const x23::is_xdr_type auto &obj, std::ostream *os)
{
  *os << x23::show(obj);
}

x23::Buf
random_buf()
{
  std::uniform_int_distribution<std::uint8_t> gen;
  x23::Buf ret(size_t(gen(rnd)));
  for (auto &b : ret)
    b = gen(rnd);
  return ret;
}

struct BoxTree {
  int32_t value;
  x23::Ptr<BoxTree> left;
  x23::Ptr<BoxTree> right;

  bool operator==(const BoxTree &) const noexcept = default;
};

template<size_t I, x23::references<BoxTree> T> requires (I < 3)
decltype(auto)
get(T &&t)
{
  if constexpr (I == 0)
    return (std::forward<T>(t).value);
  if constexpr (I == 1)
    return (std::forward<T>(t).left);
  if constexpr (I == 2)
    return (std::forward<T>(t).right);
}

template<>
struct std::tuple_size<BoxTree> : std::integral_constant<std::size_t, 3> {};
template<size_t I> requires (I < 3)
struct std::tuple_element<I, BoxTree> {
  using type = decltype(auto(get<I>(std::declval<BoxTree>())));
};

template<> struct x23::xdr_meta<BoxTree> {
  static constexpr XdrCategory category = XdrCategory::kStruct;
  static constexpr const char *type_name = "BoxTree";
  static constexpr std::array<std::string_view, 3> field_names{"value", "left",
                                                               "right"};
};

TEST(Deserialize, Fuzz)
{
  for (int i = 0; i < 10'000; ++i) {
    x23::Buf input = random_buf();
    input.resize(input.size() - input.size() % 4);
    test_recursive r;
    try {
      deserialize_from(&r, input);
    } catch (const x23::XdrException &) {
    }
    x23::Str s;
    try {
      deserialize_from(&s, input);
    } catch (const x23::XdrException &) {
    }
    uunion uu;
    try {
      deserialize_from(&uu, input);
    } catch (const x23::XdrException &) {
    }
  }
}

TEST(CompareStructs, BasicAssertions)
{
  EXPECT_EQ((fix_12{.i = 0, .d = 100.0}), (fix_12{.i = 0, .d = 100.0}));
  EXPECT_LE((fix_12{.i = 0, .d = 100.0}), (fix_12{.i = 0, .d = 100.0}));
  EXPECT_NE((fix_12{.i = 0, .d = 100.0}), (fix_12{.i = 1, .d = 0.0}));
  EXPECT_LT((fix_12{.i = 0, .d = 100.0}), (fix_12{.i = 1, .d = 0.0}));
  EXPECT_GT((fix_12{.i = 1, .d = 100.0}), (fix_12{.i = 1, .d = 0.0}));

  uunion ua(1);
  uunion ub(1);
  ub.one() = true;
  EXPECT_LT(ua, ub);
  ua.d(2);
  ua.two() = -100;
  EXPECT_GT(ua, ub);

  ua.d(4);
  ua.four() = "AAA";
  ub.d(4);
  ub.four() = "AAAA";
  EXPECT_LE(ua, ub);

  test_recursive r1, r2;
  EXPECT_EQ(r1, r2);
  r2.next.emplace();
  EXPECT_LT(r1, r2);

  MutualFrame mf1, mf2;
  EXPECT_EQ(mf1, mf2);

  mf1.body.which(0);
  mf2.body.which(0);
  mf1.body.success().x = 1;
  mf2.body.success().x = 2;
  EXPECT_LT(mf1, mf2);
}

TEST(RoundTrip, BasicAssertions)
{
  uptr ua(true);
  ua.val().emplace(6);
  uptr ub(false);
  EXPECT_NE(ua, ub);
  EXPECT_GT(ua, ub);

  auto buf = x23::serialize(ua);
  deserialize(&ub, buf);
  EXPECT_EQ(ua, ub);
}

namespace {

StorageDelta
make_nnint64_set_add(int64_t set, int64_t add)
{
  StorageDelta out;
  out.type(StorageDeltaType::kNonnegativeInt64SetAdd);
  out.nnint64() =
      NonnegativeInt64SetAddArgs{.set_value = set, .add_value = add};
  return out;
}

} // namespace

TEST(UnionAssign, BasicAssertion)
{
  StorageDeltaVec dv;

  dv.emplace_back();

  StorageDelta d = make_nnint64_set_add(100, 10);

  dv.back() = d;

  EXPECT_EQ(d.type(), dv.back().type());
}

TEST(UnionVisit, ActiveArmAndReferences)
{
  auto check = []<typename U>(U &u) {
    for (int tag : {4, 12}) {
      x23::union_set_discriminant(u, tag);
      x23::union_visit_arm([](auto &arm) { arm.i = 42; }, u);
      auto visit = []<typename T>(T &&value) {
        int calls = 0;
        auto read = [&]<typename A>(A &&arm) {
          static_assert(std::is_const_v<std::remove_reference_t<T>> ==
                        std::is_const_v<std::remove_reference_t<A>>);
          static_assert(std::is_lvalue_reference_v<T> ==
                        std::is_lvalue_reference_v<A>);
          ++calls;
          EXPECT_EQ(arm.i, 42);
          return arm.i;
        };
        x23::union_visit_arm(read, std::forward<T>(value));
        EXPECT_EQ(x23::union_visit_arm(read, std::forward<T>(value), -1), 42);
        EXPECT_EQ(calls, 2);
      };
      visit(u);
      visit(std::as_const(u));
      visit(std::move(u));
      visit(std::move(std::as_const(u)));
    }
  };
  u_4_12 plain;
  x23::Box<u_4_12> boxed;
  x23::Box<x23::Box<u_4_12>> nested;
  check(plain);
  check(boxed);
  check(nested);
}

TEST(UnionVisit, EmptyBoxAndInactiveArms)
{
  const x23::Box<u_4_12> active;
  int calls = 0;
  auto read = [&](const auto &arm) {
    ++calls;
    return arm.i;
  };
  x23::union_visit_arm(read, active);
  EXPECT_EQ(x23::union_visit_arm(read, active, -1), 0);
  EXPECT_EQ(calls, 2);
  EXPECT_FALSE(active.has_value());

  x23::Box<uptr> empty;
  auto unexpected = [](auto &) {
    ADD_FAILURE() << "visited an inactive union arm";
    return 1;
  };
  x23::union_visit_arm(unexpected, empty);
  EXPECT_EQ(x23::union_visit_arm(unexpected, empty, -1), -1);
  EXPECT_FALSE(empty.has_value());

  u_4_12 invalid(99);
  x23::union_visit_arm(unexpected, invalid);
  EXPECT_EQ(x23::union_visit_arm(unexpected, invalid, -1), -1);
}

TEST(CoReturnCompile, UniquePtr)
{
  auto x = [](int x) -> x23::Async<std::unique_ptr<int>> {
    auto out = std::make_unique<int>(x);
    co_return out;
  };

  auto res = x(10)();
  ASSERT_EQ(*res, 10);
}

TEST(CommentParsing, MultilineComments)
{
  // Check that multiline comments are parsed correctly
  [[maybe_unused]]
  StellarValue sv;
  sv.value = 100;

  [[maybe_unused]]
  StellarValueEnum sv_enum = StellarValueEnum::kStellarValue;
}

TEST(ExtensionPoint, CompileCheck)
{
  ParseFailure pf{};

  x23::Buf buf = x23::serialize(pf);

  try {
    deserialize(&pf, x23::BufViewEnd(buf));
  } catch (const x23::XdrException &e) {
    GTEST_FAIL() << "parse failure";
  }
}

TEST(ExtensionPoint, Constexpr)
{
  constexpr ExtensionPoint ep(0);
  static_assert(ep.v() == 0);
  constexpr ExtensionPoint ep_default{};
  static_assert(ep_default.v() == 0);
  constexpr ParseFailure pf{.ext = ExtensionPoint(0), .value = 1};
  static_assert(pf.ext.v() == 0);
  static_assert(pf.value == 1);
}

TEST(XdrPtr, Constructor)
{
  {
    x23::XdrVec<x23::Ptr<int32_t>> v;
    v.emplace_back(nullptr);
    v.emplace_back(0);
    EXPECT_FALSE(v[0]);
    EXPECT_TRUE(v[1]);
  }

  {
    x23::Ptr<x23::XdrVec<int32_t>> v{std::in_place, {0}};
    EXPECT_EQ(v.size(), 1UZ);
  }

  {
    x23::Ptr<fix_12> p{{.i = 1, .d = 2.0}};
    x23::Ptr p2{fix_12{.i = 1, .d = 2.0}};
    EXPECT_EQ(p, p2);
    x23::XdrVec<x23::Ptr<fix_12>> v{fix_12{.i = 1, .d = 2.0}, nullptr,
                                    fix_12{.i = 4, .d = 8.0}};
    EXPECT_EQ(v.size(), 3UZ);
  }
}

TEST(XdrPtr, ThreeWayCompareUsesPointeeValue)
{
  x23::Ptr<int32_t> a(7);
  x23::Ptr<int32_t> b(7);
  x23::Ptr<int32_t> c(9);

  EXPECT_EQ(a, b);
  EXPECT_TRUE((a <=> b) == 0);
  EXPECT_LT(a, c);
  EXPECT_TRUE((a <=> c) < 0);
}

namespace {

test_recursive
make_shared_ptr_test_value(std::uint64_t seed, size_t bytes)
{
  test_recursive value{};
  value.elem.resize(bytes);
  for (size_t i = 0; i < bytes; i++) {
    value.elem[i] = static_cast<char>('a' + (i + seed) % 26);
  }
  return value;
}

} // namespace

// [x23::XdrSharedPtr] exists to change who owns the bytes, not what the bytes
// are, so pin the encoding against [x23::Ptr] rather than trusting the type
// system to have meant it.
TEST(XdrSharedPtrTest, SerializesByteForByteLikeXdrPtr)
{
  const test_recursive value =
      make_shared_ptr_test_value(/*seed=*/7, /*bytes=*/37);

  const x23::Ptr<test_recursive> owned(value);
  const x23::XdrSharedPtr<test_recursive> shared(
      std::make_shared<const test_recursive>(value));

  EXPECT_EQ(x23::xdr_size(shared), x23::xdr_size(owned));
  EXPECT_EQ(x23::serialize(shared), x23::serialize(owned));
}

TEST(XdrSharedPtrTest, NullSerializesLikeNullXdrPtr)
{
  const x23::Ptr<test_recursive> owned(nullptr);
  const x23::XdrSharedPtr<test_recursive> shared;

  EXPECT_EQ(x23::xdr_size(shared), 4UL);
  EXPECT_EQ(x23::xdr_size(shared), x23::xdr_size(owned));
  EXPECT_EQ(x23::serialize(shared), x23::serialize(owned));
}

TEST(XdrSharedPtrTest, VectorMatchesVectorOfXdrPtrs)
{
  const test_recursive first =
      make_shared_ptr_test_value(/*seed=*/1, /*bytes=*/0);
  const test_recursive second =
      make_shared_ptr_test_value(/*seed=*/2, /*bytes=*/64);

  // Present/absent/present, the shape a lookup reply actually produces.
  x23::XdrVec<x23::Ptr<test_recursive>> owned;
  owned.push_back(x23::Ptr<test_recursive>(first));
  owned.push_back(nullptr);
  owned.push_back(x23::Ptr<test_recursive>(second));

  x23::XdrVec<x23::XdrSharedPtr<test_recursive>> shared;
  shared.push_back(x23::XdrSharedPtr<test_recursive>(
      std::make_shared<const test_recursive>(first)));
  shared.push_back({});
  shared.push_back(x23::XdrSharedPtr<test_recursive>(
      std::make_shared<const test_recursive>(second)));

  EXPECT_EQ(x23::xdr_size(shared), x23::xdr_size(owned));
  EXPECT_EQ(x23::serialize(shared), x23::serialize(owned));
}

// A vector of these must be usable where the wire type is a vector of
// optionals -- that is what lets an RPC handler return one.
static_assert(
    x23::serializes_like<x23::XdrVec<x23::XdrSharedPtr<test_recursive>>,
                         x23::Vec<x23::Ptr<test_recursive>, 0xffffffff>>);

TEST(XdrSharedPtrTest, SharesTheOriginalObjectRatherThanCopyingIt)
{
  const std::shared_ptr<const test_recursive> value =
      std::make_shared<const test_recursive>(
          make_shared_ptr_test_value(/*seed=*/3, /*bytes=*/16));

  const x23::XdrSharedPtr<test_recursive> shared(value);

  EXPECT_EQ(shared.get(), value.get());
  EXPECT_EQ(value.use_count(), 2L);
}

TEST(Box, RecursiveRoundTrip)
{
  BoxTree tree{
      .value = 1,
      .left = BoxTree{.value = 2},
      .right = BoxTree{.value = 3, .left = BoxTree{.value = 4}},
  };

  x23::Box<BoxTree> boxed(tree);
  auto buf = x23::serialize(boxed);

  auto plain_buf = x23::serialize(tree);
  EXPECT_EQ(buf, plain_buf);

  x23::Box<BoxTree> result;
  x23::deserialize(&result, buf);
  EXPECT_EQ(*result, tree);
}

TEST(Box, GeneratedBoxExpr)
{
  using enum box_expr_type;

  // Build expression tree: (1 + 2)
  box_expr one(kBoxLiteral);
  one.literal() = 1;
  box_expr two(kBoxLiteral);
  two.literal() = 2;

  box_add_args args;
  args.left = one;
  args.right = two;

  box_expr add(kBoxAdd);
  add.add() = x23::Box<box_add_args>(std::move(args));

  auto buf = x23::serialize(add);
  box_expr result;
  x23::deserialize(&result, buf);
  EXPECT_EQ(result, add);
  EXPECT_EQ((*result.add())->left.literal(), 1);
  EXPECT_EQ((*result.add())->right.literal(), 2);
}
