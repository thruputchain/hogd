// rust_ramdb.h - C++ RAII adapter over Rust ramdb via ramdb_ffi.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "hogd/base/span.h"
#include "hogd/base/worker_pool.h"
#include "hogd/hog_db/materialized_change.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/constants.h"
#include "hogd/ramdb/db.h"
#include "hogd/rust/ramdb_ffi/bindings.h"

namespace hogd {

// Selects which RAMDB storage engine backs hog_db.
enum class RamdbBackend {
  kCpp,
  kRust,
};

// Returns the configured backend from HOGD_RAMDB_BACKEND ("cpp" or "rust").
// Defaults to kCpp when unset or empty; panics on unknown values so typos
// cannot silently fall back to the other engine.
RamdbBackend default_ramdb_backend();

// Parses "cpp" or "rust" into RamdbBackend, or returns std::nullopt.
std::optional<RamdbBackend> parse_ramdb_backend(std::string_view value);

// Returns "cpp" or "rust".
std::string_view ramdb_backend_name(RamdbBackend backend);

// Converts a RamdbStatus error code into a HogDbError.
HogDbError rust_status_to_hog_db_error(RamdbStatus st);

// RAII wrapper around Rust ramdb's RamdbWriter + RamdbLatestReader (writable
// mode) or RamdbReadOnly (read-only historical LSN mode).
class RustRamdb {
public:
  static HogDbStatus<std::unique_ptr<RustRamdb>>
  open(std::string_view path, size_t heap_size, int bucket_order = 0,
       size_t log_file_size_threshold = kDiskLogFileThreshold);

  static HogDbStatus<std::unique_ptr<RustRamdb>>
  open_truncate(std::string_view path, uint64_t lsn, size_t heap_size,
                int bucket_order = 0,
                size_t log_file_size_threshold = kDiskLogFileThreshold);

  static HogDbStatus<std::unique_ptr<RustRamdb>>
  open_at_lsn(std::string_view path, uint64_t lsn, size_t heap_size,
              int bucket_order = 0,
              size_t log_file_size_threshold = kDiskLogFileThreshold);

  static HogDbStatus<uint64_t> verify_strict(std::string_view path);

  static HogDbStatus<uint64_t>
  verify_recoverable(std::string_view path,
                     uint64_t *out_torn_tail_bytes = nullptr);

  static bool item_fits(size_t key_len, size_t value_len)
  {
    return ramdb_ffi_item_fits(key_len, value_len);
  }

  ~RustRamdb();

  RustRamdb(const RustRamdb &) = delete;
  RustRamdb &operator=(const RustRamdb &) = delete;
  RustRamdb(RustRamdb &&) = delete;
  RustRamdb &operator=(RustRamdb &&) = delete;

  HogDbStatus<DBItem> get(std::span<const std::byte> key);
  HogDbStatus<void> get_if_type(std::span<const std::byte> key, uint8_t type,
                                std::span<std::byte> val_out);
  HogDbStatus<OwningSpan<const std::byte>>
  get_if_type(std::span<const std::byte> key, uint8_t type);
  HogDbStatus<size_t> get_size(std::span<const std::byte> key);
  HogDbStatus<uint8_t> get_type(std::span<const std::byte> key);

  HogDbStatus<void> put(std::span<const std::byte> key, uint8_t type,
                        std::span<const std::byte> val);
  HogDbStatus<void> remove(std::span<const std::byte> key);
  HogDbStatus<void>
  apply_partitions(const std::vector<std::vector<MaterializedChange>> &vecs,
                   WorkerPool &pool = WorkerPool::get_default_pool());

  HogDbStatus<uint64_t> sync();
  HogDbStatus<uint64_t> sync_and_snapshot();
  bool snapshot_recommended() const;
  size_t disk_bytes_written() const;
  uint64_t current_lsn() const;
  static void register_metrics();

  void get_each_parallel(GetEachCallback fn,
                         size_t width = kDefaultParallelRangeWidth,
                         WorkerPool &pool = WorkerPool::get_default_pool());

private:
  RustRamdb(RamdbWriter *writer, RamdbLatestReader *reader)
    : writer_(writer), reader_(reader)
  {}
  explicit RustRamdb(RamdbReadOnly *ro) : ro_(ro) {}

  RamdbWriter *writer_{nullptr};
  RamdbLatestReader *reader_{nullptr};
  RamdbReadOnly *ro_{nullptr};
};

} // namespace hogd
