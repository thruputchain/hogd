// ansi_color.h support for ANSI color codes

#pragma once

#include <array>
#include <charconv>
#include <cstddef>
#include <string_view>
#include <utility>

namespace hogd {

enum class Color {
  kBlack = 0,
  kRed = 1,
  kGreen = 2,
  kYellow = 3,
  kBlue = 4,
  kPurple = 5,
  kCyan = 6,
  kWhite = 7,
  kBrightBlack = 60,
  kBrightRed = 61,
  kBrightGreen = 62,
  kBrightYellow = 63,
  kBrightBlue = 64,
  kBrightPurple = 65,
  kBrightCyan = 66,
  kBrightWhite = 67,
};

enum class Style {
  kNormal = 0,
  kBold = 1,
  kItalic = 3,
  kUnderline = 4,
};

// AnsiColor builds ANSI escape codes at compile time.
class AnsiColor {
public:
  AnsiColor() = delete;

  // color returns an ansi code that sets a style.
  template<Style S> static constexpr std::string_view color()
  {
    return code<static_cast<int>(S)>();
  }

  // color returns an ansi code that sets a style and foreground color.
  template<Style S, Color Fg> static constexpr std::string_view color()
  {
    return code<static_cast<int>(S), static_cast<int>(Fg) + kColorOffset>();
  }

  // color returns an ansi code that sets a style, foreground color, and
  // background color.
  template<Style S, Color Fg, Color Bg>
  static constexpr std::string_view color()
  {
    return code<static_cast<int>(S), static_cast<int>(Fg) + kColorOffset,
                static_cast<int>(Bg) + kBackgroundOffset>();
  }

  // reset returns an ansi code that sets the style and color to normal.
  static constexpr std::string_view reset() { return "\e[0m"; }

private:
  static constexpr int kColorOffset = 30;
  static constexpr int kBackgroundOffset = 40;

  // The escape code "\e[P;...;Pm" for the parameters Ps.
  template<int... Ps>
  static constexpr auto kCode = [] {
    // '\e' and 'm', plus a separator and up to three digits per parameter.
    std::array<char, 2 + (4 * sizeof...(Ps))> text{};
    std::size_t len = 0;
    text[len++] = '\e';
    char separator = '[';
    for (int p : {Ps...}) {
      text[len++] = separator;
      separator = ';';
      len = std::to_chars(text.data() + len, text.data() + text.size(), p).ptr -
            text.data();
    }
    text[len++] = 'm';
    return std::pair{text, len};
  }();

  template<int... Ps> static constexpr std::string_view code()
  {
    const auto &[text, len] = kCode<Ps...>;
    return {text.data(), len};
  }
};

} // namespace hogd
