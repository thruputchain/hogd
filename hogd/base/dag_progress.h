#pragma once

#include <chrono>
#include <cstddef>
#include <format>
#include <string>

#include "x23/dag.h"

namespace hogd {

// Where a running x23::Dag has got to, for stall reports: the running nodes
// (at most [max_listed]) and how long each has run. Safe from any thread.
inline std::string
describe_dag_progress(const x23::Dag &dag, size_t max_listed = 8)
{
  const auto now = std::chrono::steady_clock::now();
  std::string running;
  size_t running_count = 0;
  size_t done = 0;
  size_t not_started = 0;
  for (const x23::DagNodeStats &node : dag.stats()) {
    if (node.finished) {
      done++;
      continue;
    }
    if (!node.started) {
      not_started++;
      continue;
    }
    if (running_count++ < max_listed) {
      if (!running.empty()) {
        running += ", ";
      }
      running += std::format(
          "'{}' for {:.1f}s", node.name,
          std::chrono::duration<double>(now - node.started_at).count());
    }
  }
  if (running_count > max_listed) {
    running += std::format(" and {} more", running_count - max_listed);
  }
  return std::format("running {}; {} done, {} not started",
                     running.empty() ? "nothing" : running, done, not_started);
}

} // namespace hogd
