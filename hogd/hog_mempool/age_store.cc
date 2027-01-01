#include "hogd/hog_mempool/age_store.h"

#include <fcntl.h>
#include <sys/file.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <expected>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "consensus.hh"
#include "db_sched.hh"
#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/base/xdr_util.h"
#include "hogd/crypto/crypto.h"
#include "hogd/ramdb/db.h"
#include "hogd/ramdb/db_status.h"
#include "types.hh"
#include "x23/serialize.h"

namespace hogd {

namespace {
// All account keys are exactly 32 bytes. The marker has a separate key
// length and a schema version so it cannot be mistaken for an account.
constexpr std::array<std::byte, 1> kTipKey{std::byte{'T'}};
constexpr uint8_t kTipV1 = 1;
constexpr uint8_t kAgeV1 = 2;
} // namespace

SchedulerAgeStore::SchedulerAgeStore(File lock, std::unique_ptr<Database> db)
  : lock_(std::move(lock)), db_(std::move(db))
{}

SchedulerAgeStore::~SchedulerAgeStore() = default;

std::expected<std::unique_ptr<SchedulerAgeStore>, std::string>
SchedulerAgeStore::open(const AgeStoreConfig &config, const ConsensusValue &tip)
{
  auto dir = Directory::open(config.path);
  if (!dir) {
    return std::unexpected(
        std::format("cannot create scheduler age directory '{}': {}",
                    config.path, dir.error()));
  }
  auto lock = File::open(config.path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (!lock || ::flock(lock->get_fd(), LOCK_EX | LOCK_NB) != 0) {
    return std::unexpected(
        std::format("cannot lock scheduler age directory '{}'", config.path));
  }

  // Use a dedicated subdirectory even if the caller passes a node data dir.
  auto db = Database::open(config.path + "/ages-v1",
                           Database::estimate_heap_size(config.capacity_bytes));
  if (!db) {
    return std::unexpected(
        std::format("cannot open scheduler age RAMDB '{}': {}", config.path,
                    db.error()));
  }
  auto store = std::unique_ptr<SchedulerAgeStore>(
      new SchedulerAgeStore(std::move(*lock), std::move(*db)));
  ConsensusValueHash saved{};
  auto marker =
      store->db_->get_if_type(kTipKey, kTipV1,
                              std::as_writable_bytes(std::span(saved)));
  if (!marker && marker.error() != DBCode::kNotFound) {
    return std::unexpected(
        std::format("invalid scheduler age checkpoint: {}", marker.error()));
  }
  if (marker && tip.proposal_header.block_height >= 0 && saved == sha256(tip)) {
    store->recovered_tip_ = true;
    return store;
  }

  // HogDB and the local WAL commit separately. After an interrupted commit
  // or a rollback, old recipients may be absent from the recovered chain.
  // Drop those keys too. No sync occurs until the entire scan succeeds.
  std::vector<ContractAddress> stale;
  bool invalid = false;
  store->db_->get_each([&](std::span<const std::byte> key, uint8_t type,
                           std::span<const std::byte> /*value*/) noexcept {
    if (std::ranges::equal(key, kTipKey)) {
      return;
    }
    if (!marker || type != kAgeV1 || key.size() != ContractAddress{}.size()) {
      invalid = true;
      return;
    }
    auto &address = stale.emplace_back();
    std::ranges::copy(key, std::as_writable_bytes(std::span(address)).begin());
  });
  if (invalid) {
    return std::unexpected("invalid scheduler age RAMDB contents");
  }
  if (marker) {
    warn("scheduler age checkpoint differs from HogDB, rebuilding at height {}",
         tip.proposal_header.block_height);
  }
  for (const auto &address : stale) {
    if (auto result = store->db_->remove(std::as_bytes(std::span(address)));
        !result) {
      return std::unexpected(
          std::format("cannot clear stale age row: {}", result.error()));
    }
  }
  return store;
}

std::optional<NativeTokenAge>
SchedulerAgeStore::read(const ContractAddress &account) const
{
  auto raw = db_->get_if_type(std::as_bytes(std::span(account)), kAgeV1);
  if (!raw) {
    if (raw.error() == DBCode::kNotFound) {
      return std::nullopt;
    }
    panic("scheduler age read failed: {}", raw.error());
  }
  NativeTokenAge age{};
  if (!x23::try_deserialize(&age, x23::BufViewEnd(*raw)) ||
      age.address != account) {
    panic("invalid scheduler age record");
  }
  uint128_t total = 0;
  for (size_t i = 0; i < kNativeTokenAgeNumGroups; ++i) {
    const uint128_t amount = from_xdr(age.num_native_tokens[i]);
    if (age.average_ages[i] < 0 ||
        amount > std::numeric_limits<uint128_t>::max() - total) {
      panic("invalid scheduler age group");
    }
    total += amount;
  }
  return age;
}

void
SchedulerAgeStore::stage(const NativeTokenAge &age)
{
  auto encoded = x23::serialize(age);
  if (auto result = db_->put(std::as_bytes(std::span(age.address)), kAgeV1,
                             std::as_bytes(std::span(encoded)));
      !result) {
    panic("scheduler age write failed: {}", result.error());
  }
}

void
SchedulerAgeStore::checkpoint(const ConsensusValue &tip,
                              std::span<const NativeTokenAge> rows)
{
  if (!rows.empty()) {
    WorkerPool::get_default_pool().for_each_parallel(
        rows, [this](const NativeTokenAge &row) { stage(row); });
  }
  const auto hash = sha256(tip);
  if (auto result = db_->put(kTipKey, kTipV1, std::as_bytes(std::span(hash)));
      !result) {
    panic("scheduler age marker write failed: {}", result.error());
  }
  if (db_->snapshot_recommended()) {
    if (auto result = db_->sync_and_snapshot(0); !result) {
      panic("scheduler age snapshot failed: {}", result.error());
    }
  }
  else if (auto result = db_->sync(); !result) {
    panic("scheduler age sync failed: {}", result.error());
  }
}

} // namespace hogd
