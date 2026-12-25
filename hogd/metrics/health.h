#pragma once

#include <chrono>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include "hogd/base/coropoll.h"
#include "hogd/base/log.h"
#include "hogd/base/os.h"
#include "hogd/base/time.h"
#include "hogd/base/types.h"
#include "operator.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/corosync.h"
#include "x23/progname.h"

namespace hogd {

// The process's operator status: role, build, readiness, and its main
// position. The HTTP /health JSON (protocol/schemas/health-v1.json) and the
// operator program (protocol/operator.x) both render this one state, so they
// cannot disagree.
//
// Example:
// Health::instance().set_role("indexer", "indexed")();
// Health::instance().set_status(Health::Status::kOk)();
// Health::instance().set_current_block_height(11)();
class Health {
public:
  enum class Status {
    kStarting,
    kOk,
    kError, // was ready and is not
  };

  // Returns the [Health] singleton instance.
  static Health &instance();

  x23::Async<std::string> dump_to_string();
  x23::Async<OperatorStatus> operator_status();
  x23::Async<Status> status();

  // Names what this process does and, when it has one, the position that
  // current_block_height reports. Call once at startup.
  x23::Async<void> set_role(std::string role, std::string main_position = {},
                            std::optional<NetworkHash> network_hash = {});
  // [detail] says why the process is not ready; it is cleared on every call.
  x23::Async<void> set_status(Status status, std::string detail = {});
  x23::Async<void> set_current_block_height(BlockHeight current_block_height);

  // Disable copy and move.
  Health(const Health &) = delete;
  Health &operator=(const Health &) = delete;
  Health(Health &&) = delete;
  Health &operator=(Health &&) = delete;

private:
  struct Timestamp {
    std::chrono::system_clock::time_point timestamp =
        std::chrono::system_clock::now();

    std::string format() const { return UtcTime(timestamp).iso8601(); }
  };

  // [Health] should only be used via the singleton instance.
  Health();

  // The operator status; /health renders this same value. Caller holds lock_.
  OperatorStatus status_locked() const;

  void update_timestamp()
  {
    CHECK(lock_.busy());
    last_updated_timestamp_.timestamp = std::chrono::system_clock::now();
  }

  mutable x23::CoroLock lock_;

  std::string process_name_;
  pid_t pid_;
  std::string executable_path_;
  std::string role_;
  std::string main_position_;
  std::optional<NetworkHash> network_hash_;
  Status status_ = Status::kStarting;
  std::string status_detail_;
  Timestamp last_updated_timestamp_;
  BlockHeight current_block_height_ = -1;
};

// The operator program's readiness for [status].
OperatorReadiness operator_readiness(Health::Status status);
// The readiness name that /health and /readyz show.
std::string_view readiness_name(OperatorReadiness readiness);

} // namespace hogd

template<>
struct std::formatter<hogd::Health::Status> : std::formatter<const char *> {
  template<typename FormatContext>
  auto format(hogd::Health::Status status, FormatContext &ctx) const
  {
    switch (status) {
    case hogd::Health::Status::kStarting:
      return std::formatter<const char *>::format("starting", ctx);
    case hogd::Health::Status::kOk:
      return std::formatter<const char *>::format("ok", ctx);
    case hogd::Health::Status::kError:
      return std::formatter<const char *>::format("error", ctx);
    }
    __builtin_unreachable();
  }
};
