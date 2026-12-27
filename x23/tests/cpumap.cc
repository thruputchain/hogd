#include <cerrno>
#include <cstdarg>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>

#include <gtest/gtest.h>

#include "x23/cpumap.h"
#include "x23/fileio.h"

using namespace x23;

namespace {

const char *fixture_root;
std::optional<int> reads_before_failure;

class CpuTopology : public testing::Test {
public:
  static std::string redirect(const char *path)
  {
    if (fixture_root && std::string_view(path).starts_with(kCpuRoot))
      return std::string(fixture_root).append(path + kCpuRoot.size());
    return path;
  }

protected:
  std::string root_;

  void SetUp() override
  {
    char name[] = "cpumap-XXXXXX";
    ASSERT_NE(mkdtemp(name), nullptr);
    root_ = name;
    fixture_root = root_.c_str();
  }

  void TearDown() override
  {
    fixture_root = nullptr;
    reads_before_failure.reset();
    if (!root_.empty()) {
      std::error_code err;
      std::filesystem::remove_all(root_, err);
      EXPECT_FALSE(err) << err.message();
    }
  }

  bool put(std::filesystem::path path, std::string_view data)
  {
    path = std::filesystem::path(root_) / path;
    std::error_code err;
    std::filesystem::create_directories(path.parent_path(), err);
    return !err && writefile(path, data).has_value();
  }
};

} // namespace

// Interpose libc calls made inside both the executable and the C++ library.
extern "C" DIR *
opendir(const char *path)
{
  static const auto real =
      reinterpret_cast<decltype(&opendir)>(dlsym(RTLD_NEXT, "opendir"));
  return real(CpuTopology::redirect(path).c_str());
}

extern "C" dirent *
readdir(DIR *dir)
{
  static const auto real =
      reinterpret_cast<decltype(&readdir)>(dlsym(RTLD_NEXT, "readdir"));
  if (reads_before_failure) {
    if (*reads_before_failure == 0) {
      reads_before_failure.reset();
      errno = EIO;
      return nullptr;
    }
    --*reads_before_failure;
  }
  return real(dir);
}

extern "C" int
open(const char *path, int flags, ...)
{
  static const auto real =
      reinterpret_cast<decltype(&open)>(dlsym(RTLD_NEXT, "open"));
  mode_t mode{};
  if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
    va_list args;
    va_start(args, flags);
    mode = va_arg(args, mode_t);
    va_end(args);
  }
  return real(CpuTopology::redirect(path).c_str(), flags, mode);
}

extern "C" int
openat(int dirfd, const char *path, int flags, ...)
{
  static const auto real =
      reinterpret_cast<decltype(&openat)>(dlsym(RTLD_NEXT, "openat"));
  mode_t mode{};
  if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
    va_list args;
    va_start(args, flags);
    mode = va_arg(args, mode_t);
    va_end(args);
  }
  return real(dirfd, CpuTopology::redirect(path).c_str(), flags, mode);
}

extern "C" int
__open_2(const char *path, int flags)
{
  return open(path, flags);
}

extern "C" int
__openat_2(int dirfd, const char *path, int flags)
{
  return openat(dirfd, path, flags);
}

TEST_F(CpuTopology, EqualIdsShareBuckets)
{
  ASSERT_TRUE(put("cpu0/topology/core_id", "7\n"));
  ASSERT_TRUE(put("cpu1/topology/core_id", "9\n"));
  ASSERT_TRUE(put("cpu2/topology/core_id", "7\n"));
  ASSERT_TRUE(put("cpu3/topology/core_id", "11\n"));
  auto map = make_cpu_map("topology/core_id");
  ASSERT_EQ(map.get_map().size(), 4UZ);
  EXPECT_EQ(map.nbuckets(), 3U);
  EXPECT_EQ(map.bucket(0), map.bucket(2));
  EXPECT_NE(map.bucket(0), map.bucket(1));
  EXPECT_NE(map.bucket(0), map.bucket(3));
  EXPECT_NE(map.bucket(1), map.bucket(3));
  EXPECT_EQ(map.cpuset(map.bucket(0)).count(), 2);
  EXPECT_TRUE(map.cpuset(map.bucket(0)).isset(2));
}

TEST_F(CpuTopology, MalformedDirectoryNamesAreIgnored)
{
  ASSERT_TRUE(put("cpu0/topology/core_id", "0"));
  ASSERT_TRUE(put("cpu1/topology/core_id", "1"));
  for (const char *name : {"cpu", "cpufreq", "cpuidle", "cpu-1", "cpu+2",
                           "cpu2junk", "cpu2147483648"}) {
    std::error_code err;
    std::filesystem::create_directory(std::filesystem::path(root_) / name, err);
    ASSERT_FALSE(err);
  }
  auto map = make_cpu_map("topology/core_id");
  EXPECT_EQ(map.get_map().size(), 2UZ);
  EXPECT_EQ(map.nbuckets(), 2U);
}

TEST_F(CpuTopology, MissingOrEmptyInventoryFallsBack)
{
  EXPECT_EQ(make_cpu_map("topology/core_id").get_map(), (Vec{0}));
  ASSERT_TRUE(put("cpu0/topology/core_id", "0"));
  ASSERT_TRUE(put("cpu1/online", "1"));
  EXPECT_EQ(make_cpu_map("topology/core_id").get_map(), (Vec{0}));
  std::error_code err;
  std::filesystem::remove_all(root_, err);
  ASSERT_FALSE(err);
  EXPECT_EQ(make_cpu_map("topology/core_id").get_map(), (Vec{0}));
  ASSERT_TRUE(writefile(root_, std::string_view("not a directory")));
  EXPECT_EQ(make_cpu_map("topology/core_id").get_map(), (Vec{0}));
}

TEST_F(CpuTopology, CpuNumberGapsAndUnsupportedNumbersFallBack)
{
  ASSERT_TRUE(put("cpu0/topology/core_id", "0"));
  ASSERT_TRUE(put("cpu2/topology/core_id", "1"));
  EXPECT_EQ(make_cpu_map("topology/core_id").get_map(), (Vec{0}));
  ASSERT_TRUE(put("cpu1/topology/core_id", "1"));
  ASSERT_EQ(make_cpu_map("topology/core_id").nbuckets(), 2U);
  ASSERT_TRUE(put(std::format("cpu{}/topology/core_id", CpuSet::kNCPUs), "2"));
  EXPECT_EQ(make_cpu_map("topology/core_id").get_map(), (Vec{0}));
}

TEST_F(CpuTopology, HighestCacheIndexDeterminesBuckets)
{
  ASSERT_TRUE(put("cpu0/cache/index2/shared_cpu_map", "3\n"));
  ASSERT_TRUE(put("cpu1/cache/index2/shared_cpu_map", "3\n"));
  ASSERT_TRUE(put("cpu0/cache/index4/shared_cpu_map", "1\n"));
  ASSERT_TRUE(put("cpu1/cache/index4/shared_cpu_map", "2\n"));
  for (const char *name :
       {"index", "index-1", "index+5", "index9junk", "index2147483648"}) {
    std::error_code err;
    std::filesystem::create_directory(std::filesystem::path(root_) /
                                          "cpu0/cache" / name,
                                      err);
    ASSERT_FALSE(err);
  }
  auto map = make_llc_map();
  ASSERT_EQ(map.get_map().size(), 2UZ);
  EXPECT_EQ(map.nbuckets(), 2U);
  EXPECT_NE(map.bucket(0), map.bucket(1));
}

TEST_F(CpuTopology, DirectoryReadFailuresDiscardPartialResults)
{
  ASSERT_TRUE(put("cpu0/topology/core_id", "0"));
  ASSERT_TRUE(put("cpu1/topology/core_id", "1"));
  reads_before_failure = 4;
  EXPECT_EQ(make_cpu_map("topology/core_id").get_map(), (Vec{0}));
  EXPECT_FALSE(reads_before_failure);
  EXPECT_EQ(make_cpu_map("topology/core_id").nbuckets(), 2U);

  ASSERT_TRUE(put("cpu0/cache/index2/shared_cpu_map", "1"));
  ASSERT_TRUE(put("cpu1/cache/index2/shared_cpu_map", "2"));
  reads_before_failure = 3;
  EXPECT_EQ(make_llc_map().get_map(), (Vec{0}));
  EXPECT_FALSE(reads_before_failure);
  EXPECT_EQ(make_llc_map().nbuckets(), 2U);
}

TEST_F(CpuTopology, MissingOrEmptyCacheInventoryFallsBack)
{
  EXPECT_EQ(make_llc_map().get_map(), (Vec{0}));
  std::error_code err;
  std::filesystem::create_directories(std::filesystem::path(root_) /
                                          "cpu0/cache",
                                      err);
  ASSERT_FALSE(err);
  EXPECT_EQ(make_llc_map().get_map(), (Vec{0}));
}
