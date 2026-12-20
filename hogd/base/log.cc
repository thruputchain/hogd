#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <format>
#include <iostream>
#include <memory>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <syncstream>
#include <unistd.h>

#include "hogd/config.h"

#if HAVE_CXX_STACKTRACE
#include <stacktrace>
#endif // HAVE_CXX_STACKTRACE

#include "hogd/base/json.h"
#include "hogd/base/log.h"
#include "hogd/base/time.h"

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
  logger->vlog(LogLevel::kCritical, "\n\e[0;32m{}\e[0m", loc,
               std::make_format_args(trace));
#endif // HAVE_CXX_STACKTRACE

  logger->flush();
  // TODO(amb): do more to cleanup safely (e.g., flush to disk?)
  std::terminate();
}

} // namespace detail

namespace {

#ifndef NDEBUG
thread_local bool log_in_progress = false;

class LogRecursionGuard {
public:
  LogRecursionGuard() noexcept
  {
    if (log_in_progress) {
      constexpr std::string_view kMessage =
          "recursive logging detected; log formatters must not log\n";
      (void)::write(STDERR_FILENO, kMessage.data(), kMessage.size());
      std::abort();
    }
    log_in_progress = true;
  }

  ~LogRecursionGuard() noexcept { log_in_progress = false; }

  LogRecursionGuard(const LogRecursionGuard &) = delete;
  LogRecursionGuard &operator=(const LogRecursionGuard &) = delete;
};
#endif // NDEBUG

thread_local char log_storage[16 * 1024];

// Formats text into caller-provided storage without allocating.  Text
// that does not fit is dropped and marked with "...".
class FormatBuf {
  static constexpr std::string_view kCut = "...";

  struct Out {
    using difference_type = std::ptrdiff_t;
    FormatBuf *buf;
    Out &operator*() noexcept { return *this; }
    Out &operator++() noexcept { return *this; }
    Out operator++(int) noexcept { return *this; }
    Out &operator=(char c) noexcept
    {
      // Leave room for kCut and a newline.
      if (buf->len_ + kCut.size() + 1 < buf->storage_.size()) {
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
  template<std::size_t N> requires (N > kCut.size() + 1)
  explicit FormatBuf(char (&storage)[N]) noexcept : storage_(storage)
  {}

  // Log format strings are checked at compile time.
  // NOLINTNEXTLINE(bugprone-exception-escape)
  void vformat(std::string_view fmt, std::format_args args) noexcept
  {
    std::vformat_to(Out{this}, fmt, args);
  }
  template<typename... Args>
  void format(std::format_string<Args...> fmt, Args &&...args) noexcept
  {
    vformat(fmt.get(), std::make_format_args(args...));
  }

  std::string_view text() noexcept
  {
    std::size_t n = len_;
    if (cut_) {
      std::ranges::copy(kCut, storage_.data() + n);
      n += kCut.size();
    }
    return {storage_.data(), n};
  }

  // text() followed by a newline.
  std::string_view line() noexcept
  {
    std::size_t n = text().size();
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
                    const std::source_location &loc,
                    std::format_args args) noexcept
{
  // check if the severity is high enough
  if (level > max_level_)
    return;

#ifndef NDEBUG
  LogRecursionGuard recursion_guard;
#endif

  const UtcTime utc(std::chrono::system_clock::now());
  std::string_view filename = detail::source_basename(loc.file_name());

  // Literal escapes, since ansi_color() returns a std::string.
  FormatBuf buf(log_storage);
  buf.format("\e[1m{}\e[0;34m[{:02}{:02} {:02}:{:02}:{:02} {}:{}]\e[0m ",
             log_level_to_char(level), utc.month, utc.day, utc.hours,
             utc.minutes, utc.seconds, filename, loc.line());
  buf.vformat(fmt, args);

  // The caller may be about to report errno.
  int saved_errno = errno;
  std::string_view record = buf.line();
  ::flockfile(stderr); // NOLINT(misc-include-cleaner)
  while (!record.empty()) {
    auto written = ::write(STDERR_FILENO, record.data(), record.size());
    if (written > 0) {
      record.remove_prefix(static_cast<std::size_t>(written));
    }
    else if (written == 0 || errno != EINTR) {
      break;
    }
  }
  ::funlockfile(stderr); // NOLINT(misc-include-cleaner)
  errno = saved_errno;
}

void
ConsoleLogger::flush() noexcept
{
  // Note: cerr doesn't buffer by default, but flush just in case it was
  // configured differently.
  std::cerr.flush();
}

// The JSON envelope allocates, so running out of memory here terminates.
// NOLINTBEGIN(bugprone-exception-escape)
void
JsonConsoleLogger::vlog(LogLevel level, std::string_view fmt,
                        const std::source_location &loc,
                        std::format_args args) noexcept
{
  if (level > max_level_)
    return;

#ifndef NDEBUG
  LogRecursionGuard recursion_guard;
#endif

  const auto now = std::chrono::system_clock::now();
  const auto timestamp_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          now.time_since_epoch())
          .count();

  // TODO(mm): this is a JSON envelope around the existing printf-style log
  // message. Should be a structured-field logging API once real user workflows
  // identify which fields need first-class filtering.
  FormatBuf message(log_storage);
  message.vformat(fmt, args);

  std::string buf;
  json::Writer(buf).object([&](json::Writer &w) {
    w.field("timestamp_ms", static_cast<std::int64_t>(timestamp_ms));
    w.field("level", log_level_to_string(level));
    w.field("target", source_target(loc.file_name()));
    w.field("message", message.text());
    w.object_field("fields", [&](json::Writer &w) {
      w.field("file", detail::source_basename(loc.file_name()));
      w.field("line", static_cast<std::int64_t>(loc.line()));
    });
  });
  buf += '\n';

  std::osyncstream(std::cerr) << buf;
}
// NOLINTEND(bugprone-exception-escape)

void
JsonConsoleLogger::flush() noexcept
{
  std::cerr.flush();
}

} // namespace hogd
