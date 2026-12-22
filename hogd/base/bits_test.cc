#include <gtest/gtest.h>

#include "hogd/base/bits.h"
#include "hogd/base/types.h"

namespace hogd {

TEST(BitsTest, Alignment)
{
  // cases without an aligned val
  uint64_t val = 0x1234;
  EXPECT_EQ(align_up(val, 0x1000), 0x2000U);
  EXPECT_EQ(align_down(val, 0x1000), 0x1000U);
  EXPECT_EQ(align_up(val, 0x200), 0x1400U);
  EXPECT_EQ(align_down(val, 0x200), 0x1200U);

  // cases with an already aligned val
  val = 0x1000;
  EXPECT_EQ(align_up(val, 0x200), 0x1000U);
  EXPECT_EQ(align_down(val, 0x200), 0x1000U);
}

TEST(BitsTest, DivideUp)
{
  EXPECT_EQ(divide_up(10U, 8U), 2U);
  EXPECT_EQ(divide_up(16U, 8U), 2U);
  EXPECT_EQ(divide_up(17U, 8U), 3U);
  EXPECT_EQ(divide_up(0U, 8U), 0U);
  EXPECT_EQ(divide_up(8U, 8U), 1U);

  EXPECT_EQ(divide_up<uint8_t>(255, 2), 128U);
}

} // namespace hogd
