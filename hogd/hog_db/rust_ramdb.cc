// rust_ramdb.cc - C++ RAII adapter over Rust ramdb via ramdb_ffi.

#include "hogd/hog_db/rust_ramdb.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "hogd/base/bits.h"
#include "hogd/base/cli.h"
#include "hogd/base/log.h"
#include "hogd/base/os.h"
#include "hogd/base/span.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/hog_db/materialized_change.h"
#include "hogd/hog_db/status.h"
#include "hogd/metrics/metrics.h"
#include "hogd/metrics/shared.h"
#include "hogd/ramdb/db.h"
#include "hogd/ramdb/db_status.h"
#include "hogd/rust/ramdb_ffi/bindings.h"

namespace hogd {

namespace {

RamdbOpenOptions
make_open_options(int bucket_order, size_t log_file_size_threshold)
{
  RamdbOpenOptions opts{};
  if (bucket_order > 0 && bucket_order < 32) {
    opts.initial_buckets = size_t{1} << static_cast<unsigned>(bucket_order);
  }
  else {
    opts.initial_buckets = 0;
  }
  opts.wal_file_threshold = static_cast<uint64_t>(log_file_size_threshold);
  // Match C++ ramdb default on macOS (fsync); ignored on Linux (fdatasync).
  opts.full_fsync = false;
  return opts;
}

struct OwnedRustBytesGuard {
  RamdbOwnedBytes bytes{};

  explicit OwnedRustBytesGuard(RamdbOwnedBytes b) noexcept : bytes(b) {}
  ~OwnedRustBytesGuard()
  {
    if (bytes.ptr != nullptr && bytes.cap > 0) {
      ramdb_ffi_bytes_free(bytes);
    }
  }
  OwnedRustBytesGuard(OwnedRustBytesGuard &&other) noexcept : bytes(other.bytes)
  {
    other.bytes = RamdbOwnedBytes{.ptr = nullptr, .len = 0, .cap = 0};
  }
  OwnedRustBytesGuard &operator=(OwnedRustBytesGuard &&other) noexcept
  {
    if (this != &other) {
      if (bytes.ptr != nullptr && bytes.cap > 0) {
        ramdb_ffi_bytes_free(bytes);
      }
      bytes = other.bytes;
      other.bytes = RamdbOwnedBytes{.ptr = nullptr, .len = 0, .cap = 0};
    }
    return *this;
  }
  OwnedRustBytesGuard(const OwnedRustBytesGuard &) = delete;
  OwnedRustBytesGuard &operator=(const OwnedRustBytesGuard &) = delete;
};

void
noop_cleanup()
{}

OwningSpan<const std::byte>
owned_bytes_to_span(RamdbOwnedBytes bytes)
{
  if (bytes.len == 0) {
    if (bytes.ptr != nullptr && bytes.cap > 0) {
      ramdb_ffi_bytes_free(bytes);
    }
    return OwningSpan<const std::byte>(std::span<const std::byte>{},
                                       &noop_cleanup);
  }
  std::span<const std::byte> span{reinterpret_cast<const std::byte *>(
                                      bytes.ptr),
                                  bytes.len};
  OwnedRustBytesGuard guard(bytes);
  return OwningSpan<const std::byte>(span,
                                     [guard = std::move(guard)]() mutable {});
}

struct ScanCtx {
  GetEachCallback *fn;
  std::exception_ptr eptr;
};

extern "C" void
scan_trampoline(void *ctx_raw, const uint8_t *key_ptr, size_t key_len,
                uint8_t tag, const uint8_t *val_ptr, size_t val_len) noexcept
{
  auto *ctx = static_cast<ScanCtx *>(ctx_raw);
  if (ctx->eptr) {
    return;
  }
  try {
    std::span<const std::byte> key{reinterpret_cast<const std::byte *>(key_ptr),
                                   key_len};
    std::span<const std::byte> val{reinterpret_cast<const std::byte *>(val_ptr),
                                   val_len};
    (*ctx->fn)(key, tag, val);
  } catch (...) {
    ctx->eptr = std::current_exception();
  }
}

std::string
owned_bytes_to_string(RamdbOwnedBytes bytes)
{
  OwnedRustBytesGuard guard(bytes);
  if (bytes.len == 0 || bytes.ptr == nullptr) {
    return {};
  }
  return std::string(reinterpret_cast<const char *>(bytes.ptr), bytes.len);
}

std::string
take_last_error()
{
  return owned_bytes_to_string(ramdb_ffi_last_error_message());
}

std::string_view
status_name(RamdbStatus st)
{
  switch (st) {
  case RamdbStatus::Ok:
    return "Ok";
  case RamdbStatus::NotFound:
    return "NotFound";
  case RamdbStatus::TypeMismatch:
    return "TypeMismatch";
  case RamdbStatus::TooBig:
    return "TooBig";
  case RamdbStatus::NoMemory:
    return "NoMemory";
  case RamdbStatus::Internal:
    return "Internal";
  case RamdbStatus::Io:
    return "Io";
  case RamdbStatus::Corruption:
    return "Corruption";
  case RamdbStatus::Busy:
    return "Busy";
  case RamdbStatus::Poisoned:
    return "Poisoned";
  case RamdbStatus::InvalidArg:
    return "InvalidArg";
  case RamdbStatus::Locked:
    return "Locked";
  }
  return "Unknown";
}

HogDbError
rust_status_to_hog_db_error(RamdbStatus st)
{
  switch (st) {
  case RamdbStatus::Ok:
    return HogDbError(HogDbCode::kInternal);
  case RamdbStatus::NotFound:
    return HogDbError(HogDbCode::kNotFound);
  case RamdbStatus::TypeMismatch:
    return HogDbError(HogDbCode::kTypeMismatch);
  case RamdbStatus::TooBig:
    return HogDbError(HogDbCode::kTooBig);
  case RamdbStatus::NoMemory:
    return HogDbError(HogDbCode::kNoMemory);
  case RamdbStatus::Internal:
  case RamdbStatus::Poisoned:
  case RamdbStatus::InvalidArg:
    return HogDbError(HogDbCode::kInternal);
  case RamdbStatus::Io:
    return HogDbError(HogDbCode::kIO);
  case RamdbStatus::Corruption:
    return HogDbError(HogDbCode::kCorruption);
  case RamdbStatus::Busy:
  case RamdbStatus::Locked:
    return HogDbError(HogDbCode::kBusy);
  }
  return HogDbError(HogDbCode::kInternal);
}

HogDbError
log_and_map_error(RamdbStatus st, std::string_view op,
                  std::string_view pre_captured_msg = {})
{
  if (st == RamdbStatus::NotFound || st == RamdbStatus::TypeMismatch ||
      st == RamdbStatus::Busy) {
    return rust_status_to_hog_db_error(st);
  }
  std::string owned;
  std::string_view detail = pre_captured_msg;
  if (detail.empty()) {
    owned = take_last_error();
    detail = owned;
  }
  if (!detail.empty()) {
    error("ramdb {} failed ({}): {}", op, status_name(st), detail);
  }
  else {
    error("ramdb {} failed ({})", op, status_name(st));
  }
  return rust_status_to_hog_db_error(st);
}

void
log_snapshot_notice(const RamdbWriter *writer) noexcept
{
  try {
    bool is_error = false;
    RamdbOwnedBytes msg_bytes{};
    if (!ramdb_ffi_take_snapshot_notice(writer, &is_error, &msg_bytes)) {
      return;
    }
    OwnedRustBytesGuard guard(msg_bytes);
    if (msg_bytes.len == 0 || msg_bytes.ptr == nullptr) {
      return;
    }
    std::string_view msg(reinterpret_cast<const char *>(msg_bytes.ptr),
                         msg_bytes.len);
    if (is_error) {
      error("{}", msg);
    }
    else {
      info("{}", msg);
    }
  } catch (...) {
    (void)std::fputs("ramdb: failed to log async snapshot notice\n", stderr);
  }
}

bool
is_canonical_u64(std::string_view s)
{
  if (s.empty()) {
    return false;
  }
  if (s.size() > 1 && s[0] == '0') {
    return false;
  }
  uint64_t val = 0;
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
  return ec == std::errc{} && ptr == s.data() + s.size();
}

bool
is_rust_ramdb_data_file(std::string_view name)
{
  if (name.ends_with(".log")) {
    return is_canonical_u64(name.substr(0, name.size() - 4));
  }
  if (name.ends_with(".snap")) {
    return is_canonical_u64(name.substr(0, name.size() - 5));
  }
  return false;
}

// Rejects non-empty directories that contain no recognized Rust ramdb files
// ({n}.log / {n}.snap), preventing Rust ramdb from silently opening a C++
// snapshot-only directory ({begin}-{end}.snap) or an unrelated path as LSN 0.
HogDbStatus<void>
validate_rust_data_dir(std::string_view path)
{
  std::error_code ec;
  const std::filesystem::path dir(path);
  if (!std::filesystem::exists(dir, ec)) {
    if (ec) {
      error("failed to inspect ramdb directory '{}': {}", path, ec.message());
      return HogDbError(HogDbCode::kIO);
    }
    return {};
  }
  if (!std::filesystem::is_directory(dir, ec) || ec) {
    error("ramdb path '{}' is not a directory", path);
    return HogDbError(HogDbCode::kIO);
  }

  bool has_entries = false;
  bool has_rust_data_file = false;
  bool only_lock = true;
  for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
    if (ec) {
      error("failed to read ramdb directory '{}': {}", path, ec.message());
      return HogDbError(HogDbCode::kIO);
    }
    has_entries = true;
    const std::string name = entry.path().filename().string();
    if (name != "LOCK") {
      only_lock = false;
    }
    std::error_code file_ec;
    if (entry.is_regular_file(file_ec) && !file_ec &&
        is_rust_ramdb_data_file(name)) {
      has_rust_data_file = true;
    }
  }
  if (ec) {
    error("failed to iterate ramdb directory '{}': {}", path, ec.message());
    return HogDbError(HogDbCode::kIO);
  }

  if (has_entries && !has_rust_data_file && !only_lock) {
    error("refusing to open non-empty directory '{}' with Rust ramdb: no "
          "recognized Rust ramdb .log/.snap files found",
          path);
    return HogDbError(HogDbCode::kCorruption);
  }
  return {};
}

} // namespace

std::optional<RamdbBackend>
RustRamdb::parse_backend(std::string_view value)
{
  if (value == "cpp") {
    return RamdbBackend::kCpp;
  }
  if (value == "rust") {
    return RamdbBackend::kRust;
  }
  return std::nullopt;
}

RamdbBackend
RustRamdb::parse_backend_arg(std::string_view value, char *argv[],
                             UsageFn usage)
{
  auto parsed = parse_backend(value);
  if (!parsed.has_value()) {
    arg_error(kInvalidStorageEngineMessage, argv, usage);
  }
  return *parsed;
}

std::string_view
RustRamdb::backend_name(RamdbBackend backend)
{
  switch (backend) {
  case RamdbBackend::kCpp:
    return "cpp";
  case RamdbBackend::kRust:
    return "rust";
  }
  return "cpp";
}

RamdbBackend
RustRamdb::default_backend()
{
  const char *env = std::getenv("HOGD_RAMDB_BACKEND");
  if (env == nullptr || env[0] == '\0') {
    return RamdbBackend::kCpp;
  }
  if (auto parsed = parse_backend(env); parsed.has_value()) {
    return *parsed;
  }
  panic("unknown HOGD_RAMDB_BACKEND='{}' (expected 'cpp' or 'rust')", env);
}

RamdbBackend
RustRamdb::resolve_backend(std::optional<RamdbBackend> cli_backend)
{
  return cli_backend.has_value() ? *cli_backend : default_backend();
}

void
RustRamdb::warn_if_unbounded_memory(RamdbBackend backend,
                                    size_t configured_ram_bytes)
{
  if (backend != RamdbBackend::kRust) {
    return;
  }
  if (configured_ram_bytes > 0) {
    warn("Rust ramdb backend ignores --ramdb-bytes/-H ({} bytes requested); "
         "memory usage is currently uncapped",
         configured_ram_bytes);
  }
  else {
    warn("Rust ramdb backend has no configured memory cap; memory usage is "
         "currently uncapped");
  }
}

RustRamdb::RustRamdb(RamdbWriter *writer, RamdbLatestReader *reader)
  : handle_(Writable{.writer = writer, .reader = reader})
{
  CHECK(writer != nullptr);
  CHECK(reader != nullptr);
}

RustRamdb::RustRamdb(RamdbReadOnly *ro) : handle_(ReadOnly{.ro = ro})
{
  CHECK(ro != nullptr);
}

HogDbStatus<std::unique_ptr<RustRamdb>>
RustRamdb::open(std::string_view path, size_t /*heap_size*/, int bucket_order,
                size_t log_file_size_threshold)
{
  if (auto dir_ok = validate_rust_data_dir(path); !dir_ok) {
    return dir_ok.error();
  }
  std::string path_str(path);
  RamdbOpenOptions opts =
      make_open_options(bucket_order, log_file_size_threshold);
  RamdbWriter *writer = nullptr;
  RamdbStatus st = ramdb_ffi_open(path_str.c_str(), &opts, &writer);
  if (st != RamdbStatus::Ok) {
    return log_and_map_error(st, "open");
  }
  RamdbLatestReader *reader = nullptr;
  st = ramdb_ffi_writer_latest_reader(writer, &reader);
  if (st != RamdbStatus::Ok) {
    std::string detail = take_last_error();
    ramdb_ffi_writer_close(writer);
    return log_and_map_error(st, "writer_latest_reader", detail);
  }
  return std::unique_ptr<RustRamdb>(new RustRamdb(writer, reader));
}

HogDbStatus<std::unique_ptr<RustRamdb>>
RustRamdb::open_truncate(std::string_view path, uint64_t lsn,
                         size_t /*heap_size*/, int bucket_order,
                         size_t log_file_size_threshold)
{
  if (auto dir_ok = validate_rust_data_dir(path); !dir_ok) {
    return dir_ok.error();
  }
  std::string path_str(path);
  RamdbOpenOptions opts =
      make_open_options(bucket_order, log_file_size_threshold);
  RamdbWriter *writer = nullptr;
  RamdbStatus st =
      ramdb_ffi_open_truncate(path_str.c_str(), lsn, &opts, &writer);
  if (st != RamdbStatus::Ok) {
    return log_and_map_error(st, "open_truncate");
  }
  RamdbLatestReader *reader = nullptr;
  st = ramdb_ffi_writer_latest_reader(writer, &reader);
  if (st != RamdbStatus::Ok) {
    std::string detail = take_last_error();
    ramdb_ffi_writer_close(writer);
    return log_and_map_error(st, "writer_latest_reader", detail);
  }
  return std::unique_ptr<RustRamdb>(new RustRamdb(writer, reader));
}

HogDbStatus<std::unique_ptr<RustRamdb>>
RustRamdb::open_at_lsn(std::string_view path, uint64_t lsn,
                       size_t /*heap_size*/, int bucket_order,
                       size_t log_file_size_threshold)
{
  if (auto dir_ok = validate_rust_data_dir(path); !dir_ok) {
    return dir_ok.error();
  }
  std::string path_str(path);
  RamdbOpenOptions opts =
      make_open_options(bucket_order, log_file_size_threshold);
  RamdbReadOnly *ro = nullptr;
  RamdbStatus st = ramdb_ffi_open_at_lsn(path_str.c_str(), lsn, &opts, &ro);
  if (st != RamdbStatus::Ok) {
    return log_and_map_error(st, "open_at_lsn");
  }
  return std::unique_ptr<RustRamdb>(new RustRamdb(ro));
}

HogDbStatus<uint64_t>
RustRamdb::verify_strict(std::string_view path)
{
  if (auto dir_ok = validate_rust_data_dir(path); !dir_ok) {
    return dir_ok.error();
  }
  std::string path_str(path);
  uint64_t lsn = 0;
  RamdbStatus st = ramdb_ffi_verify_strict(path_str.c_str(), &lsn);
  if (st != RamdbStatus::Ok) {
    return log_and_map_error(st, "verify_strict");
  }
  return lsn;
}

HogDbStatus<uint64_t>
RustRamdb::verify_recoverable(std::string_view path,
                              uint64_t *out_torn_tail_bytes)
{
  // Match Database::check(), which treats a not-yet-created database
  // directory as an empty genesis database at LSN 0; the subsequent open()
  // creates the directory durably.
  std::error_code ec;
  if (!std::filesystem::exists(std::filesystem::path(path), ec) && !ec) {
    if (out_torn_tail_bytes != nullptr) {
      *out_torn_tail_bytes = 0;
    }
    return uint64_t{0};
  }
  if (auto dir_ok = validate_rust_data_dir(path); !dir_ok) {
    return dir_ok.error();
  }
  std::string path_str(path);
  uint64_t lsn = 0;
  RamdbStatus st =
      ramdb_ffi_verify_recoverable(path_str.c_str(), &lsn, out_torn_tail_bytes);
  if (st != RamdbStatus::Ok) {
    return log_and_map_error(st, "verify_recoverable");
  }
  return lsn;
}

RustRamdb::~RustRamdb()
{
  if (auto *w = std::get_if<Writable>(&handle_)) {
    ramdb_ffi_writer_drain_snapshot(w->writer);
    log_snapshot_notice(w->writer);
    ramdb_ffi_latest_reader_close(w->reader);
    ramdb_ffi_writer_close(w->writer);
  }
  else {
    ramdb_ffi_readonly_close(std::get<ReadOnly>(handle_).ro);
  }
}

HogDbStatus<DBItem>
RustRamdb::get(std::span<const std::byte> key)
{
  uint8_t tag = 0;
  RamdbOwnedBytes val{};
  const auto *kptr = reinterpret_cast<const uint8_t *>(key.data());
  RamdbStatus st = RamdbStatus::Ok;
  if (const auto *w = std::get_if<Writable>(&handle_)) {
    st = ramdb_ffi_latest_get(w->reader, kptr, key.size(), &tag, &val);
  }
  else {
    st = ramdb_ffi_readonly_get(std::get<ReadOnly>(handle_).ro, kptr,
                                key.size(), &tag, &val);
  }
  if (st != RamdbStatus::Ok) {
    return log_and_map_error(st, "get");
  }
  return DBItem{.type = tag, .value = owned_bytes_to_span(val)};
}

HogDbStatus<void>
RustRamdb::get_if_type(std::span<const std::byte> key, uint8_t type,
                       std::span<std::byte> val_out)
{
  const auto *kptr = reinterpret_cast<const uint8_t *>(key.data());
  auto *vptr = reinterpret_cast<uint8_t *>(val_out.data());
  RamdbStatus st = RamdbStatus::Ok;
  if (const auto *w = std::get_if<Writable>(&handle_)) {
    st = ramdb_ffi_latest_get_if_type_exact(w->reader, kptr, key.size(), type,
                                            vptr, val_out.size());
  }
  else {
    st = ramdb_ffi_readonly_get_if_type_exact(std::get<ReadOnly>(handle_).ro,
                                              kptr, key.size(), type, vptr,
                                              val_out.size());
  }
  if (st != RamdbStatus::Ok) {
    return log_and_map_error(st, "get_if_type");
  }
  return {};
}

HogDbStatus<OwningSpan<const std::byte>>
RustRamdb::get_if_type(std::span<const std::byte> key, uint8_t type)
{
  RamdbOwnedBytes val{};
  const auto *kptr = reinterpret_cast<const uint8_t *>(key.data());
  RamdbStatus st = RamdbStatus::Ok;
  if (const auto *w = std::get_if<Writable>(&handle_)) {
    st = ramdb_ffi_latest_get_if_type(w->reader, kptr, key.size(), type, &val);
  }
  else {
    st = ramdb_ffi_readonly_get_if_type(std::get<ReadOnly>(handle_).ro, kptr,
                                        key.size(), type, &val);
  }
  if (st != RamdbStatus::Ok) {
    return log_and_map_error(st, "get_if_type");
  }
  return owned_bytes_to_span(val);
}

HogDbStatus<size_t>
RustRamdb::get_size(std::span<const std::byte> key)
{
  size_t sz = 0;
  const auto *kptr = reinterpret_cast<const uint8_t *>(key.data());
  RamdbStatus st = RamdbStatus::Ok;
  if (const auto *w = std::get_if<Writable>(&handle_)) {
    st = ramdb_ffi_latest_get_size(w->reader, kptr, key.size(), &sz);
  }
  else {
    st = ramdb_ffi_readonly_get_size(std::get<ReadOnly>(handle_).ro, kptr,
                                     key.size(), &sz);
  }
  if (st != RamdbStatus::Ok) {
    return log_and_map_error(st, "get_size");
  }
  return sz;
}

HogDbStatus<uint8_t>
RustRamdb::get_type(std::span<const std::byte> key)
{
  uint8_t tag = 0;
  const auto *kptr = reinterpret_cast<const uint8_t *>(key.data());
  RamdbStatus st = RamdbStatus::Ok;
  if (const auto *w = std::get_if<Writable>(&handle_)) {
    st = ramdb_ffi_latest_get_type(w->reader, kptr, key.size(), &tag);
  }
  else {
    st = ramdb_ffi_readonly_get_type(std::get<ReadOnly>(handle_).ro, kptr,
                                     key.size(), &tag);
  }
  if (st != RamdbStatus::Ok) {
    return log_and_map_error(st, "get_type");
  }
  return tag;
}

HogDbStatus<void>
RustRamdb::put(std::span<const std::byte> key, uint8_t type,
               std::span<const std::byte> val)
{
  const auto *w = std::get_if<Writable>(&handle_);
  CHECK(w != nullptr);
  RamdbStatus st =
      ramdb_ffi_put(w->writer, reinterpret_cast<const uint8_t *>(key.data()),
                    key.size(), type,
                    reinterpret_cast<const uint8_t *>(val.data()), val.size());
  if (st != RamdbStatus::Ok) {
    return log_and_map_error(st, "put");
  }
  return {};
}

HogDbStatus<void>
RustRamdb::remove(std::span<const std::byte> key)
{
  const auto *w = std::get_if<Writable>(&handle_);
  CHECK(w != nullptr);
  RamdbStatus st =
      ramdb_ffi_remove(w->writer, reinterpret_cast<const uint8_t *>(key.data()),
                       key.size());
  if (st != RamdbStatus::Ok) {
    return log_and_map_error(st, "remove");
  }
  return {};
}

namespace {

struct ParallelApplyCtx {
  const std::vector<std::vector<MaterializedChange>> *vecs;
  WorkerPool *pool;
  std::atomic<RamdbStatus> first_err{RamdbStatus::Ok};
  std::string first_err_msg;
  std::exception_ptr eptr;
};

extern "C" RamdbStatus
parallel_apply_trampoline(const RamdbParallelWriter *pw, void *ctx_raw) noexcept
{
  auto *ctx = static_cast<ParallelApplyCtx *>(ctx_raw);
  try {
    const auto &vecs = *ctx->vecs;
    auto run_vec = [pw, ctx](const std::vector<MaterializedChange> &vec) {
      if (ctx->first_err.load(std::memory_order_relaxed) != RamdbStatus::Ok) {
        return;
      }
      for (const auto &change : vec) {
        if (ctx->first_err.load(std::memory_order_relaxed) != RamdbStatus::Ok) {
          return;
        }
        auto key = change.key();
        RamdbStatus st = RamdbStatus::Ok;
        switch (change.op) {
        case MaterializedChange::Op::kRemove:
          st = ramdb_ffi_parallel_remove(
              pw, reinterpret_cast<const uint8_t *>(key.data()), key.size());
          break;
        case MaterializedChange::Op::kPut:
        {
          auto val = change.value();
          st = ramdb_ffi_parallel_put(
              pw, reinterpret_cast<const uint8_t *>(key.data()), key.size(),
              change.type, reinterpret_cast<const uint8_t *>(val.data()),
              val.size());
          break;
        }
        }
        if (st != RamdbStatus::Ok) {
          std::string msg = take_last_error();
          RamdbStatus expected = RamdbStatus::Ok;
          if (ctx->first_err.compare_exchange_strong(
                  expected, st, std::memory_order_acq_rel)) {
            ctx->first_err_msg = std::move(msg);
          }
          return;
        }
      }
    };

    size_t non_empty = 0;
    const std::vector<MaterializedChange> *single = nullptr;
    for (const auto &vec : vecs) {
      if (!vec.empty()) {
        ++non_empty;
        single = &vec;
      }
    }

    if (non_empty == 1) {
      run_vec(*single);
    }
    else if (non_empty > 1) {
      WorkerPool::JobScope scope(*ctx->pool);
      scope.reserve(non_empty);
      for (const auto &vec : vecs) {
        if (!vec.empty()) {
          scope.submit([&run_vec, &vec] { run_vec(vec); });
        }
      }
      scope.wait();
    }
    return ctx->first_err.load(std::memory_order_acquire);
  } catch (...) {
    ctx->eptr = std::current_exception();
    return RamdbStatus::Internal;
  }
}

} // namespace

HogDbStatus<void>
RustRamdb::apply_partitions(
    const std::vector<std::vector<MaterializedChange>> &vecs, WorkerPool &pool)
{
  const auto *w = std::get_if<Writable>(&handle_);
  CHECK(w != nullptr);
  ParallelApplyCtx ctx{.vecs = &vecs, .pool = &pool};
  RamdbStatus st =
      ramdb_ffi_apply_parallel(w->writer, &parallel_apply_trampoline, &ctx);
  if (ctx.eptr) {
    std::rethrow_exception(ctx.eptr);
  }
  if (st != RamdbStatus::Ok) {
    return log_and_map_error(st, "apply_partitions", ctx.first_err_msg);
  }
  return {};
}

HogDbStatus<uint64_t>
RustRamdb::sync()
{
  const auto *w = std::get_if<Writable>(&handle_);
  CHECK(w != nullptr);
  uint64_t lsn = 0;
  RamdbStatus st = ramdb_ffi_sync(w->writer, &lsn);
  if (st != RamdbStatus::Ok) {
    std::string detail = take_last_error();
    log_snapshot_notice(w->writer);
    return log_and_map_error(st, "sync", detail);
  }
  log_snapshot_notice(w->writer);
  return lsn;
}

HogDbStatus<uint64_t>
RustRamdb::sync_and_snapshot()
{
  const auto *w = std::get_if<Writable>(&handle_);
  CHECK(w != nullptr);
  uint64_t lsn = 0;
  RamdbStatus st = ramdb_ffi_sync_and_snapshot(w->writer, &lsn);
  if (st != RamdbStatus::Ok) {
    std::string detail = take_last_error();
    log_snapshot_notice(w->writer);
    return log_and_map_error(st, "sync_and_snapshot", detail);
  }
  log_snapshot_notice(w->writer);
  return lsn;
}

bool
RustRamdb::snapshot_recommended() const
{
  const auto *w = std::get_if<Writable>(&handle_);
  CHECK(w != nullptr);
  const bool rec = ramdb_ffi_snapshot_recommended(w->writer);
  log_snapshot_notice(w->writer);
  return rec;
}

size_t
RustRamdb::disk_bytes_written() const
{
  const auto *w = std::get_if<Writable>(&handle_);
  CHECK(w != nullptr);
  return static_cast<size_t>(ramdb_ffi_disk_bytes_written(w->writer));
}

uint64_t
RustRamdb::current_lsn() const
{
  if (const auto *w = std::get_if<Writable>(&handle_)) {
    return ramdb_ffi_current_lsn(w->writer);
  }
  return ramdb_ffi_readonly_loaded_lsn(std::get<ReadOnly>(handle_).ro);
}

RustRamdb::TornTailInfo
RustRamdb::torn_tail_info() const
{
  const auto *w = std::get_if<Writable>(&handle_);
  CHECK(w != nullptr);
  uint64_t bytes = 0;
  bool uncommitted_only = false;
  RamdbOwnedBytes reason_bytes{};
  RamdbStatus st =
      ramdb_ffi_writer_torn_tail_info(w->writer, &bytes, &uncommitted_only,
                                      &reason_bytes);
  CHECK(st == RamdbStatus::Ok);
  return TornTailInfo{
      .bytes_truncated = bytes,
      .uncommitted_only = uncommitted_only,
      .reason = owned_bytes_to_string(reason_bytes),
  };
}

void
RustRamdb::register_metrics()
{
  constexpr Metrics::ComponentName kComponent = Metrics::ComponentName::kDb;
  register_resident_bytes(kComponent);
  Metrics::instance().mark_done_with_init(kComponent);
}

void
RustRamdb::get_each_parallel(GetEachCallback fn, size_t width, WorkerPool &pool)
{
  if (const auto *ro = std::get_if<ReadOnly>(&handle_)) {
    ScanCtx ctx{.fn = &fn, .eptr = nullptr};
    RamdbStatus st =
        ramdb_ffi_readonly_for_each(ro->ro, &scan_trampoline, &ctx);
    CHECK(st == RamdbStatus::Ok);
    if (ctx.eptr) {
      std::rethrow_exception(ctx.eptr);
    }
    return;
  }
  RamdbLatestReader *reader = std::get<Writable>(handle_).reader;
  const size_t part_count = ramdb_ffi_latest_scan_partition_count(reader);
  if (part_count == 0) {
    return;
  }
  const size_t target_jobs = std::max<size_t>(1, available_parallelism() * 4);
  const size_t batch =
      std::max<size_t>(1,
                       std::min(width > 0 ? width : kDefaultParallelRangeWidth,
                                divide_up<size_t>(part_count, target_jobs)));
  WorkerPool::JobScope scope(pool);
  scope.reserve(divide_up<size_t>(part_count, batch));
  for (size_t start = 0; start < part_count; start += batch) {
    const size_t end = std::min(start + batch, part_count);
    scope.submit([reader, &fn, start, end] {
      ScanCtx ctx{.fn = &fn, .eptr = nullptr};
      for (size_t p = start; p < end; ++p) {
        RamdbStatus st =
            ramdb_ffi_latest_scan_partition(reader, p, &scan_trampoline, &ctx);
        CHECK(st == RamdbStatus::Ok);
        if (ctx.eptr) {
          std::rethrow_exception(ctx.eptr);
        }
      }
    });
  }
  scope.wait();
}

} // namespace hogd
