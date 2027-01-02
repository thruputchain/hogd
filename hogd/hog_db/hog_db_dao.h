// hog_db_dao.h - provides a data access object (DAO) for hog_db's persistent
// state
//
// It abstracts away the low-level details of storing objects in the ramdb.
//
// TODO(abelay): We need to add support for account deletion, which should
// probably delete all keys associated with an account.

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

// xdr types
#include "address_auth.hh"
#include "contract.hh"
#include "db_sched.hh"
#include "retrocausal_queue.hh"
#include "rpc_types.hh"
#include "sched_db.hh"
#include "storage_item.hh"
#include "types.hh"

#include "hogd/base/bits.h"
#include "hogd/base/log.h"
#include "hogd/base/os.h"
#include "hogd/base/span.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/db_shard_routing/shard_routing.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/invariant.h"
#include "hogd/hog_db/invariant_contract_refcount.h"
#include "hogd/hog_db/invariant_native_token_age.h"
#include "hogd/hog_db/invariant_native_token_conservation.h"
#include "hogd/hog_db/invariant_shard_ownership.h"
#include "hogd/hog_db/materialized_change.h"
#include "hogd/hog_db/rust_ramdb.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db.h"
#include "hogd/ramdb/db_status.h"
#include "hogd/ramdb/scalable_map.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {

class ChangeSet;

// RAMDB is the low-level interface used by hog_db to access the ramdb.
class RAMDB {
  template<typename F> auto dispatch_status(F fn)
  {
    if (auto *r = rust_db()) {
      return fn(*r);
    }
    return fn(cpp_db()).transform_error(to_hog_db_error);
  }

public:
  // A layer indexes one closed block. Newest first, with RAMDB as the
  // fallback for keys untouched by any uncommitted ancestor.
  struct Layer;
  using Layers = std::vector<std::shared_ptr<const Layer>>;
  // Consumes the scratch entries staged alongside the writes.
  static std::shared_ptr<const Layer>
  index(std::shared_ptr<ChangeSet> changes,
        WorkerPool &pool = WorkerPool::get_default_pool());
  RAMDB(RAMDB &base, Layers layers) : base_(&base), layers_(std::move(layers))
  {
    // Keep a single search order even when a caller layers over a view.
    if (base.base_) {
      layers_.insert(layers_.end(), base.layers_.begin(), base.layers_.end());
      base_ = base.base_;
    }
  }
  RAMDB() = default;
  explicit RAMDB(std::unique_ptr<Database> db) : engine_(std::move(db))
  {
    CHECK(std::get<std::unique_ptr<Database>>(engine_) != nullptr);
  }
  explicit RAMDB(std::unique_ptr<RustRamdb> db) : engine_(std::move(db))
  {
    CHECK(std::get<std::unique_ptr<RustRamdb>>(engine_) != nullptr);
  }
  ~RAMDB() = default;

  static HogDbStatus<RAMDB>
  open(std::string_view path, size_t heap_size, int bucket_order = 0,
       size_t log_file_size_threshold = kDiskLogFileThreshold,
       RamdbBackend backend = RustRamdb::default_backend())
  {
    if (backend == RamdbBackend::kRust) {
      auto db = RustRamdb::open(path, heap_size, bucket_order,
                                log_file_size_threshold);
      if (!db) {
        return db.error();
      }
      return RAMDB(std::move(*db));
    }
    auto db =
        Database::open(path, heap_size, bucket_order, log_file_size_threshold);
    if (!db) {
      return to_hog_db_error(db.error());
    }
    return RAMDB(std::move(*db));
  }

  static HogDbStatus<RAMDB>
  open_truncate(std::string_view path, uint64_t lsn, size_t heap_size,
                int bucket_order = 0,
                size_t log_file_size_threshold = kDiskLogFileThreshold,
                RamdbBackend backend = RustRamdb::default_backend())
  {
    if (backend == RamdbBackend::kRust) {
      auto db = RustRamdb::open_truncate(path, lsn, heap_size, bucket_order,
                                         log_file_size_threshold);
      if (!db) {
        return db.error();
      }
      return RAMDB(std::move(*db));
    }
    auto db = Database::open_truncate(path, lsn, heap_size, bucket_order,
                                      log_file_size_threshold);
    if (!db) {
      return to_hog_db_error(db.error());
    }
    return RAMDB(std::move(*db));
  }

  static HogDbStatus<RAMDB>
  open_read_only_at_lsn(std::string_view path, uint64_t lsn, size_t heap_size,
                        int bucket_order = 0,
                        size_t log_file_size_threshold = kDiskLogFileThreshold,
                        RamdbBackend backend = RustRamdb::default_backend())
  {
    if (backend == RamdbBackend::kRust) {
      auto db = RustRamdb::open_at_lsn(path, lsn, heap_size, bucket_order,
                                       log_file_size_threshold);
      if (!db) {
        return db.error();
      }
      return RAMDB(std::move(*db));
    }
    auto db = Database::open_lsn(path, lsn, heap_size, bucket_order,
                                 log_file_size_threshold);
    if (!db) {
      return to_hog_db_error(db.error());
    }
    return RAMDB(std::move(*db));
  }

  static HogDbStatus<uint64_t>
  verify(std::string_view path, size_t heap_size,
         RamdbBackend backend = RustRamdb::default_backend())
  {
    if (backend == RamdbBackend::kRust) {
      return RustRamdb::verify_strict(path);
    }
    return Database::check(path, heap_size).transform_error(to_hog_db_error);
  }

  static HogDbStatus<uint64_t>
  verify_recoverable(std::string_view path, size_t heap_size,
                     uint64_t *out_torn_tail_bytes = nullptr,
                     RamdbBackend backend = RustRamdb::default_backend())
  {
    if (backend == RamdbBackend::kRust) {
      return RustRamdb::verify_recoverable(path, out_torn_tail_bytes);
    }
    if (out_torn_tail_bytes != nullptr) {
      *out_torn_tail_bytes = 0;
    }
    return Database::check(path, heap_size).transform_error(to_hog_db_error);
  }

  // Opens a writable database for normal startup:
  // - Rust backend opens directly in a single pass (verifying the active
  //   recovery chain and truncating any torn tail) and logs torn-tail details
  //   keyed by reason (info for uncommitted chunks, warn for anything else).
  // - C++ backend runs Database::check() to discover the highest valid LSN
  //   before Database::open_lsn().
  static HogDbStatus<RAMDB>
  open_writable(std::string_view path, size_t heap_size, int bucket_order = 0,
                size_t log_file_size_threshold = kDiskLogFileThreshold,
                RamdbBackend backend = RustRamdb::default_backend())
  {
    if (backend == RamdbBackend::kRust) {
      auto db = RustRamdb::open(path, heap_size, bucket_order,
                                log_file_size_threshold);
      if (!db) {
        return db.error();
      }
      const uint64_t lsn = (*db)->current_lsn();
      const RustRamdb::TornTailInfo torn = (*db)->torn_tail_info();
      if (torn.bytes_truncated > 0) {
        if (torn.uncommitted_only) {
          info("database '{}' truncated {} bytes of uncommitted WAL tail at "
               "LSN {} ({})",
               path, torn.bytes_truncated, lsn, torn.reason);
        }
        else {
          warn("database '{}' truncated {} bytes of torn WAL tail at LSN {} "
               "({})",
               path, torn.bytes_truncated, lsn, torn.reason);
        }
      }
      info("database '{}' opened; current LSN is {}", path, lsn);
      return RAMDB(std::move(*db));
    }
    auto lsn = Database::check(path, heap_size);
    if (!lsn) {
      return to_hog_db_error(lsn.error());
    }
    info("database '{}' passed integrity check; current LSN is {}", path, *lsn);
    auto db = Database::open_lsn(path, *lsn, heap_size, bucket_order,
                                 log_file_size_threshold);
    if (!db) {
      return to_hog_db_error(db.error());
    }
    return RAMDB(std::move(*db));
  }

  static HogDbStatus<RAMDB> open_writable_at_verified_lsn(
      std::string_view path, uint64_t verified_lsn, size_t heap_size,
      int bucket_order = 0,
      size_t log_file_size_threshold = kDiskLogFileThreshold,
      RamdbBackend backend = RustRamdb::default_backend())
  {
    if (backend == RamdbBackend::kRust) {
      auto db = RustRamdb::open(path, heap_size, bucket_order,
                                log_file_size_threshold);
      if (!db) {
        return db.error();
      }
      if ((*db)->current_lsn() != verified_lsn) {
        error("ramdb opened at LSN {}, expected verified LSN {}",
              (*db)->current_lsn(), verified_lsn);
        return HogDbError(HogDbCode::kCorruption);
      }
      return RAMDB(std::move(*db));
    }
    auto db = Database::open_lsn(path, verified_lsn, heap_size, bucket_order,
                                 log_file_size_threshold);
    if (!db) {
      return to_hog_db_error(db.error());
    }
    return RAMDB(std::move(*db));
  }

  RAMDB(RAMDB &&db) noexcept
    : engine_(std::move(db.engine_)), sync_hook_(std::move(db.sync_hook_)),
      base_(db.base_), layers_(std::move(db.layers_))
  {}
  RAMDB &operator=(RAMDB &&db) noexcept
  {
    base_ = db.base_;
    layers_ = std::move(db.layers_);
    engine_ = std::move(db.engine_);
    sync_hook_ = std::move(db.sync_hook_);
    return *this;
  }
  RAMDB(const RAMDB &db) = delete;
  RAMDB &operator=(const RAMDB &db) = delete;

  bool is_rust() const { return rust_db() != nullptr; }

  HogDbStatus<DBItem> get(std::span<const std::byte> key)
  {
    if (auto *rust = rust_db())
      return rust->get(key);
    return get(ScalableMap::HashedKey(key));
  }

  HogDbStatus<DBItem> get(ScalableMap::HashedKey query)
  {
    return read<DBItem>(
        query, [](auto &db, const auto &query) { return db.get(query); },
        [](const LayerHit &hit) {
          return DBItem{.type = hit.row->type(), .value = hit.pin()};
        });
  }

  HogDbStatus<void> get_if_type(std::span<const std::byte> key, uint8_t type,
                                std::span<std::byte> val_out)
  {
    return read<void>(
        key,
        [&](auto &db, const auto &query) {
          return db.get_if_type(query, type, val_out);
        },
        [&](const LayerHit &hit) -> HogDbStatus<void> {
          const auto value = hit.row->value();
          if (hit.row->type() != type || value.size() != val_out.size())
            return HogDbError(HogDbCode::kTypeMismatch);
          std::ranges::copy(value, val_out.begin());
          return {};
        });
  }

  HogDbStatus<OwningSpan<const std::byte>>
  get_if_type(std::span<const std::byte> key, uint8_t type)
  {
    return read<OwningSpan<const std::byte>>(
        key,
        [&](auto &db, const auto &query) {
          return db.get_if_type(query, type);
        },
        [&](const LayerHit &hit) -> HogDbStatus<OwningSpan<const std::byte>> {
          if (hit.row->type() != type)
            return HogDbError(HogDbCode::kTypeMismatch);
          return hit.pin();
        });
  }

  HogDbStatus<size_t> get_size(std::span<const std::byte> key)
  {
    return read<size_t>(
        key, [](auto &db, const auto &query) { return db.get_size(query); },
        [](const LayerHit &hit) { return hit.row->value().size(); });
  }

  HogDbStatus<uint8_t> get_type(std::span<const std::byte> key)
  {
    return read<uint8_t>(
        key, [](auto &db, const auto &query) { return db.get_type(query); },
        [](const LayerHit &hit) { return hit.row->type(); });
  }

  HogDbStatus<void> put(std::span<const std::byte> key, uint8_t type,
                        std::span<const std::byte> val)
  {
    return dispatch_status([&](auto &db) { return db.put(key, type, val); });
  }

  HogDbStatus<void> remove(std::span<const std::byte> key)
  {
    return dispatch_status([&](auto &db) { return db.remove(key); });
  }

  HogDbStatus<void>
  apply_partitions(const std::vector<std::vector<MaterializedChange>> &vecs,
                   WorkerPool &pool = WorkerPool::get_default_pool())
  {
    auto *r = rust_db();
    CHECK(r != nullptr);
    return r->apply_partitions(vecs, pool);
  }

  using SyncHookForTest = std::function<std::optional<HogDbStatus<uint64_t>>()>;

  void set_sync_hook_for_test(SyncHookForTest hook)
  {
    sync_hook_ = std::move(hook);
  }

  HogDbStatus<uint64_t> commit()
  {
    if (sync_hook_) [[unlikely]] {
      if (auto override_res = sync_hook_(); override_res.has_value()) {
        return *override_res;
      }
    }
    return dispatch_status([](auto &db) { return db.sync(); });
  }

  // commit_and_snapshot persists all pending changes and starts a full
  // snapshot on ramdb's snapshot thread so disk cleanup can reclaim the WAL
  // the snapshot covers. Returns the commit lsn without awaiting the
  // snapshot; if the snapshot fails, snapshot_recommended() stays true and
  // a later commit retries.
  HogDbStatus<uint64_t> commit_and_snapshot()
  {
    if (sync_hook_) [[unlikely]] {
      if (auto override_res = sync_hook_(); override_res.has_value()) {
        return *override_res;
      }
    }
    if (auto *r = rust_db()) {
      return r->sync_and_snapshot();
    }
    return cpp_db()
        .sync_and_snapshot(0)
        .transform([](auto &&ret) { return ret.first; })
        .transform_error(to_hog_db_error);
  }

  // snapshot_recommended returns true when enough WAL has accumulated
  // beyond snapshot coverage that commit_and_snapshot() would let disk
  // cleanup reclaim it.
  bool snapshot_recommended() const
  {
    if (const auto *r = rust_db()) {
      return r->snapshot_recommended();
    }
    return cpp_db().snapshot_recommended();
  }

  void register_metrics()
  {
    if (is_rust()) {
      RustRamdb::register_metrics();
      return;
    }
    if (auto *p = std::get_if<std::unique_ptr<Database>>(&engine_);
        p != nullptr && *p != nullptr) {
      (*p)->register_metrics();
    }
  }

  // disk_bytes_written returns the total bytes written to WAL log files since
  // the last database recovery.
  size_t disk_bytes_written() const
  {
    if (const auto *r = rust_db()) {
      return r->disk_bytes_written();
    }
    return cpp_db().disk_bytes_written();
  }

  void get_each_parallel(GetEachCallback fn,
                         size_t width = kDefaultParallelRangeWidth,
                         WorkerPool &pool = WorkerPool::get_default_pool())
  {
    if (auto *r = rust_db()) {
      r->get_each_parallel(std::move(fn), width, pool);
      return;
    }
    cpp_db().get_each_parallel(std::move(fn), width, pool);
  }

private:
  using Engine = std::variant<std::monostate, std::unique_ptr<Database>,
                              std::unique_ptr<RustRamdb>>;

  RustRamdb *rust_db()
  {
    auto *p = std::get_if<std::unique_ptr<RustRamdb>>(&engine_);
    return p != nullptr ? p->get() : nullptr;
  }

  const RustRamdb *rust_db() const
  {
    const auto *p = std::get_if<std::unique_ptr<RustRamdb>>(&engine_);
    return p != nullptr ? p->get() : nullptr;
  }

  Database &cpp_db()
  {
    auto *p = std::get_if<std::unique_ptr<Database>>(&engine_);
    CHECK(p != nullptr && *p != nullptr);
    return **p;
  }

  const Database &cpp_db() const
  {
    const auto *p = std::get_if<std::unique_ptr<Database>>(&engine_);
    CHECK(p != nullptr && *p != nullptr);
    return **p;
  }

  Engine engine_;
  SyncHookForTest sync_hook_;
  RAMDB *base_ = nullptr;
  Layers layers_;

  // The arena stores just the key for a deletion and key, type, value
  // for a put. An empty value still has a type byte.
  struct Slot {
    const std::byte *bytes;
    uint32_t item_len;
    uint16_t key_len;
    uint16_t tag;

    std::span<const std::byte> key() const { return {bytes, key_len}; }
    bool removed() const { return item_len == key_len; }
    uint8_t type() const { return std::to_integer<uint8_t>(bytes[key_len]); }
    std::span<const std::byte> value() const
    {
      return std::span(bytes, item_len).subspan(key_len + 1);
    }
  };
  static_assert(sizeof(Slot) == 16);

  // Only a span escaping the read needs to keep a reference to the layer.
  struct LayerHit {
    const Slot *row;
    const std::shared_ptr<const Layer> *owner;
    OwningSpan<const std::byte> pin() const
    {
      return OwningSpan<const std::byte>(row->value(), [keep = *owner] {});
    }
  };
  std::optional<LayerHit> lookup(ScalableMap::HashedKey query) const;

  // Preserve each backend's typed, size-only and fixed-buffer fast paths.
  // A tombstone shadows the backend even for metadata reads.
  template<typename T, typename Backend, typename Overlay>
  HogDbStatus<T> read(std::span<const std::byte> key, Backend backend,
                      Overlay overlay)
  {
    if (!base_)
      return dispatch_status([&](auto &db) { return backend(db, key); });
    return read<T>(ScalableMap::HashedKey(key), backend, overlay);
  }

  template<typename T, typename Backend, typename Overlay>
  HogDbStatus<T> read(ScalableMap::HashedKey query, Backend backend,
                      Overlay overlay)
  {
    if (base_) {
      if (const auto hit = lookup(query)) {
        if (hit->row->removed())
          return HogDbError(HogDbCode::kNotFound);
        return overlay(*hit);
      }
    }
    auto &db = base_ ? *base_ : *this;
    if (auto *rust = db.rust_db())
      return backend(*rust, query.key);
    return backend(db.cpp_db(), query).transform_error(to_hog_db_error);
  }
};

// Prefix is a prefix appended to each key to form an overall key that
// indicates the category of data being stored. The rest of the key is normally
// a contract address, except for kContractCode and kContractRefcount, which use
// the hash of the contract code blob as the rest of their key.
//
// Warning: These key prefixes are persisted on disk so they cannot be changed
// without migrating existing data.
//
// Not every prefix type is included in the db hash: state-item prefixes (see
// is_state_item) are folded into the consensus StorageLongHash, while
// kNativeTokenAge and kGlobalMetadata are not.
//
// Because these bytes are persisted verbatim as the first byte of each key --
// and, for state items, hashed into consensus -- they must be fixed protocol
// bytes. They use `u8'...'` character literals, whose value is the
// standard-mandated UTF-8 code unit (== ASCII here) regardless of the ordinary
// execution character set (`-fexec-charset`). An ordinary `'B'` would instead
// take an implementation-defined value, so a build with e.g. an EBCDIC
// execution charset would persist different bytes and hash differently. See
// hogd issue #2600.
enum class Prefix : uint8_t {
  kNativeTokenAge = u8'A',
  kBalance = u8'B',
  kAddressAuthData = u8'D',
  kAddressMetadata = u8'M',
  kContractDataKey = u8'K',
  kContractCode = u8'C',
  kContractRefcount = u8'R',
  kReplayCache = u8'U',
  kRetrocausalQueueBlock = u8'Q',
  // global info, like the db tip, have prefixes that begin with (and may
  // extend) this byte
  kGlobalMetadata = u8'<',
};

// Warning: you may have to update this if you make changes to Prefix.
constexpr bool
is_state_item(std::span<const std::byte> key)
{
  if (key.empty()) {
    return false;
  }

  auto prefix = static_cast<Prefix>(key[0]);
  switch (prefix) {
  case Prefix::kBalance:
  case Prefix::kAddressAuthData:
  case Prefix::kAddressMetadata:
  case Prefix::kContractDataKey:
  case Prefix::kContractRefcount:
  case Prefix::kContractCode:
  case Prefix::kReplayCache:
  case Prefix::kRetrocausalQueueBlock:
    return true;
  case Prefix::kNativeTokenAge:
  case Prefix::kGlobalMetadata:
    return false;
  default:
    error("unknown prefix: {}", std::to_underlying(prefix));
    return false;
  }
}

// owning_shard returns the shard that holds `key`. Every shard has its own
// copy of the global metadata keys, so for those keys owning_shard returns
// std::nullopt. hogdb writes every key, so an empty key or an unknown prefix is
// a bug in hogdb, and owning_shard panics.
//
// The switch has no default case. If you add a value to Prefix, the compiler
// reports that this switch does not handle it.
inline std::optional<size_t>
owning_shard(std::span<const std::byte> key, size_t total_shards)
{
  CHECK(!key.empty());
  auto prefix = static_cast<Prefix>(key[0]);
  switch (prefix) {
  case Prefix::kNativeTokenAge:
  case Prefix::kBalance:
  case Prefix::kAddressAuthData:
  case Prefix::kAddressMetadata:
  case Prefix::kContractDataKey:
  case Prefix::kReplayCache:
  case Prefix::kRetrocausalQueueBlock:
    // The address is the 32 bytes after the prefix.
    CHECK_GE(key.size(), 1 + kAddressSize);
    return shard_of_address(key.subspan<1, kAddressSize>(), total_shards);
  case Prefix::kContractCode:
  case Prefix::kContractRefcount:
    // The bytes after the prefix are the hash of the code.
    return kContractCodeShard;
  case Prefix::kGlobalMetadata:
    return std::nullopt;
  }
  panic("owning_shard: unknown key prefix {}", std::to_underlying(prefix));
}

constexpr auto
make_address_key(const Address &addr, Prefix p)
{
  std::array<std::byte, kAddressSize + 1> ret;
  std::ranges::copy(addr.as_bytes(),
                    std::begin(std::as_writable_bytes(std::span(ret))) + 1);
  ret[0] = static_cast<std::byte>(p);
  return ret;
}

constexpr auto
make_contract_code_key(const SHA256Hash &hash)
{
  std::array<std::byte, hash.size() + 1> ret;
  std::ranges::copy(std::as_bytes(std::span(hash)),
                    std::begin(std::span(ret)) + 1);
  ret[0] = static_cast<std::byte>(Prefix::kContractCode);
  return ret;
}

// Native-token ages are scheduler bookkeeping, not state items.
// Existing databases store these rows with type 0.
inline constexpr uint8_t kNativeTokenAgeRow = 0;

// State item type identifiers stored in the type field in ramdb. Values must
// never overlap, even under different key prefixes. Every value is
// consensus-frozen once shipped -- the (key, type, value) triple of each
// state item feeds the db_hash.
//
// kNNInt128/kBytes/kRetrocausalQueue are used where multiple types can be
// stored at an address (ItemKeys; address balances are also marked as
// kNNInt128 since hog_db treats them like a special ItemKey for native
// tokens).
//
// The kContractCode* types mark Prefix::kContractCode rows. A code row whose
// serialized Contract fits one RAMDB item is stored inline
// (kContractCodeInline) -- the exact layout that predates chunking, so
// existing state and its db_hash contribution are unchanged. A larger row is
// stored as a head item (same 33-byte key, type kContractCodeChunkedHead,
// value = XDR uint32 total length) plus payload chunks at 34-byte keys
// (prefix || hash || chunk index), type kContractCodeChunk. The layout is a
// pure function of the serialized size, so every node produces identical
// items (and identical db_hash deltas).
enum : uint8_t {
  // Predates chunking (and the other type identifiers); must stay 0.
  kContractCodeInline = 0,
  kNNInt128 = 1,
  kBytes = 2,
  kRetrocausalQueue = 3,
  // Chunked contract code rows (#2569).
  kContractCodeChunkedHead = 4,
  kContractCodeChunk = 5,
  // Prefix::kContractRefcount rows: the count as a little-endian uint64, never
  // zero.
  kContractRefcount = 6,
};

// Payload bytes per chunk item, sized so every chunk satisfies item_fits for
// a 34-byte chunk key. This keeps the RAMDB item ceiling private to
// ramdb/hog_db: callers above the DAO never see it.
inline constexpr size_t kContractCodeChunkPayloadSize = 63_KiB;
static_assert(Database::item_fits(sizeof(SHA256Hash) + 2,
                                  kContractCodeChunkPayloadSize));

constexpr auto
make_contract_code_chunk_key(const SHA256Hash &hash, uint8_t chunk_index)
{
  std::array<std::byte, hash.size() + 2> ret;
  ret[0] = static_cast<std::byte>(Prefix::kContractCode);
  std::ranges::copy(std::as_bytes(std::span(hash)),
                    std::begin(std::span(ret)) + 1);
  ret[hash.size() + 1] = static_cast<std::byte>(chunk_index);
  return ret;
}

// Emits the RAMDB items that store one contract code row, in write order, as
// put(key_span, type, value_span) calls. Chunks are emitted before the
// chunked head so a reader that finds a head always finds complete chunks
// (code rows are content-addressed and never modified or deleted). Shared by
// HogDbDAO::write_contract_code and NewContractLock::stage_committed_changes so
// the two write paths cannot diverge.
template<typename PutFn>
void
for_each_contract_code_item(const SHA256Hash &hash,
                            std::span<const std::byte> buf, PutFn &&put)
{
  auto head_key = make_contract_code_key(hash);
  auto head_key_span = std::as_bytes(std::span(head_key));
  if (Database::item_fits(head_key.size(), buf.size())) {
    put(head_key_span, kContractCodeInline, buf);
    return;
  }

  const size_t chunk_count = (buf.size() + kContractCodeChunkPayloadSize - 1) /
                             kContractCodeChunkPayloadSize;
  // One-byte chunk indexes. InvokeTX::request_new_contract bounds production
  // rows far below this; only a buggy direct caller can exceed it.
  CHECK(chunk_count <= 255);

  for (size_t i = 0; i < chunk_count; ++i) {
    auto chunk_key =
        make_contract_code_chunk_key(hash, static_cast<uint8_t>(i));
    const size_t off = i * kContractCodeChunkPayloadSize;
    put(std::as_bytes(std::span(chunk_key)), kContractCodeChunk,
        buf.subspan(off,
                    std::min(kContractCodeChunkPayloadSize, buf.size() - off)));
  }

  auto total_len = x23::serialize(static_cast<uint32_t>(buf.size()));
  put(head_key_span, kContractCodeChunkedHead,
      std::as_bytes(std::span(total_len)));
}

// The number of addresses whose kAddressMetadata row names a code hash. It is
// hashed state, so each count has one encoding: a kContractRefcount row for a
// nonzero count, and no row for zero.
constexpr auto
make_contract_refcount_key(const SHA256Hash &hash)
{
  std::array<std::byte, hash.size() + 1> ret;
  std::ranges::copy(std::as_bytes(std::span(hash)),
                    std::begin(std::span(ret)) + 1);
  ret[0] = static_cast<std::byte>(Prefix::kContractRefcount);
  return ret;
}

// The value bytes of a refcount row holding [count]. [count] must be nonzero;
// see make_contract_refcount_key. Little-endian, so reading a row back is a
// plain 8-byte load on the hosts hogd runs on.
inline std::array<std::byte, sizeof(uint64_t)>
contract_refcount_to_bytes(uint64_t count)
{
  CHECK_GT(count, 0U);
  return std::bit_cast<std::array<std::byte, sizeof(uint64_t)>>(
      cpu_to_le(count));
}

// The count a stored refcount row holds, or kCorruption for a row that is not
// the canonical encoding of a nonzero count.
inline HogDbStatus<uint64_t>
contract_refcount_from_item(uint8_t type, std::span<const std::byte> value)
{
  if (type != kContractRefcount || value.size() != sizeof(uint64_t))
    return HogDbError(HogDbCode::kCorruption);
  // memcpy, not a cast: item values are not 8-byte aligned.
  uint64_t count = 0;
  std::memcpy(&count, value.data(), sizeof(count));
  count = le_to_cpu(count);
  if (count == 0)
    return HogDbError(HogDbCode::kCorruption);
  return count;
}

constexpr auto
make_contract_data_key(std::span<const std::byte> key)
{
  x23::Vec<std::byte> buf;
  buf.resize_uninitialized(key.size() + 1);
  buf[0] = static_cast<std::byte>(Prefix::kContractDataKey);
  std::ranges::copy(key, std::begin(std::span(buf)) + 1);
  return buf;
}

constexpr size_t kContractDataItemKeySize = 1 + kAddressSize + kItemKeySize;

// Bytestrings are stored raw under a contract-data key, so the protocol's
// ceiling has to fit a ramdb item. Raising it past this point would make every
// large bytestring a kTooBig write rather than a rejected one.
static_assert(Database::item_fits(kContractDataItemKeySize,
                                  kBytestringCeilingLen));

constexpr auto
make_contract_data_key(const ItemKey &key)
{
  assert(key.is_contract_data());
  auto key_bytes = key.as_bytes();
  assert(key_bytes.size() == kContractDataItemKeySize - 1);
  std::array<std::byte, kContractDataItemKeySize> ret;
  ret[0] = static_cast<std::byte>(Prefix::kContractDataKey);
  std::ranges::copy(key_bytes, std::begin(ret) + 1);
  return ret;
}

// ItemLockCacheData is the data we use to cache type-specific info,
// like the nnint base value, so we don't have to load that on each
// request_nnint128.

class ItemLockCacheData {
public:
  static ItemLockCacheData from_balance(std::optional<int128_t> balance)
  {
    return ItemLockCacheData(CachedBalance{balance});
  }

  static ItemLockCacheData from_nnint128_base(int128_t base_value)
  {
    return ItemLockCacheData(CachedNNInt128Base{base_value});
  }

  static ItemLockCacheData from_auth_row(AddressAuthData row)
  {
    return ItemLockCacheData(
        CachedAuthRow{std::make_unique<const AddressAuthData>(std::move(row))});
  }

  static ItemLockCacheData from_none() { return ItemLockCacheData(); }
  static ItemLockCacheData from_rcq() { return ItemLockCacheData(CachedRCQ{}); }

  bool is_cached_balance() const
  {
    return std::holds_alternative<CachedBalance>(data_);
  }

  bool is_cached_nnint128_base() const
  {
    return std::holds_alternative<CachedNNInt128Base>(data_);
  }

  bool is_cached_auth_row() const
  {
    return std::holds_alternative<CachedAuthRow>(data_);
  }

  bool is_none() const { return std::holds_alternative<std::monostate>(data_); }
  bool is_rcq() const { return std::holds_alternative<CachedRCQ>(data_); }

  std::optional<int128_t> get_cached_balance() const
  {
    assert(std::holds_alternative<CachedBalance>(data_));
    return std::get<CachedBalance>(data_).balance;
  }

  int128_t get_cached_nnint128_base() const
  {
    assert(std::holds_alternative<CachedNNInt128Base>(data_));
    return std::get<CachedNNInt128Base>(data_).base_value;
  }

  std::unique_ptr<const AddressAuthData> take_cached_auth_row()
  {
    assert(std::holds_alternative<CachedAuthRow>(data_));
    return std::move(std::get<CachedAuthRow>(data_).row);
  }

private:
  struct CachedBalance {
    std::optional<int128_t> balance;
  };

  struct CachedNNInt128Base {
    int128_t base_value;
  };

  struct CachedAuthRow {
    std::unique_ptr<const AddressAuthData> row;
  };

  // Tag-only: no cached data. RCQ metadata is loaded lazily by
  // RetrocausalQueueLock. The tag's purpose is to let ItemLock detect
  // type changes that require cleanup of RCQ block entries.
  struct CachedRCQ {};

  ItemLockCacheData() : data_(std::monostate{}) {}
  ItemLockCacheData(CachedBalance balance) : data_(balance) {}
  ItemLockCacheData(CachedNNInt128Base nnint128_base) : data_(nnint128_base) {}
  ItemLockCacheData(CachedRCQ /*tag*/) : data_(CachedRCQ{}) {}
  ItemLockCacheData(CachedAuthRow auth_row) : data_(std::move(auth_row)) {}

  std::variant<std::monostate, CachedBalance, CachedNNInt128Base, CachedRCQ,
               CachedAuthRow>
      data_;
};

// create a key for a replay cache data item that holds nonces for with a
// particular expiry block height. Exposed so that ReplayCacheLock can use it
// to formulate correct keys to sub-items that are part of each replay cache.
constexpr auto
make_replay_cache_data_key(const Address &addr, BlockHeight height)
{
  std::array<std::byte, kAddressSize + 1 + sizeof(BlockHeight)> ret;
  std::ranges::copy(addr.as_bytes(),
                    std::begin(std::as_writable_bytes(std::span(ret))) + 1);
  ret[0] = static_cast<std::byte>(Prefix::kReplayCache);

  auto h = cpu_to_le(height);
  std::ranges::copy(std::as_bytes(std::span(&h, 1)),
                    std::begin(std::as_writable_bytes(std::span(ret))) + 1 +
                        kAddressSize);
  return ret;
}

constexpr size_t kRetrocausalQueueBlockKeySize =
    kContractDataItemKeySize + sizeof(uint64_t);

// Retrocausal queues are always keyed by a contract-data ItemKey: the same
// ItemKey is routed through make_contract_data_key() to build the metadata
// key, which asserts the same invariant. That fixes this key's size, so it
// can live in the caller's frame rather than in a heap temporary.
constexpr auto
make_retrocausal_queue_block_key(const ItemKey &key, uint64_t block_number)
{
  CHECK(key.is_contract_data());
  std::span<const std::byte> key_bytes = key.as_bytes();
  CHECK(key_bytes.size() == kContractDataItemKeySize - 1);

  std::array<std::byte, kRetrocausalQueueBlockKeySize> ret;
  ret[0] = static_cast<std::byte>(Prefix::kRetrocausalQueueBlock);

  std::ranges::copy(key_bytes, std::begin(ret) + 1);

  auto n = cpu_to_le(block_number);
  std::ranges::copy(std::as_bytes(std::span(&n, 1)),
                    std::begin(ret) + 1 + key_bytes.size());

  return ret;
}

class HogDbDAO {
public:
  HogDbDAO() = default;
  explicit HogDbDAO(RAMDB &&db) : db_(std::move(db)) {}

  // returns the low-level ramdb (direct access to the DB).
  RAMDB &get_ramdb() { return db_; }

  // Create a ChangeSet for accumulating materialized changes.
  // When compute_hash is true, put()/remove() accumulate LtHash16 deltas
  // inline; when false, hashing is skipped entirely.
  ChangeSet create_changeset(bool compute_hash = true);

  // Apply all materialized changes from a ChangeSet to the database.
  HogDbStatus<void> apply(ChangeSet &changes,
                          WorkerPool &pool = WorkerPool::get_default_pool());

  // commit persists all pending changes in durable storage.
  HogDbStatus<uint64_t> commit() { return db_.commit(); }

  // commit_and_snapshot persists all pending changes and starts a
  // background full snapshot so disk cleanup can reclaim the WAL the
  // snapshot covers. Returns the commit lsn without awaiting the snapshot.
  HogDbStatus<uint64_t> commit_and_snapshot()
  {
    return db_.commit_and_snapshot();
  }

  // snapshot_recommended returns true when the WAL beyond snapshot
  // coverage is worth reclaiming with commit_and_snapshot().
  bool snapshot_recommended() const { return db_.snapshot_recommended(); }

  // disk_bytes_written returns the total bytes written to WAL log files since
  // the last database recovery.
  size_t disk_bytes_written() const { return db_.disk_bytes_written(); }

  // enable_debug_invariants turns on the checks for the next block commit.
  //
  // The native-token conservation check needs all balances. A shard has only
  // some of them, so the check runs only when there is one shard. When there
  // are more shards, a check runs that this shard writes only its own keys.
  void enable_debug_invariants(StorageCostModel const &cost_model,
                               ShardIdentity const &identity)
  {
    assert(invariants_.empty());
    if (identity.total_shards == 1) {
      invariants_.push_back(
          std::make_unique<NativeTokenConservationInvariant>(cost_model));
    }
    else {
      invariants_.push_back(
          std::make_unique<ShardOwnershipInvariant>(identity));
    }
    invariants_.push_back(std::make_unique<NativeTokenAgeInvariant>());
    // Unconditional: once metadata and refcount rows split across shards, a
    // shard sees only one side of this check, and it fails so that we notice.
    invariants_.push_back(std::make_unique<ContractRefcountInvariant>());
  }

  void clear_invariants() { invariants_.clear(); }

  bool check_invariants()
  {
    bool ret = true;
    for (auto &invariant : invariants_) {
      if (!invariant->check()) {
        ret = false;
        break;
      }
    }
    invariants_.clear();
    return ret;
  }

  // for_each_state_item calls fn in parallel for every item that needs to be
  // included in the db hash. It is typically used at initialization time when
  // the database is first loaded.
  void for_each_state_item(GetEachCallback fn);

  // computes the db hash from scratch.
  StorageLongHash compute_full_db_hash();

  //
  // Global Operations
  //

  HogDbStatus<DbTip> read_dbtip();
  HogDbStatus<void> write_dbtip(const DbTip &tip);

  HogDbStatus<StorageCostModel> read_cost_model();
  HogDbStatus<void> write_cost_model(const StorageCostModel &cost_model);

  //
  // Address Operations
  //

  HogDbStatus<int128_t> read_address_balance(const Address &addr);
  HogDbStatus<NativeTokenAge>
  read_address_average_native_token_age(const Address &addr);
  HogDbStatus<AddressAuthData> read_address_auth_data(const Address &addr);
  HogDbStatus<DeployedContractHash> read_address_metadata(const Address &addr);
  HogDbStatus<ReplayCacheMetadata>
  read_address_replay_cache_meta(Address const &addr);
  HogDbStatus<ReplayCacheData>
  read_address_replay_cache_data(Address const &addr, BlockHeight height);

  HogDbStatus<void> write_address_balance(const Address &addr, int128_t val);
  HogDbStatus<void>
  write_address_average_native_token_age(const NativeTokenAge &age);
  HogDbStatus<void> write_address_auth_data(const Address &addr,
                                            const AddressAuthData &auth);
  HogDbStatus<void> write_address_metadata(Address const &addr,
                                           const DeployedContractHash &hash);
  HogDbStatus<void>
  write_address_replay_cache_meta(Address const &addr,
                                  ReplayCacheMetadata const &meta);
  HogDbStatus<void>
  write_address_replay_cache_data(Address const &addr, BlockHeight height,
                                  ReplayCacheData const &data);
  HogDbStatus<void> remove_address_replay_cache_data(const Address &addr,
                                                     BlockHeight height);

  HogDbStatus<RetrocausalQueueBlock>
  read_retrocausal_queue_block(const ItemKey &key, uint64_t block_number);
  HogDbStatus<void>
  write_retrocausal_queue_block(const ItemKey &key,
                                const RetrocausalQueueBlock &block);
  HogDbStatus<void> remove_retrocausal_queue_block(const ItemKey &key,
                                                   uint64_t block_number);

  HogDbStatus<RetrocausalQueueMetadata>
  read_retrocausal_queue_metadata(const ItemKey &key);
  HogDbStatus<void>
  write_retrocausal_queue_metadata(const ItemKey &key,
                                   const RetrocausalQueueMetadata &metadata);
  HogDbStatus<void> remove_retrocausal_queue_metadata(const ItemKey &key);

  //
  // Contract Code Operations
  //

  HogDbStatus<OwningSpan<const std::byte>>
  read_contract_code(const SHA256Hash &hash);
  HogDbStatus<void> write_contract_code(const SHA256Hash &hash,
                                        std::span<const std::byte> buf);

  // read_contract_refcount returns the number of addresses deployed with the
  // code [hash]: 0 when there is no refcount row, and kCorruption for a row
  // that is not a canonical count (see make_contract_refcount_key).
  HogDbStatus<uint64_t> read_contract_refcount(const SHA256Hash &hash);
  // write_contract_refcount stores [count] for [hash]. A count of 0 removes the
  // row.
  HogDbStatus<void> write_contract_refcount(const SHA256Hash &hash,
                                            uint64_t count);

  //
  // ItemKey Operations
  //

  HogDbStatus<int128_t> read_nnint128(const ItemKey &key);
  HogDbStatus<OwningSpan<const std::byte>> read_bytes(const ItemKey &key);
  // read any of the item types
  HogDbStatus<DBItem> read_contract_data_item(const ItemKey &key);

  HogDbStatus<void> write_nnint128(const ItemKey &key, int128_t val);
  HogDbStatus<void> write_bytes(const ItemKey &key,
                                std::span<const std::byte> buf);

  HogDbStatus<std::pair<int128_t, ItemLockCacheData>>
  get_charged_storage_cost_and_cache_data(const ItemKey &key,
                                          StorageCostModel const *cost_model);
  HogDbStatus<int8_t> get_item_type(const ItemKey &key);

  HogDbStatus<void> remove_item(const ItemKey &key);

private:
  std::optional<HogDbStatus<DBItem>>
  get_before_item(std::span<const std::byte> key)
  {
    if (!invariants_.empty()) {
      return db_.get(key);
    }
    return std::nullopt;
  }

  void update_invariants_post(std::span<const std::byte> key,
                              std::optional<HogDbStatus<DBItem>> const &before)
  {
    if (!invariants_.empty()) {
      assert(before.has_value());
      auto after = db_.get(key);
      for (auto &invariant : invariants_) {
        invariant->log_item_change(key, *before, after);
      }
    }
  }

  std::vector<std::unique_ptr<HogdbInvariant>> invariants_;
  RAMDB db_;
};

} // namespace hogd
