#include <gtest/gtest.h>

#include <string>
#include <type_traits>
#include <utility>

#include "hogd/base/unique_function.h"

namespace hogd {

TEST(UniqueFunction, Basics)
{
  // check a basic function with captures
  int foo = 0;
  UniqueFunction<void()> fn = [&foo] { foo = 1; };
  fn();
  EXPECT_EQ(foo, 1);

  // check a function with a non-copyable object
  std::string str("test");
  fn = [&foo, moved_str = std::move(str)] { foo = moved_str.size(); };
  fn();
  EXPECT_EQ(foo, 4);

  // check nullptr assignment
  fn = nullptr;
  EXPECT_FALSE(fn);

  // check a function with arguments
  UniqueFunction<void(int)> fn2 = [&foo](int n) { foo += n; };
  fn2(10);
  EXPECT_EQ(foo, 14);
}

TEST(UniqueFunction, NoexceptSignatureRejectsThrowingCallable)
{
  using Fn = UniqueFunction<int(int) const noexcept>;
  auto may_throw = [](int n) { return n; };
  static_assert(!std::is_constructible_v<Fn, decltype(may_throw)>);

  const Fn fn = [](int n) noexcept { return n; };
  int arg = 7;
  EXPECT_EQ(fn(arg), 7);
}

TEST(UniqueFunction, NullptrComparison)
{
  // A default-constructed (null) UniqueFunction should compare equal to nullptr
  UniqueFunction<void()> null_fn;
  EXPECT_TRUE(null_fn == nullptr);

  // A non-null UniqueFunction should NOT compare equal to nullptr
  UniqueFunction<void()> valid_fn = [] {};
  EXPECT_FALSE(valid_fn == nullptr);
}

} // namespace hogd
