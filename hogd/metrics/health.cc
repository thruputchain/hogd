#include "hogd/metrics/health.h"

#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>

#include "hogd/base/json.h"
#include "hogd/base/log.h"
#include "hogd/base/os.h"
#include "hogd/base/string.h"
#include "hogd/version.h"
#include "hogd/xdr/protocol_token.h"
#include "operator.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/corosync.h"
#include "x23/progname.h"

namespace hogd {
OperatorReadiness
operator_readiness(Health::Status status)
{
  switch (status) {
  case Health::Status::kStarting:
    return OperatorReadiness::OPERATOR_STARTING;
  case Health::Status::kOk:
    return OperatorReadiness::OPERATOR_READY;
  case Health::Status::kError:
    return OperatorReadiness::OPERATOR_NOT_READY;
  }
  __builtin_unreachable();
}

std::string_view
readiness_name(OperatorReadiness readiness)
{
  switch (readiness) {
  case OperatorReadiness::OPERATOR_STARTING:
    return "starting";
  case OperatorReadiness::OPERATOR_READY:
    return "ready";
  case OperatorReadiness::OPERATOR_NOT_READY:
    return "not_ready";
  }
  __builtin_unreachable();
}

Health &
Health::instance()
{
  static Health health;
  return health;
}

Health::Health()
  : process_name_(read_process_name()), pid_(getpid()),
    executable_path_(x23::getprogpath())
{
  // Checked once here so that operator_status() always fits the wire.
  CHECK_LE(process_name_.size(), OperatorText::kMaxSize);
  CHECK_LE(std::strlen(version::kHogdVersion), OperatorText::kMaxSize);
  CHECK_LE(std::strlen(version::kHogdGitHash), OperatorText::kMaxSize);
  static_assert(version::kHogdProtocolLen <= OperatorShortText::kMaxSize);
}

x23::Async<std::string>
Health::dump_to_string()
{
  x23::CoroGuard g;
  co_await g(lock_);

  update_timestamp();
  const OperatorStatus status = status_locked();

  std::string buffer;
  json::Writer(buffer).object([&](json::Writer &w) {
    w.field("schema", "thruput-health-v1");
    w.field("process_name", process_name_);
    w.field("pid", pid_);
    w.field("executable_path", executable_path_);
    w.field("last_updated_timestamp", last_updated_timestamp_.format());
    w.field("status", std::format("{}", status_));
    w.field("current_block_height",
            static_cast<std::int64_t>(current_block_height_));
    w.field("role", status.role);
    w.object_field("build", [&](json::Writer &b) {
      b.field("version", status.build_version);
      b.field("commit", status.build_commit);
    });
    w.field("protocol_token", status.protocol_token);
    if (status.network_hash) {
      w.field("network_hash",
              encode_hex(std::as_bytes(std::span(*status.network_hash))));
    }
    w.field("readiness", readiness_name(status.readiness));
    w.field("readiness_detail", status.readiness_detail);
    w.array_field("positions", [&](json::Writer &a) {
      for (const OperatorPosition &position : status.positions) {
        a.object([&](json::Writer &p) {
          p.field("name", position.name);
          p.field("height", position.height);
        });
      }
    });
  });

  co_return buffer;
}

x23::Async<OperatorStatus>
Health::operator_status()
{
  x23::CoroGuard g;
  co_await g(lock_);
  co_return status_locked();
}

OperatorStatus
Health::status_locked() const
{
  CHECK(lock_.busy());
  OperatorStatus reply;
  reply.role = role_.c_str();
  reply.process_name = process_name_.c_str();
  reply.build_version = version::kHogdVersion;
  reply.build_commit = version::kHogdGitHash;
  const std::string_view token = protocol_text(version::kHogdProtocol());
  reply.protocol_token = OperatorShortText(token.data(), token.size());
  if (network_hash_) {
    reply.network_hash.emplace(*network_hash_);
  }
  reply.readiness = operator_readiness(status_);
  reply.readiness_detail = status_detail_.c_str();
  if (!main_position_.empty() && current_block_height_ >= 0) {
    reply.positions.push_back(OperatorPosition{
        .name = main_position_.c_str(),
        .height = static_cast<std::int64_t>(current_block_height_),
        .block_hash = {},
    });
  }
  return reply;
}

x23::Async<Health::Status>
Health::status()
{
  x23::CoroGuard g;
  co_await g(lock_);
  co_return status_;
}

x23::Async<void>
Health::set_role(std::string role, std::string main_position,
                 std::optional<NetworkHash> network_hash)
{
  CHECK_LE(role.size(), OperatorShortText::kMaxSize);
  CHECK_LE(main_position.size(), OperatorText::kMaxSize);

  x23::CoroGuard g;
  co_await g(lock_);

  role_ = std::move(role);
  network_hash_ = network_hash;
  main_position_ = std::move(main_position);

  co_await g.reset_and_return();
}

x23::Async<void>
Health::set_status(Status status, std::string detail)
{
  CHECK_LE(detail.size(), OperatorDetail::kMaxSize);

  x23::CoroGuard g;
  co_await g(lock_);

  status_ = status;
  status_detail_ = std::move(detail);

  co_await g.reset_and_return();
}

x23::Async<void>
Health::set_current_block_height(BlockHeight current_block_height)
{
  x23::CoroGuard g;
  co_await g(lock_);

  current_block_height_ = current_block_height;

  co_await g.reset_and_return();
}

} // namespace hogd
