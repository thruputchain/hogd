#include "hogd/base/os.h"
#include <print>

extern "C" {
#ifdef __APPLE__
#include <mach/mach.h>
#include <stdlib.h>
#endif // defined(__APPLE__)
#ifdef __linux__
#include <sched.h>
#endif // defined(__linux__)
#include <unistd.h>
}

#include <cerrno>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/status.h"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "x23/debug.h"

namespace hogd {

namespace {
std::optional<size_t>
get_constrained_threadpool_size()
{
  auto threadpool_size = x23::get_debug_env("DEFAULT_THREADPOOL_SIZE");
  if (threadpool_size.empty())
    return std::nullopt;
  auto size = parse_integer<size_t>(threadpool_size);
  if (!size) {
    // cannot necessarily call error() here because the logging library may not
    // have been initialized yet
    std::println("Failed to parse DEFAULT_THREADPOOL_SIZE: {}",
                 threadpool_size);
  }
  return size;
}
} // namespace

namespace os_detail {
size_t
available_parallelism()
{
  if (auto r = get_constrained_threadpool_size())
    return *r;

#ifdef __linux__
  // sched_getaffinity() determines the number of cores the program is allowed
  // to run on based on taskset instead of the number of cores in the machine.
  cpu_set_t mask;
  if (sched_getaffinity(0, sizeof(mask), &mask) == 0)
    return CPU_COUNT(&mask);
#endif // defined(__linux__)

  // Not as accurate; only reports the number of cores in the machine.
  return std::thread::hardware_concurrency();
}

} // namespace os_detail

ErrnoStatus<ProcessStats>
read_process_stats()
{
#ifdef __linux__
  ErrnoStatus<std::string> stat = read_sys_file("/proc/self/stat");
  if (!stat)
    return stat.error();

  std::vector<std::string_view> values = split(*stat);
  bool parsed = true;
  auto parse = [&values, &parsed](size_t idx) {
    std::optional<size_t> value;
    if (idx < values.size())
      value = parse_integer<size_t>(values[idx]);
    parsed = parsed && value.has_value();
    return value.value_or(0);
  };
  ProcessStats stats{
      .utime = parse(13),
      .stime = parse(14),
      .iotime = parse(41),
      .vsize = parse(22),
      .rss = parse(23),
      .nthreads = parse(19),
  };
  if (!parsed)
    return Errno(EINVAL);
  return stats;
#else  // defined(__linux__)
  return Errno(ENOENT);
#endif // defined(__linux__)
}

// Linux reads the rss page count from /proc/self/stat and scales it by the page
// size. macOS asks the kernel for this task's resident_size via task_info().
// Any failure, or another platform, returns 0, which callers treat as "not
// reported" rather than a real size.
size_t
resident_memory_bytes()
{
#ifdef __linux__
  ErrnoStatus<ProcessStats> stats = read_process_stats();
  if (!stats) {
    return 0;
  }
  const auto page_size = static_cast<int64_t>(sysconf(_SC_PAGE_SIZE));
  if (page_size <= 0) {
    return 0;
  }
  // read_process_stats() reports rss as a page count.
  return (*stats).rss * static_cast<size_t>(page_size);
#elifdef __APPLE__
  mach_task_basic_info info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  const kern_return_t status =
      task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                reinterpret_cast<task_info_t>(&info), &count);
  if (status != KERN_SUCCESS) {
    return 0;
  }
  return static_cast<size_t>(info.resident_size);
#else  // defined(__linux__)
  return 0;
#endif // defined(__linux__)
}

std::string
read_process_name()
{
#ifdef __linux__
  ErrnoStatus<std::string> name = read_sys_file("/proc/self/comm");
  CHECK(name.has_value());
  if (!name->empty() && name->back() == '\n') {
    name->pop_back();
  }
  return *name;
#elifdef __APPLE__
  const char *name = getprogname();
  CHECK_PTR(name);
  return std::string(name);
#else  // defined(__linux__)
  CHECK(false);
#endif // defined(__linux__)
}

size_t
total_physical_memory()
{
  const auto pages = static_cast<int64_t>(sysconf(_SC_PHYS_PAGES));
  const auto page_size = static_cast<int64_t>(sysconf(_SC_PAGE_SIZE));
  if (pages <= 0 || page_size <= 0) {
    return 0;
  }
  return static_cast<size_t>(pages) * static_cast<size_t>(page_size);
}

} // namespace hogd
