#include "hogd/hog_indexer/rocks_db_test_support.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <rocksdb/db.h> // NOLINT(misc-header-include-cycle)
#include <rocksdb/options.h>
#include <rocksdb/slice.h>
#include <rocksdb/status.h>
#include <rocksdb/utilities/options_util.h>

#include "hogd/hog_indexer/rocks_db.h"

// These functions are noexcept to end the process if RocksDB throws.
// NOLINTBEGIN(bugprone-exception-escape)

namespace hogd {

rocksdb::Status
RocksDbTestSupport::drop_column_family(
    RocksDb &db, rocksdb::ColumnFamilyHandle *handle) noexcept
{
  return db.db_->DropColumnFamily(handle);
}

rocksdb::Status
RocksDbTestSupport::overwrite(const std::string &path,
                              std::string_view column_family,
                              std::string_view key,
                              std::optional<std::string_view> value) noexcept
{
  const rocksdb::Options options;
  std::vector<std::string> names;
  rocksdb::Status status = RocksDb::ListColumnFamilies(options, path, &names);
  if (!status.ok())
    return status;
  std::vector<RocksDb::ColumnFamily> families;
  families.reserve(names.size());
  for (const std::string &name : names)
    families.push_back({.name = name, .options = {}});
  std::vector<rocksdb::ColumnFamilyHandle *> handles;
  std::unique_ptr<RocksDb> db;
  status = RocksDb::Open(options, path, families, &handles, &db);
  if (!status.ok())
    return status;
  const auto selected = std::ranges::find(names, column_family);
  if (selected == names.end()) {
    status = rocksdb::Status::NotFound("no such column family");
  }
  else {
    rocksdb::ColumnFamilyHandle *handle = handles[selected - names.begin()];
    const rocksdb::Slice key_slice(key.data(), key.size());
    status = value
                 ? db->Put(rocksdb::WriteOptions(), handle, key_slice,
                           rocksdb::Slice(value->data(), value->size()))
                 : db->db_->Delete(rocksdb::WriteOptions(), handle, key_slice);
  }
  for (rocksdb::ColumnFamilyHandle *handle : handles) {
    const rocksdb::Status destroyed = db->DestroyColumnFamilyHandle(handle);
    if (status.ok())
      status = destroyed;
  }
  return status;
}

rocksdb::Status
RocksDbTestSupport::load_latest_options(
    const std::string &path,
    std::vector<RocksDb::ColumnFamily> *families) noexcept
{
  const rocksdb::ConfigOptions config;
  rocksdb::DBOptions db_options;
  std::vector<rocksdb::ColumnFamilyDescriptor> descriptors;
  rocksdb::Status status =
      rocksdb::LoadLatestOptions(config, path, &db_options, &descriptors);
  for (const rocksdb::ColumnFamilyDescriptor &descriptor : descriptors) {
    families->push_back(
        {.name = descriptor.name, .options = descriptor.options});
  }
  return status;
}

} // namespace hogd

// NOLINTEND(bugprone-exception-escape)
