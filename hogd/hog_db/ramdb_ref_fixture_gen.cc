// Phase 2A reference fixture generator built against C++ ramdb + hog_db
// helpers.
//
// Executes deterministic seeded operation sequences against Engine A (C++
// ramdb) and exports canonical TSV fixtures containing every operation, its
// observed typed result / error / LSN, sorted logical rows, and LtHash16 state
// hash.
//
// Usage: ramdb_ref_fixture_gen <output_dir>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "hogd/base/io.h"
#include "hogd/base/types.h"
#include "hogd/crypto/lthash16.h"
#include "hogd/hog_db/db_hash.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/init.h"
#include "hogd/ramdb/constants.h"
#include "hogd/ramdb/db.h"
#include "hogd/ramdb/db_status.h"

namespace hogd {
namespace {

constexpr size_t kFixtureHeapBytes = 64_MiB;
constexpr size_t kFixtureWalThreshold = 256_KiB;

struct SplitMix64 {
  uint64_t state;
  explicit SplitMix64(uint64_t seed) : state(seed) {}
  uint64_t next()
  {
    uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }
};

std::string
to_hex(std::span<const std::byte> bytes)
{
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (std::byte b : bytes) {
    uint8_t v = static_cast<uint8_t>(b);
    out.push_back(kHex[v >> 4]);
    out.push_back(kHex[v & 0x0f]);
  }
  return out;
}

std::vector<std::byte>
make_bytes(std::string_view s)
{
  std::vector<std::byte> out(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    out[i] = static_cast<std::byte>(static_cast<uint8_t>(s[i]));
  }
  return out;
}

std::vector<std::byte>
make_pattern(uint64_t seed, size_t len)
{
  SplitMix64 rng(seed);
  std::vector<std::byte> out(len);
  size_t i = 0;
  while (i + 8 <= len) {
    uint64_t v = rng.next();
    std::memcpy(out.data() + i, &v, 8);
    i += 8;
  }
  if (i < len) {
    uint64_t v = rng.next();
    std::memcpy(out.data() + i, &v, len - i);
  }
  return out;
}

std::vector<std::byte>
make_prefixed_key(Prefix p, uint64_t id, size_t body_len = 32)
{
  std::vector<std::byte> key(1 + body_len);
  key[0] = static_cast<std::byte>(p);
  auto body = make_pattern(id ^ (static_cast<uint64_t>(p) << 56), body_len);
  std::ranges::copy(body, key.begin() + 1);
  return key;
}

std::string
status_name(DBCode code)
{
  switch (code) {
  case DBCode::kNotFound:
    return "not_found";
  case DBCode::kExists:
    return "exists";
  case DBCode::kTypeMismatch:
    return "type_mismatch";
  case DBCode::kTooBig:
    return "too_big";
  case DBCode::kNoMemory:
    return "no_memory";
  case DBCode::kInternal:
    return "internal";
  case DBCode::kIO:
    return "io";
  case DBCode::kCorruption:
    return "corruption";
  case DBCode::kBusy:
    return "busy";
  }
  return "unknown";
}

struct Row {
  std::vector<std::byte> key;
  uint8_t tag;
  std::vector<std::byte> val;
};

struct ScanSnapshot {
  std::vector<Row> rows;
  std::string lthash16_hex;
};

ScanSnapshot
scan_db(Database &db)
{
  std::vector<Row> rows;
  LtHash16 state_hash;
  db.get_each([&](std::span<const std::byte> key, uint8_t tag,
                  std::span<const std::byte> val) {
    lthash_add_item(state_hash, key, tag, val);
    rows.push_back(Row{
        .key = std::vector<std::byte>(key.begin(), key.end()),
        .tag = tag,
        .val = std::vector<std::byte>(val.begin(), val.end()),
    });
  });
  std::ranges::sort(rows, [](const Row &a, const Row &b) {
    return std::ranges::lexicographical_compare(a.key, b.key);
  });
  StorageLongHash long_hash = db_hash_from_lthash16(state_hash);
  return ScanSnapshot{
      .rows = std::move(rows),
      .lthash16_hex = to_hex(std::as_bytes(std::span(long_hash))),
  };
}

class FixtureRecorder {
public:
  FixtureRecorder(uint64_t seed, std::string name,
                  const std::filesystem::path &out_file)
    : seed_(seed), name_(std::move(name)), out_(out_file, std::ios::trunc)
  {
    if (!out_) {
      std::cerr << "Failed to open output file: " << out_file << "\n";
      std::exit(1);
    }
    auto tmp = Directory::open_temporary();
    if (!tmp) {
      std::cerr << "Failed to open temp dir\n";
      std::exit(1);
    }
    db_dir_ = tmp->get_path();
    heap_size_ = Database::estimate_heap_size(kFixtureHeapBytes);
    open_latest_checked();

    out_ << "# ramdb-ref-fixture-v1\tseed=" << seed_ << "\tname=" << name_
         << "\n";
  }

  ~FixtureRecorder()
  {
    db_.reset();
    std::error_code ec;
    std::filesystem::remove_all(db_dir_, ec);
  }

  void finish()
  {
    if (finished_) {
      return;
    }
    finished_ = true;
    out_ << "END\t" << seed_ << "\t" << op_idx_ << "\t" << lsn_ << "\n";
    out_.flush();
    out_.close();
    if (!out_) {
      std::cerr << "Failed writing fixture file for scenario " << name_ << "\n";
      std::exit(1);
    }
  }

  uint64_t op_count() const { return op_idx_; }
  uint64_t lsn() const { return lsn_; }
  const std::string &last_lthash16_hex() const { return last_lthash16_hex_; }

  void put(std::span<const std::byte> key, uint8_t tag,
           std::span<const std::byte> val)
  {
    auto res = db_->put(key, tag, val);
    std::string st = res ? "ok" : status_name(res.error().code());
    out_ << "PUT\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_ << "\t"
         << to_hex(key) << "\t" << static_cast<unsigned>(tag) << "\t"
         << to_hex(val) << "\t" << st << "\n";
  }

  void remove(std::span<const std::byte> key)
  {
    auto res = db_->remove(key);
    std::string st = res ? "ok" : status_name(res.error().code());
    out_ << "REMOVE\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_ << "\t"
         << to_hex(key) << "\t" << st << "\n";
  }

  void get(std::span<const std::byte> key)
  {
    auto res = db_->get(key);
    out_ << "GET\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_ << "\t"
         << to_hex(key) << "\t";
    if (res) {
      out_ << "ok\t" << static_cast<unsigned>(res->type) << "\t"
           << to_hex(res->value) << "\n";
    }
    else {
      out_ << status_name(res.error().code()) << "\t-\t-\n";
    }
  }

  void get_if_type(std::span<const std::byte> key, uint8_t req_tag)
  {
    auto res = db_->get_if_type(key, req_tag);
    out_ << "GET_IF_TYPE\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_
         << "\t" << to_hex(key) << "\t" << static_cast<unsigned>(req_tag)
         << "\t";
    if (res) {
      out_ << "ok\t" << to_hex(*res) << "\n";
    }
    else {
      out_ << status_name(res.error().code()) << "\t-\n";
    }
  }

  void get_if_type_exact(std::span<const std::byte> key, uint8_t req_tag,
                         size_t req_len)
  {
    std::vector<std::byte> buf(req_len, std::byte{0xa5});
    auto res = db_->get_if_type(key, req_tag, std::span(buf));
    out_ << "GET_IF_TYPE_EXACT\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_
         << "\t" << to_hex(key) << "\t" << static_cast<unsigned>(req_tag)
         << "\t" << req_len << "\t";
    if (res) {
      out_ << "ok\t" << to_hex(buf) << "\n";
    }
    else {
      // C++ leaves val_out untouched on error; assert that here so our
      // fixture contract guarantees non-modification on mismatch/not_found.
      for (std::byte b : buf) {
        if (b != std::byte{0xa5}) {
          std::cerr << "C++ get_if_type_exact modified buffer on error!\n";
          std::exit(1);
        }
      }
      out_ << status_name(res.error().code()) << "\t-\n";
    }
  }

  void get_size(std::span<const std::byte> key)
  {
    auto res = db_->get_size(key);
    out_ << "GET_SIZE\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_ << "\t"
         << to_hex(key) << "\t";
    if (res) {
      out_ << "ok\t" << *res << "\n";
    }
    else {
      out_ << status_name(res.error().code()) << "\t-\n";
    }
  }

  void get_type(std::span<const std::byte> key)
  {
    auto res = db_->get_type(key);
    out_ << "GET_TYPE\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_ << "\t"
         << to_hex(key) << "\t";
    if (res) {
      out_ << "ok\t" << static_cast<unsigned>(*res) << "\n";
    }
    else {
      out_ << status_name(res.error().code()) << "\t-\n";
    }
  }

  void probe_all(std::span<const std::byte> key, uint8_t tag_a, uint8_t tag_b,
                 size_t len_a, size_t len_b)
  {
    get(key);
    get_size(key);
    get_type(key);
    get_if_type(key, tag_a);
    get_if_type(key, tag_b);
    get_if_type_exact(key, tag_a, len_a);
    get_if_type_exact(key, tag_a, len_b);
    get_if_type_exact(key, tag_b, len_a);
  }

  uint64_t sync()
  {
    auto res = db_->sync();
    if (!res) {
      std::cerr << "C++ sync failed: " << status_name(res.error().code())
                << "\n";
      std::exit(1);
    }
    uint64_t new_lsn = *res;
    out_ << "SYNC\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_ << "\tok\t"
         << new_lsn << "\n";
    lsn_ = new_lsn;
    return new_lsn;
  }

  uint64_t sync_and_snapshot()
  {
    auto res = db_->sync_and_snapshot(0);
    if (!res) {
      std::cerr << "C++ sync_and_snapshot failed: "
                << status_name(res.error().code()) << "\n";
      std::exit(1);
    }
    uint64_t new_lsn = res->first;
    auto snap_status = res->second.get();
    if (!snap_status) {
      std::cerr << "C++ snapshot background failed: "
                << status_name(snap_status.error().code()) << "\n";
      std::exit(1);
    }
    out_ << "SYNC_AND_SNAPSHOT\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_
         << "\tok\t" << new_lsn << "\n";
    lsn_ = new_lsn;
    return new_lsn;
  }

  void scan_sorted()
  {
    ScanSnapshot snap = scan_db(*db_);
    last_lthash16_hex_ = snap.lthash16_hex;
    out_ << "SCAN_SORTED\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_
         << "\t" << snap.rows.size() << "\t" << snap.lthash16_hex << "\n";
    for (const Row &r : snap.rows) {
      out_ << "ROW\t" << to_hex(r.key) << "\t" << static_cast<unsigned>(r.tag)
           << "\t" << to_hex(r.val) << "\n";
    }
  }

  void reopen()
  {
    db_.reset();
    open_latest_checked();
    out_ << "REOPEN\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_
         << "\tok\n";
  }

  void open_at_lsn(uint64_t target_lsn)
  {
    db_.reset();
    // C++ Database::open_lsn spawns DiskWriter::write_worker which creates
    // "{target_lsn}.log" on disk even for read-only inspection, which would
    // clobber an existing WAL starting at target_lsn (e.g. after open_truncate
    // or snapshot rollover). Inspect a clean directory copy in Engine A.
    auto clone_dir = Directory::open_temporary();
    if (!clone_dir) {
      std::cerr << "Failed to create temp clone dir for open_at_lsn\n";
      std::exit(1);
    }
    std::filesystem::path clone_path(clone_dir->get_path());
    for (const auto &entry : std::filesystem::directory_iterator(db_dir_)) {
      if (entry.is_regular_file()) {
        std::filesystem::copy_file(
            entry.path(), clone_path / entry.path().filename(),
            std::filesystem::copy_options::overwrite_existing);
      }
    }
    auto res = Database::open_lsn(clone_path.string(), target_lsn, heap_size_,
                                  0, kFixtureWalThreshold);
    if (res) {
      ScanSnapshot snap = scan_db(**res);
      out_ << "OPEN_AT_LSN\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_
           << "\t" << target_lsn << "\tok\t" << snap.rows.size() << "\t"
           << snap.lthash16_hex << "\n";
      for (const Row &r : snap.rows) {
        out_ << "ROW\t" << to_hex(r.key) << "\t" << static_cast<unsigned>(r.tag)
             << "\t" << to_hex(r.val) << "\n";
      }
      res->reset();
    }
    else if (res.error().code() == DBCode::kNotFound) {
      out_ << "OPEN_AT_LSN\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_
           << "\t" << target_lsn << "\tnot_found\t0\t-\n";
    }
    else {
      std::cerr << "Unexpected C++ open_lsn(" << target_lsn
                << ") error: " << status_name(res.error().code()) << "\n";
      std::exit(1);
    }
    std::error_code ec;
    std::filesystem::remove_all(clone_path, ec);
    open_latest_checked();
  }

  void open_truncate(uint64_t target_lsn)
  {
    db_.reset();
    auto res = Database::open_truncate(db_dir_, target_lsn, heap_size_, 0,
                                       kFixtureWalThreshold);
    if (res) {
      db_ = std::move(*res);
      ScanSnapshot snap = scan_db(*db_);
      last_lthash16_hex_ = snap.lthash16_hex;
      out_ << "OPEN_TRUNCATE\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_
           << "\t" << target_lsn << "\tok\t" << snap.rows.size() << "\t"
           << snap.lthash16_hex << "\n";
      for (const Row &r : snap.rows) {
        out_ << "ROW\t" << to_hex(r.key) << "\t" << static_cast<unsigned>(r.tag)
             << "\t" << to_hex(r.val) << "\n";
      }
      lsn_ = target_lsn;
    }
    else if (res.error().code() == DBCode::kNotFound) {
      out_ << "OPEN_TRUNCATE\t" << seed_ << "\t" << op_idx_++ << "\t" << lsn_
           << "\t" << target_lsn << "\tnot_found\t0\t-\n";
      open_latest_checked();
    }
    else {
      std::cerr << "Unexpected C++ open_truncate(" << target_lsn
                << ") error: " << status_name(res.error().code()) << "\n";
      std::exit(1);
    }
  }

private:
  void open_latest_checked()
  {
    auto res = Database::open(db_dir_, heap_size_, 0, kFixtureWalThreshold);
    if (!res) {
      std::cerr << "C++ Database::open failed: "
                << status_name(res.error().code()) << "\n";
      std::exit(1);
    }
    db_ = std::move(*res);
  }

  uint64_t seed_;
  std::string name_;
  std::string db_dir_;
  size_t heap_size_{0};
  std::unique_ptr<Database> db_;
  std::ofstream out_;
  uint64_t op_idx_{0};
  uint64_t lsn_{0};
  std::string last_lthash16_hex_;
  bool finished_{false};
};

// Scenario 1: missing keys, all hog_db prefixes & tags, type-only changes,
// wrong type & wrong exact buffer size, and LtHash16 state vs non-state rows.
void
run_scenario_101(const std::filesystem::path &out_file)
{
  FixtureRecorder rec(101, "typed_and_errors", out_file);

  auto k_missing = make_prefixed_key(Prefix::kBalance, 999);
  rec.probe_all(k_missing, kNNInt128, kBytes, 16, 8);
  rec.remove(k_missing);

  // Insert one key per hog_db Prefix family.
  auto k_bal = make_prefixed_key(Prefix::kBalance, 1);
  auto k_auth = make_prefixed_key(Prefix::kAddressAuthData, 2);
  auto k_meta = make_prefixed_key(Prefix::kAddressMetadata, 3);
  auto k_data = make_prefixed_key(Prefix::kContractDataKey, 4, 64);
  auto k_rc = make_prefixed_key(Prefix::kReplayCache, 5, 40);
  auto k_rcq = make_prefixed_key(Prefix::kRetrocausalQueueBlock, 6, 72);
  auto k_age = make_prefixed_key(Prefix::kNativeTokenAge, 7);
  auto k_tip = make_bytes("<DBTIP");

  auto v16 = make_pattern(1001, 16);
  auto v32 = make_pattern(1002, 32);
  auto v48 = make_pattern(1003, 48);

  rec.put(k_bal, kNNInt128, v16);
  rec.put(k_auth, 0, v32);
  rec.put(k_meta, 0, v32);
  rec.put(k_data, kBytes, v48);
  rec.put(k_rc, 0, v16);
  rec.put(k_rcq, kRetrocausalQueue, v48);
  rec.put(k_age, kNativeTokenAgeRow, v16);
  rec.put(k_tip, 0, v32);

  rec.probe_all(k_bal, kNNInt128, kBytes, 16, 15);
  rec.probe_all(k_data, kBytes, kNNInt128, 48, 49);
  rec.sync();
  rec.scan_sorted();

  // Type-only changes: identical value bytes, different tags (1 -> 2 -> 0 ->
  // 255 -> 1).
  rec.put(k_data, kNNInt128, v48);
  rec.probe_all(k_data, kNNInt128, kBytes, 48, 32);
  rec.sync();
  rec.scan_sorted();

  rec.put(k_data, 0, v48);
  rec.probe_all(k_data, 0, kNNInt128, 48, 0);
  rec.sync();
  rec.scan_sorted();

  rec.put(k_data, 255, v48);
  rec.probe_all(k_data, 255, 0, 48, 47);
  rec.sync();
  rec.scan_sorted();

  // Type-only change on non-state rows (kNativeTokenAge & kGlobalMetadata):
  // rows change tag, LtHash16 stays identical.
  rec.put(k_age, 9, v16);
  rec.put(k_tip, 255, v32);
  rec.sync();
  rec.scan_sorted();

  rec.reopen();
  rec.probe_all(k_data, 255, kBytes, 48, 16);
  rec.probe_all(k_age, 9, 0, 16, 8);
  rec.probe_all(k_tip, 255, 0, 32, 16);
  rec.scan_sorted();
  rec.finish();
}

// Scenario 2: empty values, exact 64 KiB boundary & +1 kTooBig, inline vs
// chunked contract code via hog_db's for_each_contract_code_item, and contract
// refcounts.
void
run_scenario_202(const std::filesystem::path &out_file)
{
  FixtureRecorder rec(202, "boundaries_and_contracts", out_file);

  // Empty values with tag 0 and tag kBytes.
  auto k_empty0 = make_prefixed_key(Prefix::kContractDataKey, 200, 64);
  auto k_empty2 = make_prefixed_key(Prefix::kContractDataKey, 201, 64);
  std::vector<std::byte> empty_val;
  rec.put(k_empty0, 0, empty_val);
  rec.put(k_empty2, kBytes, empty_val);
  rec.probe_all(k_empty0, 0, kBytes, 0, 1);
  rec.probe_all(k_empty2, kBytes, 0, 0, 1);

  // Exact item boundary: 33-byte key + 65,479-byte value == 65,536 (with 24B
  // header).
  constexpr size_t kExactValLen = kBigItemThreshold - sizeof(ItemHeader) - 33;
  static_assert(kExactValLen == 65479);
  auto k_bound = make_prefixed_key(Prefix::kContractCode, 202, 32);
  auto v_exact = make_pattern(2020, kExactValLen);
  auto v_over = make_pattern(2021, kExactValLen + 1);

  rec.put(k_bound, 255, v_exact);
  rec.probe_all(k_bound, 255, 0, kExactValLen, kExactValLen - 1);
  // 1 byte over must return too_big and leave existing row intact.
  rec.put(k_bound, 0, v_over);
  rec.probe_all(k_bound, 255, 0, kExactValLen, kExactValLen + 1);
  rec.sync();
  rec.scan_sorted();

  // Contract code via hog_db's exact for_each_contract_code_item:
  // 1) Inline contract (65,479 bytes -> kContractCodeInline = 0)
  // 2) Minimal chunked contract (65,480 bytes -> 2 chunks + chunked head)
  // 3) Multi-chunk contract (190,000 bytes -> 3 chunks + chunked head)
  auto make_hash = [](uint8_t fill) {
    SHA256Hash h{};
    for (size_t i = 0; i < h.size(); ++i) {
      h[i] = static_cast<uint8_t>(fill + i);
    }
    return h;
  };

  auto emit_contract = [&](const SHA256Hash &h, size_t len, uint64_t seed) {
    auto blob = make_pattern(seed, len);
    for_each_contract_code_item(h, blob,
                                [&](std::span<const std::byte> key,
                                    uint8_t type,
                                    std::span<const std::byte> val) {
                                  rec.put(key, type, val);
                                });
  };

  SHA256Hash h_inline = make_hash(0x10);
  SHA256Hash h_chunk2 = make_hash(0x40);
  SHA256Hash h_chunk3 = make_hash(0x70);

  emit_contract(h_inline, kExactValLen, 2100);
  emit_contract(h_chunk2, kExactValLen + 1, 2101);
  emit_contract(h_chunk3, 190000, 2102);

  // Contract refcounts (tag kContractRefcount = 6, 8-byte LE nonzero uint64).
  auto rc_key1 = make_contract_refcount_key(h_inline);
  auto rc_key2 = make_contract_refcount_key(h_chunk3);
  auto rc_val1 = contract_refcount_to_bytes(1);
  auto rc_val42 = contract_refcount_to_bytes(42);
  rec.put(rc_key1, kContractRefcount, rc_val1);
  rec.put(rc_key2, kContractRefcount, rc_val42);
  rec.probe_all(rc_key2, kContractRefcount, kNNInt128, 8, 4);
  rec.sync();
  rec.scan_sorted();

  // Drop refcount to 0 (remove row), reopen, and verify everything survived.
  rec.remove(rc_key1);
  rec.sync();
  rec.reopen();
  rec.probe_all(rc_key1, kContractRefcount, 0, 8, 0);
  rec.probe_all(rc_key2, kContractRefcount, 0, 8, 16);
  rec.scan_sorted();
  rec.finish();
}

// Scenario 3: deletes, delete+reinsert, empty blocks, reopen, historical
// open_at_lsn, rollback open_truncate, and online snapshot + rollback.
void
run_scenario_303(const std::filesystem::path &out_file)
{
  FixtureRecorder rec(303, "lifecycle_reopen_snapshot_rollback", out_file);

  auto k1 = make_prefixed_key(Prefix::kBalance, 301);
  auto k2 = make_prefixed_key(Prefix::kContractDataKey, 302, 64);
  auto k3 = make_prefixed_key(Prefix::kContractDataKey, 303, 64);
  auto k4 = make_prefixed_key(Prefix::kNativeTokenAge, 304);
  auto k_tip = make_bytes("<DBTIP");

  // LSN 1: initial block.
  rec.put(k1, kNNInt128, make_pattern(3101, 16));
  rec.put(k2, kBytes, make_pattern(3102, 64));
  rec.put(k3, kRetrocausalQueue, make_pattern(3103, 32));
  rec.put(k4, kNativeTokenAgeRow, make_pattern(3104, 16));
  rec.put(k_tip, 0, make_pattern(3105, 40));
  rec.sync(); // LSN 1
  rec.scan_sorted();

  // LSN 2: empty block.
  rec.sync(); // LSN 2
  rec.scan_sorted();

  // LSN 3: delete k1, delete missing, delete+reinsert k2 with new tag, shrink
  // k3.
  rec.remove(k1);
  rec.remove(make_prefixed_key(Prefix::kBalance, 9999));
  rec.remove(k2);
  rec.put(k2, kNNInt128, make_pattern(3302, 16));
  rec.put(k3, kBytes, make_pattern(3303, 8));
  rec.put(k_tip, 0, make_pattern(3305, 40));
  rec.sync(); // LSN 3
  rec.scan_sorted();

  // LSN 4: second empty block.
  rec.sync(); // LSN 4
  rec.reopen();
  rec.scan_sorted();

  // Historical reads at every LSN plus out-of-range future LSN.
  rec.open_at_lsn(1);
  rec.open_at_lsn(2);
  rec.open_at_lsn(3);
  rec.open_at_lsn(4);
  rec.open_at_lsn(99);

  // Intentional rollback to LSN 2 (must discard LSN 3 & 4).
  rec.open_truncate(2);
  rec.open_truncate(99); // out-of-range truncate fails without mutating DB
  rec.scan_sorted();

  // Commit divergent LSN 3' after rollback and reopen.
  rec.put(k1, 255, make_pattern(3901, 24));
  rec.remove(k3);
  rec.put(k_tip, 0, make_pattern(3905, 40));
  rec.sync(); // LSN 3'
  rec.reopen();
  rec.scan_sorted();
  rec.open_at_lsn(2);
  rec.open_at_lsn(3);

  // Online full snapshot at LSN 4', follow-up commit LSN 5', reopen,
  // historical, rollback to LSN 4' (snapshot boundary), and commit LSN 5''.
  rec.put(k2, kRetrocausalQueue, make_pattern(3402, 128));
  rec.put(k_tip, 0, make_pattern(3405, 40));
  rec.sync_and_snapshot(); // LSN 4'
  rec.put(k1, kNNInt128, make_pattern(3501, 16));
  rec.put(k3, kBytes, make_pattern(3503, 96));
  rec.sync(); // LSN 5'
  rec.reopen();
  rec.scan_sorted();
  rec.open_at_lsn(4);
  rec.open_at_lsn(5);

  rec.open_truncate(4);
  rec.put(k1, kBytes, make_pattern(3601, 12));
  rec.sync(); // LSN 5''
  rec.reopen();
  rec.scan_sorted();
  rec.finish();
}

// Scenario 4: seeded randomized differential workload across 10 blocks with
// snapshot, reopen, historical reads, and rollback.
void
run_scenario_404(const std::filesystem::path &out_file)
{
  FixtureRecorder rec(404, "seeded_differential", out_file);
  SplitMix64 rng(404);

  static constexpr std::array<Prefix, 10> kPrefixes = {
      Prefix::kBalance,         Prefix::kAddressAuthData,
      Prefix::kAddressMetadata, Prefix::kContractDataKey,
      Prefix::kContractCode,    Prefix::kContractRefcount,
      Prefix::kReplayCache,     Prefix::kRetrocausalQueueBlock,
      Prefix::kNativeTokenAge,  Prefix::kGlobalMetadata,
  };
  static constexpr std::array<uint8_t, 8> kTags = {0, 1, 2, 3, 4, 5, 6, 255};

  std::vector<std::vector<std::byte>> keys;
  keys.reserve(64);
  for (size_t i = 0; i < 64; ++i) {
    Prefix p = kPrefixes[i % kPrefixes.size()];
    size_t body_len = (p == Prefix::kGlobalMetadata) ? 8 : 32;
    keys.push_back(make_prefixed_key(p, 4000 + i, body_len));
  }

  for (int block = 1; block <= 10; ++block) {
    if (block == 3 || block == 7) {
      // Empty block.
      rec.sync();
    }
    else {
      for (int op = 0; op < 40; ++op) {
        uint64_t r = rng.next();
        const auto &key = keys[r % keys.size()];
        uint64_t action = (r >> 8) % 10;
        uint8_t tag = kTags[(r >> 16) % kTags.size()];
        if (action < 5) {
          size_t vlen =
              (action == 0) ? 0 : static_cast<size_t>(((r >> 24) % 512) + 1);
          rec.put(key, tag, make_pattern(rng.next(), vlen));
        }
        else if (action == 5) {
          // Type-only flip if key exists (or write fixed 16B pattern).
          rec.put(key, tag, make_pattern(404040 + (r % keys.size()), 16));
        }
        else if (action == 6) {
          rec.remove(key);
        }
        else if (action == 7) {
          rec.get(key);
          rec.get_type(key);
          rec.get_size(key);
        }
        else if (action == 8) {
          rec.get_if_type(key, tag);
        }
        else {
          size_t req_len = static_cast<size_t>((r >> 24) % 32);
          rec.get_if_type_exact(key, tag, req_len);
        }
      }
      if (block == 5) {
        rec.sync_and_snapshot();
      }
      else {
        rec.sync();
      }
    }

    if (block == 4 || block == 6 || block == 10) {
      rec.scan_sorted();
    }
    if (block == 6) {
      rec.reopen();
      rec.open_at_lsn(5);
      rec.open_at_lsn(6);
    }
  }

  // Roll back to snapshot boundary LSN 5, commit 2 new blocks, reopen, scan.
  rec.open_truncate(5);
  for (int i = 0; i < 16; ++i) {
    const auto &key = keys[rng.next() % keys.size()];
    uint8_t tag = kTags[rng.next() % kTags.size()];
    rec.put(key, tag, make_pattern(rng.next(), 24));
  }
  rec.sync(); // LSN 6'
  rec.sync(); // LSN 7' (empty)
  rec.reopen();
  rec.scan_sorted();
  rec.finish();
}

} // namespace
} // namespace hogd

int
main(int argc, char **argv)
{
  if (hogd::hogd_init(argc, argv, false, hogd::LogLevel::kWarn) != 0) {
    return 1;
  }
  if (argc != 2) {
    std::cerr << "Usage: " << argv[0] << " <output_dir>\n";
    return 2;
  }
  std::filesystem::path out_dir(argv[1]);
  std::filesystem::create_directories(out_dir);

  hogd::run_scenario_101(out_dir / "scenario_101_typed_and_errors.tsv");
  hogd::run_scenario_202(out_dir / "scenario_202_boundaries_and_contracts.tsv");
  hogd::run_scenario_303(out_dir /
                         "scenario_303_lifecycle_reopen_snapshot_rollback.tsv");
  hogd::run_scenario_404(out_dir / "scenario_404_seeded_differential.tsv");

  std::cout << "Generated 4 Phase 2A reference fixtures in " << out_dir << "\n";
  return 0;
}
