// multi_scan.h - stands in for RocksDB's header of the same name
//
// rocksdb/db.h includes that header, whose inline functions throw, so it does
// not compile with -fno-exceptions. Nothing here uses MultiScan. This declares
// only what db.h needs.

#pragma once

#include <memory>

#include "rocksdb/comparator.h"
#include "rocksdb/iterator.h"

namespace ROCKSDB_NAMESPACE {

class MultiScan {
public:
  MultiScan(const Comparator *comparator, std::unique_ptr<Iterator> iter);
};

} // namespace ROCKSDB_NAMESPACE
