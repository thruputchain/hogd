// rust_ramdb.h - C++ RAII adapter over Rust ramdb via ramdb_ffi.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "hogd/base/cli.h"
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

// RAII wrapper around Rust ramdb's RamdbWriter + RamdbLatestReader (writable
// mode) or RamdbReadOnly (read-only historical LSN mode).
class RustRamdb {
public:
  static constexpr std::string_view kInvalidStorageEngineMessage =
      "--storage-engine must be 'cpp' or 'rust'";

  // Returns the configured backend from HOGD_RAMDB_BACKEND ("cpp" or "rust").
  // Defaults to kCpp when unset or empty; panics on unknown values.
  static RamdbBackend default_backend();

  static std::optional<RamdbBackend> parse_backend(std::string_view value);

  static RamdbBackend parse_backend_arg(std::string_view value, char *argv[],
                                        UsageFn usage);

  static RamdbBackend resolve_backend(std::optional<RamdbBackend> cli_backend);

  static std::string_view backend_name(RamdbBackend backend);

  // Logs a startup warning when the Rust backend is selected because
  // --ramdb-bytes / -H is currently ignored by Rust ramdb.
  static void warn_if_unbounded_memory(RamdbBackend backend,
                                       size_t configured_ram_bytes);

  struct TornTailInfo {
    uint64_t bytes_truncated{0};
    bool uncommitted_only{false};
    std::string reason;
  };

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
  TornTailInfo torn_tail_info() const;
  static void register_metrics();

  // Scans all live entries in parallel. Callbacks run while holding a shard
  // read lock and must not re-enter the database; on writable handles this
  // reads through LatestReader and is consistent only while the writer is idle.
  void get_each_parallel(GetEachCallback fn,
                         size_t width = kDefaultParallelRangeWidth,
                         WorkerPool &pool = WorkerPool::get_default_pool());

private:
  struct Writable {
    RamdbWriter *writer;
    RamdbLatestReader *reader;
  };
  struct ReadOnly {
    RamdbReadOnly *ro;
  };

  RustRamdb(RamdbWriter *writer, RamdbLatestReader *reader);
  explicit RustRamdb(RamdbReadOnly *ro);

  std::variant<Writable, ReadOnly> handle_;
};

} // namespace hogd
