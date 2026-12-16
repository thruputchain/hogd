// ramdb_crosscheck.cc - drives the C++ ramdb for comparison with the Haskell
// port in hogdb-hs/ramdb.
//
// It takes the same commands and prints the same output as the Haskell
// `ramdb-tool` (hogdb-hs/ramdb/app/Main.hs), so that run.sh can point both at
// the same directories and compare what they report. See README.md.

#include <cstdint>
#include <cstdlib>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "hogd/base/log.h"
#include "hogd/base/string.h"
#include "hogd/init.h"
#include "hogd/ramdb/constants.h"
#include "hogd/ramdb/db.h"
#include "hogd/ramdb/db_status.h"

namespace {

using hogd::Database;
using hogd::DBCode;
using hogd::DBError;
using hogd::DBStatus;

constexpr size_t kHeapSize = 1024UL * 1024 * 1024;

// The size a log file reaches before the next commit starts a new one. Set
// RAMDB_TOOL_LOG_FILE_THRESHOLD to exercise databases with many log files.
size_t
log_file_threshold()
{
  const char *env = std::getenv("RAMDB_TOOL_LOG_FILE_THRESHOLD");
  return env != nullptr ? std::stoull(env) : hogd::kDiskLogFileThreshold;
}

DBStatus<std::unique_ptr<Database>>
open_latest(const std::string &dir)
{
  return Database::open(dir, kHeapSize, 0, log_file_threshold());
}

// The constructor names of the Haskell DBCode type.
std::string_view
code_name(DBCode code)
{
  switch (code) {
  case DBCode::kNotFound:
    return "NotFound";
  case DBCode::kExists:
    return "Exists";
  case DBCode::kTypeMismatch:
    return "TypeMismatch";
  case DBCode::kTooBig:
    return "TooBig";
  case DBCode::kNoMemory:
    return "NoMemory";
  case DBCode::kInternal:
    return "Internal";
  case DBCode::kIO:
    return "IO";
  case DBCode::kCorruption:
    return "Corruption";
  case DBCode::kBusy:
    return "Busy";
  }
  return "Unknown";
}

[[noreturn]] void
fail(std::string_view what, DBError err)
{
  std::println("error {}", code_name(err.code()));
  std::println(stderr, "{} failed: {}", what, err);
  std::exit(1);
}

std::span<const std::byte>
bytes(const std::string &s)
{
  return std::as_bytes(std::span(s));
}

// xorshift64*, as in the Haskell tool.
uint64_t
next(uint64_t &x)
{
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  return x * 0x2545F4914F6CDD1DULL;
}

std::string
make_key(uint64_t key_id)
{
  return "key-" + std::to_string(key_id) + std::string(key_id % 7, 'x');
}

std::string
make_value(uint64_t key_id, uint64_t salt, size_t len)
{
  std::string v(len, '\0');
  for (size_t j = 0; j < len; ++j)
    v[j] = static_cast<char>((key_id + salt + j) & 0xff);
  return v;
}

// The deterministic workload both helpers run: `rounds` commits of `count`
// changes each, with optional snapshots.
//
// Snapshot mode 0 takes none; 1 takes a full snapshot at the middle round; 2
// also takes an incremental one, from the end of the first, at the last.
int
write(const std::string &dir, uint64_t seed, uint64_t count, uint64_t rounds,
      int snapshot_mode)
{
  DBStatus<uint64_t> checked = Database::check(dir, kHeapSize);
  if (!checked)
    fail("check", checked.error());
  uint64_t lsn = *checked;

  DBStatus<std::unique_ptr<Database>> opened = open_latest(dir);
  if (!opened)
    fail("open", opened.error());
  std::unique_ptr<Database> db = std::move(*opened);

  uint64_t rng = seed == 0 ? 0x9E3779B97F4A7C15ULL : seed;
  std::optional<uint64_t> first_snapshot_end;

  auto snapshot = [&](uint64_t begin) {
    auto snap = db->sync_and_snapshot(begin);
    if (!snap)
      fail("snapshot", snap.error());
    DBStatus<void> done = snap->second.get();
    if (!done)
      fail("snapshot", done.error());
    return snap->first;
  };

  for (uint64_t round = 0; round < rounds; ++round) {
    for (uint64_t i = 0; i < count; ++i) {
      uint64_t r = next(rng);
      uint64_t key_id = r % (count * 2);
      std::string key = make_key(key_id);
      if ((r >> 32) % 10 == 0) {
        if (DBStatus<void> ret = db->remove(bytes(key)); !ret)
          fail("remove", ret.error());
        continue;
      }
      size_t len = r % 97 == 0 ? 40000 : (r >> 40) % 300;
      auto type = static_cast<uint8_t>((r >> 20) & 0xff);
      std::string value = make_value(key_id, round, len);
      if (DBStatus<void> ret = db->put(bytes(key), type, bytes(value)); !ret)
        fail("put", ret.error());
    }

    const bool middle = round == rounds / 2;
    const bool final = round == rounds - 1;
    if (snapshot_mode >= 1 && middle) {
      lsn = snapshot(0);
      first_snapshot_end = lsn;
    }
    else if (snapshot_mode == 2 && final && first_snapshot_end) {
      lsn = snapshot(*first_snapshot_end);
    }
    else {
      DBStatus<uint64_t> ret = db->sync();
      if (!ret)
        fail("sync", ret.error());
      lsn = *ret;
    }
  }

  db.reset();
  std::println("lsn {}", lsn);
  return 0;
}

int
dump(DBStatus<std::unique_ptr<Database>> opened, uint64_t lsn)
{
  if (!opened)
    fail("open", opened.error());
  std::unique_ptr<Database> db = std::move(*opened);

  std::map<std::string, std::pair<int, std::string>> items;
  db->get_each([&items](std::span<const std::byte> key, uint8_t type,
                        std::span<const std::byte> value) {
    items.emplace(std::string(reinterpret_cast<const char *>(key.data()),
                              key.size()),
                  std::make_pair(static_cast<int>(type),
                                 hogd::encode_hex(value)));
  });
  db.reset();

  std::println("lsn {}", lsn);
  std::println("items {}", items.size());
  for (const auto &[key, item] : items) {
    std::println("{} {} {}", hogd::encode_hex(bytes(key)), item.first,
                 item.second);
  }
  return 0;
}

[[noreturn]] void
usage()
{
  std::println(stderr,
               "usage: ramdb_crosscheck check DIR | dump DIR [LSN] | "
               "truncate DIR LSN | write DIR SEED COUNT ROUNDS SNAPSHOT_MODE");
  std::exit(2);
}

} // namespace

int
main(int argc, char *argv[])
{
  if (int ret = hogd::hogd_init(argc, argv, false, hogd::LogLevel::kWarn); ret)
    return ret;
  if (argc < 3)
    usage();

  const std::string_view cmd = argv[1];
  const std::string dir = argv[2];

  if (cmd == "check" && argc == 3) {
    DBStatus<uint64_t> lsn = Database::check(dir, kHeapSize);
    if (!lsn)
      fail("check", lsn.error());
    std::println("lsn {}", *lsn);
    return 0;
  }
  if (cmd == "dump" && argc == 3) {
    // check() does not modify the directory, so it can report the LSN that
    // open() is about to recover.
    DBStatus<uint64_t> lsn = Database::check(dir, kHeapSize);
    if (!lsn)
      fail("open", lsn.error());
    return dump(open_latest(dir), *lsn);
  }
  if (cmd == "dump" && argc == 4) {
    uint64_t lsn = std::stoull(argv[3]);
    return dump(Database::open_lsn(dir, lsn, kHeapSize, 0,
                                   log_file_threshold()),
                lsn);
  }
  if (cmd == "truncate" && argc == 4) {
    uint64_t lsn = std::stoull(argv[3]);
    return dump(Database::open_truncate(dir, lsn, kHeapSize, 0,
                                        log_file_threshold()),
                lsn);
  }
  if (cmd == "write" && argc == 7) {
    uint64_t count = std::stoull(argv[4]);
    int mode = std::stoi(argv[6]);
    if (count == 0 || mode < 0 || mode > 2)
      usage();
    return write(dir, std::stoull(argv[3]), count, std::stoull(argv[5]), mode);
  }
  usage();
}
