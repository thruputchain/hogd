// Shared backend selection for hog_db tests.

#pragma once

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <string_view>
#include <utility>

#include "hogd/base/log.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/rust_ramdb.h"
#include "hogd/ramdb/constants.h"

namespace hogd {

class TestRamdb {
public:
  TestRamdb() = delete;

  static constexpr std::array kBackends{
      RamdbBackend::kCpp,
      RamdbBackend::kRust,
  };

  static const char *
  param_name(const testing::TestParamInfo<RamdbBackend> &info)
  {
    return info.param == RamdbBackend::kRust ? "Rust" : "Cpp";
  }

  static RAMDB open(std::string_view path, std::size_t heap_size,
                    RamdbBackend backend)
  {
    auto db = RAMDB::open(path, heap_size, 0, kDiskLogFileThreshold, backend);
    CHECK(db.has_value());
    CHECK(db->is_rust() == (backend == RamdbBackend::kRust));
    return std::move(*db);
  }
};

} // namespace hogd
