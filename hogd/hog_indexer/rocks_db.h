// rocks_db.h - the only access to rocksdb::DB
//
// rocksdb/db.h throws in inline functions, so it does not compile with
// -fno-exceptions. rocks_db.cc includes it and builds with exceptions. That
// file must not include x23, whose inline functions differ between the two
// modes. RocksDB's other headers are safe to include anywhere.

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <rocksdb/iterator.h>
#include <rocksdb/options.h>
#include <rocksdb/slice.h>
#include <rocksdb/status.h>
#include <rocksdb/write_batch.h>

namespace rocksdb {
class ColumnFamilyHandle;
class DB;
} // namespace rocksdb

namespace hogd {

// Forwards to the rocksdb::DB method of the same name. An exception from
// RocksDB ends the process.
//
// NOLINTBEGIN(readability-identifier-naming): the names are RocksDB's.
class RocksDb {
public:
  // rocksdb::ColumnFamilyDescriptor, which only rocksdb/db.h defines.
  struct ColumnFamily {
    std::string name;
    rocksdb::ColumnFamilyOptions options;
  };

  // The rocksdb::DB::Properties that the indexer reads.
  struct Properties {
    static const std::string &kTotalSstFilesSize;
    static const std::string &kLiveSstFilesSize;
    static const std::string &kSizeAllMemTables;
    static const std::string &kCurSizeAllMemTables;
    static const std::string &kEstimateTableReadersMem;
    static const std::string &kEstimateNumKeys;
  };

  static rocksdb::Status
  ListColumnFamilies(const rocksdb::DBOptions &options, const std::string &path,
                     std::vector<std::string> *names) noexcept;
  static rocksdb::Status Open(const rocksdb::Options &options,
                              const std::string &path,
                              std::unique_ptr<RocksDb> *db) noexcept;
  static rocksdb::Status
  Open(const rocksdb::DBOptions &options, const std::string &path,
       const std::vector<ColumnFamily> &column_families,
       std::vector<rocksdb::ColumnFamilyHandle *> *handles,
       std::unique_ptr<RocksDb> *db) noexcept;
  ~RocksDb();

  RocksDb(const RocksDb &) = delete;
  RocksDb &operator=(const RocksDb &) = delete;
  RocksDb(RocksDb &&) = delete;
  RocksDb &operator=(RocksDb &&) = delete;

  // rocksdb::ColumnFamilyHandle::GetName().
  static std::string
  GetColumnFamilyName(const rocksdb::ColumnFamilyHandle &handle) noexcept;

  rocksdb::Status
  CreateColumnFamily(const rocksdb::ColumnFamilyOptions &options,
                     const std::string &name,
                     rocksdb::ColumnFamilyHandle **handle) noexcept;
  rocksdb::Status
  DestroyColumnFamilyHandle(rocksdb::ColumnFamilyHandle *handle) noexcept;
  rocksdb::ColumnFamilyHandle *DefaultColumnFamily() const noexcept;

  std::string GetName() const noexcept;
  rocksdb::Options
  GetOptions(rocksdb::ColumnFamilyHandle *column_family) const noexcept;
  bool GetAggregatedIntProperty(const std::string &property,
                                uint64_t *value) const noexcept;

  rocksdb::Status Get(const rocksdb::ReadOptions &options,
                      rocksdb::ColumnFamilyHandle *column_family,
                      const rocksdb::Slice &key,
                      std::string *value) const noexcept;
  rocksdb::Status Get(const rocksdb::ReadOptions &options,
                      rocksdb::ColumnFamilyHandle *column_family,
                      const rocksdb::Slice &key,
                      rocksdb::PinnableSlice *value) const noexcept;
  std::unique_ptr<rocksdb::Iterator>
  NewIterator(const rocksdb::ReadOptions &options,
              rocksdb::ColumnFamilyHandle *column_family) const noexcept;

  rocksdb::Status Put(const rocksdb::WriteOptions &options,
                      rocksdb::ColumnFamilyHandle *column_family,
                      const rocksdb::Slice &key,
                      const rocksdb::Slice &value) noexcept;
  rocksdb::Status Write(const rocksdb::WriteOptions &options,
                        rocksdb::WriteBatch *batch) noexcept;
  rocksdb::Status IngestExternalFile(
      rocksdb::ColumnFamilyHandle *column_family,
      const std::vector<std::string> &files,
      const rocksdb::IngestExternalFileOptions &options) noexcept;

private:
  friend class RocksDbTestSupport;

  explicit RocksDb(rocksdb::DB *db);

  const std::unique_ptr<rocksdb::DB> db_;
};
// NOLINTEND(readability-identifier-naming)

} // namespace hogd
