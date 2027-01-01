// rocks_db_test_support.h - RocksDB access that only the indexer tests need

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <rocksdb/status.h>

#include "hogd/hog_indexer/rocks_db.h"

namespace hogd {

class RocksDbTestSupport {
public:
  RocksDbTestSupport() = delete;

  static rocksdb::Status
  drop_column_family(RocksDb &db, rocksdb::ColumnFamilyHandle *handle) noexcept;

  // Writes [value] at [key] in a database that is not open, or deletes the key
  // if there is no value.
  static rocksdb::Status
  overwrite(const std::string &path, std::string_view column_family,
            std::string_view key,
            std::optional<std::string_view> value) noexcept;

  // Reads the column families from the latest OPTIONS file.
  static rocksdb::Status
  load_latest_options(const std::string &path,
                      std::vector<RocksDb::ColumnFamily> *families) noexcept;
};

} // namespace hogd
