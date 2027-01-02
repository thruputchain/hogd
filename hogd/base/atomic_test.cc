#include <gtest/gtest.h>

#include <limits>

#include "hogd/base/atomic.h"
#include "hogd/base/types.h"

namespace hogd {

// Atomic16B is GccAtomic16B on GCC and std::atomic on Clang (see atomic.h), so
// these tests cover whichever one the build uses.
TEST(Atomic16BTest, OperatorPlusEqualsReturnsNewValue)
{
  Atomic16B<int128_t> a(int128_t{10});
  int128_t result = (a += int128_t{5});
  EXPECT_EQ(result, int128_t{15});
  EXPECT_EQ(a.load(), int128_t{15});
}

TEST(Atomic16BTest, OperatorMinusEqualsReturnsNewValue)
{
  Atomic16B<int128_t> a(int128_t{10});
  int128_t result = (a -= int128_t{3});
  EXPECT_EQ(result, int128_t{7});
  EXPECT_EQ(a.load(), int128_t{7});
}

TEST(Atomic16BTest, OperatorPlusEqualsWithLargeArg)
{
  Atomic16B<int128_t> a(int128_t{100});
  int128_t result = (a += int128_t{200});
  EXPECT_EQ(result, int128_t{300});
  EXPECT_EQ(a.load(), int128_t{300});
}

TEST(Atomic16BTest, OperatorMinusEqualsWithLargeArg)
{
  Atomic16B<int128_t> a(int128_t{500});
  int128_t result = (a -= int128_t{200});
  EXPECT_EQ(result, int128_t{300});
  EXPECT_EQ(a.load(), int128_t{300});
}

TEST(Atomic16BTest, FetchAddWrapsAcrossInt128Max)
{
  Atomic16B<int128_t> a(std::numeric_limits<int128_t>::max());
  int128_t old = a.fetch_add(int128_t{100});

  EXPECT_EQ(old, std::numeric_limits<int128_t>::max());
  EXPECT_EQ(a.load(), std::numeric_limits<int128_t>::min() + 99);
}

TEST(Atomic16BTest, FetchSubWrapsAcrossInt128Min)
{
  Atomic16B<int128_t> a(std::numeric_limits<int128_t>::min());
  int128_t old = a.fetch_sub(int128_t{1});

  EXPECT_EQ(old, std::numeric_limits<int128_t>::min());
  EXPECT_EQ(a.load(), std::numeric_limits<int128_t>::max());
}

} // namespace hogd
