#include "hogd/test_ffi/logger.h"

#include <format>
#include <source_location>
#include <string_view>

#include "hogd/base/log.h"

namespace hogd {

void
ThreadsafeLogger::vlog(LogLevel level, std::string_view fmt,
                       const std::source_location &loc,
                       std::format_args args) noexcept
{
  if (level > max_level_)
    return;
  console_.vlog(level, fmt, loc, args);
}

void
ThreadsafeLogger::flush() noexcept
{
  console_.flush();
}

} // namespace hogd
