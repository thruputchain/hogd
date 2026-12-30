#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>

#include <unistd.h>

#include "x23/mvar.h"
#include "x23/progname.h"

#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <sys/syslimits.h>
#include <vector> // IWYU pragma: keep
#endif

namespace x23 {

struct ProgNames {
  std::string path;
  std::string name;
};

// Locked because test_ffi entry points can reach getprogname() (via
// DebugFd) on several threads at once, and both names are computed lazily.
static MVar<ProgNames> prognames;

std::filesystem::path
find_exe(std::filesystem::path prog)
{
  namespace fs = std::filesystem;

  if (prog.empty() || prog.is_absolute())
    return prog;
  if (std::distance(prog.begin(), prog.end()) > 1)
    return fs::absolute(prog);

  std::string_view pathsv{};
  if (const char *p = (std::getenv("PATH")))
    pathsv = p;

  for (auto part : std::views::split(pathsv, ':')) {
    std::filesystem::path dir{std::string_view(part)};
    if (dir.empty())
      dir = ".";
    fs::path exe = dir / prog;
    std::error_code ec;
    if (::access(exe.c_str(), X_OK) == 0 && fs::is_regular_file(exe, ec))
      return exe;
  }
  return prog; // not found
}

#ifdef __APPLE__

// mac-specific utilities for getting path to the current program
static std::string
get_executable_path()
{
  uint32_t size = 0;
  // First call with nullptr to get the buffer size
  _NSGetExecutablePath(nullptr, &size);

  std::vector<char> buffer;
  buffer.resize(size);

  if (_NSGetExecutablePath(buffer.data(), &size) != 0) {
    // Shouldn't happen since we resized
    return {};
  }
  // NOLINTBEGIN(misc-include-cleaner)
  // Canonicalize the path (resolve symlinks, etc.)
  char resolved[PATH_MAX];
  if (realpath(buffer.data(), resolved)) {
    return std::string(resolved);
  }
  // fallback to possibly non-canonical path
  return std::string(buffer.data());
  // NOLINTEND(misc-include-cleaner)
}

#endif

void
setprogpath(std::string_view argv0)
{
  auto names = prognames.take();
  if (auto p = argv0.find_last_of('/'); p != argv0.npos) {
    names->path = argv0;
    names->name = std::string(argv0.begin() + p + 1, argv0.end());
  }
  else {
    names->name = argv0;
    names->path = find_exe(names->name);
  }
}

static const std::string &
getprogpath(ProgNames &names)
{
  std::string &progpath = names.path;
  if (progpath.empty()) {
#ifdef __APPLE__
    progpath = get_executable_path();
#elifdef HAVE_GETPROGNAME
    progpath = find_exe(::getprogname());
#else  // !HAVE_GETPROGNAME
    std::string buf(1024UZ, '\0');
    for (;;) {
      auto n = readlink("/proc/self/exe", buf.data(), buf.size());
      if (size_t(n) == buf.size()) {
        buf.resize(2 * buf.size());
        continue;
      }
      if (n > 0)
        progpath.assign(buf.data(), n);
      break;
    }
#endif // !HAVE_GETPROGNAME
  }
  return progpath;
}

const std::string &
getprogpath()
{
  return prognames.with([](ProgNames &names) -> const std::string & {
    return getprogpath(names);
  });
}

const std::string &
getprogname()
{
  return prognames.with([](ProgNames &names) -> const std::string & {
    if (names.name.empty())
      names.name =
          std::filesystem::path(getprogpath(names)).filename().string();
    return names.name;
  });
}

} // namespace x23
