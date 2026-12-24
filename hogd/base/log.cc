#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <format>
#include <iostream>
#include <iterator>
#include <memory>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <syncstream>
#include <tuple>
#include <unistd.h>
#include <utility>

#include "hogd/config.h"

#if HAVE_CXX_STACKTRACE
#include <stacktrace>
#endif // HAVE_CXX_STACKTRACE

#include "hogd/base/ansi_color.h"
#include "hogd/base/cleanup.h"
#include "hogd/base/json.h"
#include "hogd/base/log.h"
#include "hogd/base/time.h"
#include "x23/fileio.h"
#include "x23/vec.h"

namespace hogd {

namespace detail {

// logger is the logging implementation currently in use.
std::unique_ptr<Logger> logger;

[[noreturn]] void
do_panic(std::string_view fmt, const std::source_location &loc,
         std::format_args args) noexcept
{
  // If you are segfaulting on the line below, it is likely because you have not
  // called [log_init()], so [logger] is a [nullptr].
  logger->vlog(LogLevel::kCritical, fmt, loc, args);

#if HAVE_CXX_STACKTRACE
  // The trace allocates, so it goes out after the message.
  auto trace = std::stacktrace::current(2);
  auto green = AnsiColor::color<Style::kNormal, Color::kGreen>();
  auto reset = AnsiColor::reset();
  logger->vlog(LogLevel::kCritical, "\n{}{}{}", loc,
               std::make_format_args(green, trace, reset));
#endif // HAVE_CXX_STACKTRACE

  detail::logger->flush();
  // TODO(amb): do more to cleanup safely (e.g., flush to disk?)
  std::terminate();
}

} // namespace detail

namespace {

#ifndef NDEBUG
thread_local bool log_in_progress = false;
#endif // NDEBUG

thread_local char log_storage[16 * 1024];

// Formats text into caller-provided storage without allocating.  Text
// that does not fit is dropped and marked with "...".
class FormatBuf {
  static constexpr std::string_view kCut = "...";
  // Room kept for kCut and a newline.
  static constexpr std::size_t kReserve = kCut.size() + 1;

  struct Out {
    using difference_type = std::ptrdiff_t;
    FormatBuf *buf;
    Out &operator*() { return *this; }
    Out &operator++() { return *this; }
    Out operator++(int) { return *this; }
    Out &operator=(char c)
    {
      if (buf->len_ + kReserve < buf->storage_.size()) {
        buf->storage_[buf->len_++] = c;
      }
      else {
        buf->cut_ = true;
      }
      return *this;
    }
  };

  std::span<char> storage_;
  std::size_t len_ = 0;
  bool cut_ = false;

public:
  template<std::size_t N> requires (N > kReserve)
  explicit FormatBuf(char (&storage)[N]) : storage_(storage)
  {}

  void vformat(std::string_view fmt, std::format_args args)
  {
    std::vformat_to(Out{this}, fmt, args);
  }
  template<typename... Args>
  void format(std::format_string<Args...> fmt, Args &&...args)
  {
    vformat(fmt.get(), std::make_format_args(args...));
  }

  // The text so far, ending in a newline.
  std::string_view line()
  {
    std::size_t n = len_;
    if (cut_)
      n += kCut.copy(storage_.data() + n, kCut.size());
    storage_[n] = '\n';
    return {storage_.data(), n + 1};
  }
};

constexpr std::string_view
log_level_to_string(LogLevel level)
{
  using enum LogLevel;
  switch (level) {
  case kCritical:
    return "critical";
  case kError:
    return "error";
  case kWarn:
    return "warn";
  case kInfo:
    return "info";
  case kDebug:
    return "debug";
  case kTrace:
    return "trace";
  default:
    return "unknown";
  }
}

std::string_view
source_target(std::string_view path)
{
  constexpr std::string_view kHogdPrefix = "hogd/";

  std::size_t start = path.rfind(kHogdPrefix);
  if (start != std::string_view::npos) {
    start += kHogdPrefix.size();
  }
  else {
    start = 0;
  }

  // Build-tree and installed paths differ, so derive the subsystem from the
  // source path suffix under `hogd/` instead of requiring an absolute prefix.
  std::size_t end = path.find('/', start);
  std::string_view target = end == std::string_view::npos
                                ? path.substr(start)
                                : path.substr(start, end - start);
  if (target.ends_with(".cc") || target.ends_with(".h")) {
    return "hogd";
  }
  return target.empty() ? std::string_view("hogd") : target;
}

} // namespace

void
ConsoleLogger::vlog(LogLevel level, std::string_view fmt,
                    const std::source_location &loc, std::format_args args)
{
  // check if the severity is high enough
  if (level > max_level_)
    return;

#ifndef NDEBUG
  if (std::exchange(log_in_progress, true)) {
    constexpr std::string_view kMessage =
        "recursive logging detected; log formatters must not log\n";
    std::ignore = ::write(STDERR_FILENO, kMessage.data(), kMessage.size());
    std::abort();
  }
  Defer clear_log_in_progress([] { log_in_progress = false; });
#endif

  const UtcTime utc(std::chrono::system_clock::now());
  std::string_view filename = detail::source_basename(loc.file_name());

  FormatBuf buf(log_storage);
  buf.format("{}{}{}[{:02}{:02} {:02}:{:02}:{:02} {}:{}]{} ",
             AnsiColor::color<Style::kBold>(), log_level_to_char(level),
             AnsiColor::color<Style::kNormal, Color::kBlue>(), utc.month,
             utc.day, utc.hours, utc.minutes, utc.seconds, filename, loc.line(),
             AnsiColor::reset());
  buf.vformat(fmt, args);

  ::flockfile(stderr); // NOLINT(misc-include-cleaner)
  std::ignore = x23::fullwrite(STDERR_FILENO, x23::BufView(buf.line()));
  ::funlockfile(stderr); // NOLINT(misc-include-cleaner)
}

void
ConsoleLogger::flush()
{
  // Note: cerr doesn't buffer by default, but flush just in case it was
  // configured differently.
  std::cerr.flush();
}

void
JsonConsoleLogger::vlog(LogLevel level, std::string_view fmt,
                        const std::source_location &loc, std::format_args args)
{
  if (level > max_level_)
    return;

  const auto now = std::chrono::system_clock::now();
  const auto timestamp_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          now.time_since_epoch())
          .count();

  // TODO(mm): this is a JSON envelope around the existing printf-style log
  // message. Should be a structured-field logging API once real user workflows
  // identify which fields need first-class filtering.
  std::string message;
  std::vformat_to(std::back_inserter(message), fmt, args);

  std::string buf;
  json::Writer(buf).object([&](json::Writer &w) {
    w.field("timestamp_ms", static_cast<std::int64_t>(timestamp_ms));
    w.field("level", log_level_to_string(level));
    w.field("target", source_target(loc.file_name()));
    w.field("message", message);
    w.object_field("fields", [&](json::Writer &w) {
      w.field("file", detail::source_basename(loc.file_name()));
      w.field("line", static_cast<std::int64_t>(loc.line()));
    });
  });
  std::format_to(std::back_inserter(buf), "\n");

  std::osyncstream(std::cerr) << buf;
}

void
JsonConsoleLogger::flush()
{
  std::cerr.flush();
}

} // namespace hogd
