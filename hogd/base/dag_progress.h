#pragma once

#include <chrono>
#include <cstddef>
#include <format>
#include <string>

#include "x23/dag.h"

namespace hogd {

// One line on where a running x23::Dag has got to, for stall reports: the
// nodes that are running and how long each has run, then how many nodes are
// done and how many have not started. A node that has not started is waiting
// on a running one, so the running nodes are where a stalled DAG is stuck.
// Dag::stats() takes the DAG's own lock, so this is safe to call from another
// thread while the DAG runs.
inline std::string
describe_dag_progress(const x23::Dag &dag)
{
  constexpr size_t kMaxListed = 8;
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
    if (running_count++ < kMaxListed) {
      if (!running.empty()) {
        running += ", ";
      }
      running += std::format(
          "'{}' for {:.1f}s", node.name,
          std::chrono::duration<double>(now - node.started_at).count());
    }
  }
  if (running_count > kMaxListed) {
    running += std::format(" and {} more", running_count - kMaxListed);
  }
  return std::format("running {}; {} done, {} not started",
                     running.empty() ? "nothing" : running, done, not_started);
}

} // namespace hogd
