#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

#include "hogd/base/io.h"
#include "hogd/rust/ramdb_ffi/bindings.h"
#include "x23/x23.h"

namespace hogd {
namespace {

TEST(RamdbFfiBuildExperiment, RoundtripThroughUnifiedLib)
{
  auto dir = Directory::open_temporary();
  ASSERT_TRUE(static_cast<bool>(dir));
  const std::filesystem::path root_path(dir->get_path());
  x23::Defer cleanup([&] {
    std::error_code ec;
    std::filesystem::remove_all(root_path, ec);
  });
  const std::string db_dir = (root_path / "rust_ramdb").string();

  const std::string key = "B" + std::string(32, 'k');
  const std::string val = "hello-rust-ramdb";
  uint64_t lsn = 0;

  int32_t rc = ramdb_ffi_smoke_roundtrip(
      db_dir.c_str(), reinterpret_cast<const uint8_t *>(key.data()), key.size(),
      42, reinterpret_cast<const uint8_t *>(val.data()), val.size(), &lsn);
  EXPECT_EQ(rc, 0);
  EXPECT_EQ(lsn, 1U);
}

} // namespace
} // namespace hogd
