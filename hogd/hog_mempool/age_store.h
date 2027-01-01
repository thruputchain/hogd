#pragma once

#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "consensus.hh"
#include "db_sched.hh"
#include "hogd/base/io.h"
#include "types.hh"

namespace hogd {

class Database;

struct AgeStoreConfig {
  std::string path;
  size_t capacity_bytes = 1ULL << 30;
  bool sync_every_block = false;
};

// One writer per scheduler directory. Stage live ages during commit and sync
// the block identity in the same RAMDB write pass as the final account rows.
class SchedulerAgeStore {
public:
  static std::expected<std::unique_ptr<SchedulerAgeStore>, std::string>
  open(const AgeStoreConfig &config, const ConsensusValue &tip);
  ~SchedulerAgeStore();

  bool recovered_tip() const { return recovered_tip_; }
  std::optional<NativeTokenAge> read(const ContractAddress &account) const;
  void stage(const NativeTokenAge &age);
  // Rows must have distinct keys. All puts finish before RAMDB sync.
  void checkpoint(const ConsensusValue &tip,
                  std::span<const NativeTokenAge> rows = {});

private:
  SchedulerAgeStore(File lock, std::unique_ptr<Database> db);
  // Keep the directory locked through RAMDB shutdown.
  File lock_;
  std::unique_ptr<Database> db_;
  bool recovered_tip_ = false;
};

} // namespace hogd
