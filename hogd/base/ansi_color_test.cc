#include "hogd/base/ansi_color.h"

#include <gtest/gtest.h>

namespace hogd {
namespace {

TEST(AnsiColorTest, BuildsEscapeCodes)
{
  EXPECT_EQ(AnsiColor::color<Style::kBold>(), "\e[1m");
  EXPECT_EQ((AnsiColor::color<Style::kNormal, Color::kBlue>()), "\e[0;34m");
  EXPECT_EQ((AnsiColor::color<Style::kUnderline, Color::kBrightWhite,
                              Color::kBrightRed>()),
            "\e[4;97;101m");
}

} // namespace
} // namespace hogd
