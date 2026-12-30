#include "hogd/hog_indexer/rocks_db.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <rocksdb/db.h> // NOLINT(misc-header-include-cycle)
#include <rocksdb/iterator.h>
#include <rocksdb/options.h>
#include <rocksdb/slice.h>
#include <rocksdb/status.h>
#include <rocksdb/write_batch.h>

// These functions are noexcept to end the process if RocksDB throws.
// NOLINTBEGIN(bugprone-exception-escape,bugprone-unhandled-exception-at-new)

namespace hogd {

const std::string &RocksDb::Properties::kTotalSstFilesSize =
    rocksdb::DB::Properties::kTotalSstFilesSize;
const std::string &RocksDb::Properties::kLiveSstFilesSize =
    rocksdb::DB::Properties::kLiveSstFilesSize;
const std::string &RocksDb::Properties::kSizeAllMemTables =
    rocksdb::DB::Properties::kSizeAllMemTables;
const std::string &RocksDb::Properties::kCurSizeAllMemTables =
    rocksdb::DB::Properties::kCurSizeAllMemTables;
const std::string &RocksDb::Properties::kEstimateTableReadersMem =
    rocksdb::DB::Properties::kEstimateTableReadersMem;
const std::string &RocksDb::Properties::kEstimateNumKeys =
    rocksdb::DB::Properties::kEstimateNumKeys;

RocksDb::RocksDb(rocksdb::DB *db) : db_(db)
{}

RocksDb::~RocksDb() = default;

rocksdb::Status
RocksDb::ListColumnFamilies(const rocksdb::DBOptions &options,
                            const std::string &path,
                            std::vector<std::string> *names) noexcept
{
  return rocksdb::DB::ListColumnFamilies(options, path, names);
}

rocksdb::Status
RocksDb::Open(const rocksdb::Options &options, const std::string &path,
              std::unique_ptr<RocksDb> *db) noexcept
{
  rocksdb::DB *raw = nullptr;
  rocksdb::Status status = rocksdb::DB::Open(options, path, &raw);
  if (status.ok())
    db->reset(new RocksDb(raw));
  return status;
}

rocksdb::Status
RocksDb::Open(const rocksdb::DBOptions &options, const std::string &path,
              const std::vector<ColumnFamily> &column_families,
              std::vector<rocksdb::ColumnFamilyHandle *> *handles,
              std::unique_ptr<RocksDb> *db) noexcept
{
  std::vector<rocksdb::ColumnFamilyDescriptor> descriptors;
  descriptors.reserve(column_families.size());
  for (const ColumnFamily &family : column_families)
    descriptors.emplace_back(family.name, family.options);
  rocksdb::DB *raw = nullptr;
  rocksdb::Status status =
      rocksdb::DB::Open(options, path, descriptors, handles, &raw);
  if (status.ok())
    db->reset(new RocksDb(raw));
  return status;
}

std::string
RocksDb::GetColumnFamilyName(const rocksdb::ColumnFamilyHandle &handle) noexcept
{
  return handle.GetName();
}

rocksdb::Status
RocksDb::CreateColumnFamily(const rocksdb::ColumnFamilyOptions &options,
                            const std::string &name,
                            rocksdb::ColumnFamilyHandle **handle) noexcept
{
  return db_->CreateColumnFamily(options, name, handle);
}

rocksdb::Status
RocksDb::DestroyColumnFamilyHandle(rocksdb::ColumnFamilyHandle *handle) noexcept
{
  return db_->DestroyColumnFamilyHandle(handle);
}

rocksdb::ColumnFamilyHandle *
RocksDb::DefaultColumnFamily() const noexcept
{
  return db_->DefaultColumnFamily();
}

std::string
RocksDb::GetName() const noexcept
{
  return db_->GetName();
}

rocksdb::Options
RocksDb::GetOptions(rocksdb::ColumnFamilyHandle *column_family) const noexcept
{
  return db_->GetOptions(column_family);
}

bool
RocksDb::GetAggregatedIntProperty(const std::string &property,
                                  uint64_t *value) const noexcept
{
  return db_->GetAggregatedIntProperty(property, value);
}

rocksdb::Status
RocksDb::Get(const rocksdb::ReadOptions &options,
             rocksdb::ColumnFamilyHandle *column_family,
             const rocksdb::Slice &key, std::string *value) const noexcept
{
  return db_->Get(options, column_family, key, value);
}

rocksdb::Status
RocksDb::Get(const rocksdb::ReadOptions &options,
             rocksdb::ColumnFamilyHandle *column_family,
             const rocksdb::Slice &key,
             rocksdb::PinnableSlice *value) const noexcept
{
  return db_->Get(options, column_family, key, value);
}

std::unique_ptr<rocksdb::Iterator>
RocksDb::NewIterator(const rocksdb::ReadOptions &options,
                     rocksdb::ColumnFamilyHandle *column_family) const noexcept
{
  return std::unique_ptr<rocksdb::Iterator>(
      db_->NewIterator(options, column_family));
}

rocksdb::Status
RocksDb::Put(const rocksdb::WriteOptions &options,
             rocksdb::ColumnFamilyHandle *column_family,
             const rocksdb::Slice &key, const rocksdb::Slice &value) noexcept
{
  return db_->Put(options, column_family, key, value);
}

rocksdb::Status
RocksDb::Write(const rocksdb::WriteOptions &options,
               rocksdb::WriteBatch *batch) noexcept
{
  return db_->Write(options, batch);
}

rocksdb::Status
RocksDb::IngestExternalFile(
    rocksdb::ColumnFamilyHandle *column_family,
    const std::vector<std::string> &files,
    const rocksdb::IngestExternalFileOptions &options) noexcept
{
  return db_->IngestExternalFile(column_family, files, options);
}

} // namespace hogd

// NOLINTEND(bugprone-exception-escape,bugprone-unhandled-exception-at-new)
