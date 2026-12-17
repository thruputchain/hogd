#pragma once

#include <condition_variable>
#include <mutex>
#include <stop_token>
#include <thread>

#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/shared.h"
#include "hogd/metrics/metrics.h"
#include "rpc_types.hh"

namespace hogd {

class HogexecMetrics {
public:
  static void launch_log_worker();
  static void stop_log_worker();

  static void mark_tx_failed(InvokeResult const &result,
                             BlockExecutionMode mode)
  {
    switch (mode) {
    case BlockExecutionMode::kBlockExecutionModeProposal:
      mark_failed_proposed_tx();
      break;
    case BlockExecutionMode::kBlockExecutionModeValidation:
      mark_failed_validation_tx();
      break;
    case BlockExecutionMode::kBlockExecutionModeViewing:
      error("mark_tx_failed: received "
            "BlockExecutionMode::kBlockExecutionModeViewing");
      break;
    }
    mark_gas_consumed(result.gas_consumed_);
  }

  static void mark_tx_success(InvokeResult const &result,
                              BlockExecutionMode mode)
  {
    switch (mode) {
    case BlockExecutionMode::kBlockExecutionModeProposal:
      mark_successful_proposed_tx();
      break;
    case BlockExecutionMode::kBlockExecutionModeValidation:
      mark_successful_validation_tx();
      break;
    case BlockExecutionMode::kBlockExecutionModeViewing:
      error("mark_tx_success: received "
            "BlockExecutionMode::kBlockExecutionModeViewing");
      break;
    }
    mark_gas_consumed(result.gas_consumed_);
  }

  static void mark_successful_proposed_tx()
  {
    successful_proposed_tx_count_metric.increment();
  }
  static void mark_failed_proposed_tx()
  {
    failed_proposed_tx_count_metric.increment();
  }

  static void mark_successful_validation_tx()
  {
    successful_validation_tx_count_metric.increment();
  }
  static void mark_failed_validation_tx()
  {
    failed_validation_tx_count_metric.increment();
  }

  static void mark_gas_consumed(uint64_t gas)
  {
    gas_consumed_metric.increment(gas);
  }

  // A snapshot cache filled an entry for a storage key, with [item_bytes] of
  // XDR (0 for a key the snapshot holds nothing under).
  static void mark_snapshot_cache_item_load(uint64_t item_bytes)
  {
    snapshot_cache_item_load_count_metric.increment();
    snapshot_cache_item_load_bytes_metric.increment(item_bytes);
  }

  // A snapshot cache loaded and prepared a contract of [contract_bytes] XDR.
  static void mark_snapshot_cache_contract_load(uint64_t contract_bytes)
  {
    snapshot_cache_contract_load_count_metric.increment();
    snapshot_cache_contract_load_bytes_metric.increment(contract_bytes);
  }

  ~HogexecMetrics() { stop_background_worker(); }

private:
  static HogexecMetrics &get_instance();

  struct MetricsSnapshot {
    uint64_t successful_proposed_tx_count = 0;
    uint64_t failed_proposed_tx_count = 0;
    uint64_t gas_consumed = 0;
    int64_t time_ns = 0;

    MetricsSnapshot operator-(const MetricsSnapshot &other) const
    {
      return {.successful_proposed_tx_count =
                  successful_proposed_tx_count -
                  other.successful_proposed_tx_count,
              .failed_proposed_tx_count =
                  failed_proposed_tx_count - other.failed_proposed_tx_count,
              .gas_consumed = gas_consumed - other.gas_consumed,
              .time_ns = time_ns - other.time_ns};
    }
  };

  static MetricsSnapshot get_stats();
  void background_worker(std::stop_token &stoken);
  void stop_background_worker();

  std::jthread background_worker_;
  std::condition_variable_any cv_;
  std::mutex cv_mutex_;
  std::mutex background_worker_mutex_;
};

} // namespace hogd
