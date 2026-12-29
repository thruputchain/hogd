#pragma once

#include <array>

#include "hogd/metrics/shared.h"

namespace hogd {

inline Metrics::Counter successful_proposed_tx_count_metric;
inline Metrics::Counter failed_proposed_tx_count_metric;
inline Metrics::Counter successful_validation_tx_count_metric;
inline Metrics::Counter failed_validation_tx_count_metric;
inline Metrics::Counter gas_consumed_metric;

inline Metrics::Counter refused_view_count_metric;

// What snapshot caches load. A key or contract counts once per cache that
// loads it, however many transactions then read it.
inline Metrics::Counter snapshot_cache_item_load_count_metric;
inline Metrics::Counter snapshot_cache_item_load_bytes_metric;
inline Metrics::Counter snapshot_cache_contract_load_count_metric;
inline Metrics::Counter snapshot_cache_contract_load_bytes_metric;
// Snapshot caches built because no recycled one was free when a block opened.
inline Metrics::Counter snapshot_cache_created_count_metric;
// One observation per block the executor collects.
inline Metrics::Histogram snapshot_cache_reset_seconds_metric;

// Upper bounds, in seconds, for resetting one block's cache: 10 us to 1 s.
inline constexpr std::array<double, 16> kSnapshotCacheResetBounds = {
    0.00001, 0.000025, 0.00005, 0.0001, 0.00025, 0.0005, 0.001, 0.0025,
    0.005,   0.01,     0.025,   0.05,   0.1,     0.25,   0.5,   1};

inline void
init_hog_exec_metrics()
{
  Metrics &metrics = Metrics::instance();
  constexpr Metrics::ComponentName kComponent =
      Metrics::ComponentName::kExecutor;
  successful_proposed_tx_count_metric =
      metrics.per_thread_counter(kComponent, "successful_proposed_tx_count",
                                 "");
  failed_proposed_tx_count_metric =
      metrics.per_thread_counter(kComponent, "failed_proposed_tx_count", "");
  successful_validation_tx_count_metric = metrics.per_thread_counter(
      kComponent, "successful_validation_tx_count",
      "Transactions that passed validation-path execution. The proposed-tx "
      "counters move only for the proposer.");
  failed_validation_tx_count_metric = metrics.per_thread_counter(
      kComponent, "failed_validation_tx_count",
      "Transactions that failed validation-path execution.");
  gas_consumed_metric =
      metrics.per_thread_counter(kComponent, "gas_consumed", "");
  refused_view_count_metric = metrics.per_thread_counter(
      kComponent, "refused_view_count",
      "Views and view batches refused because the view gateway was full.");
  snapshot_cache_item_load_count_metric = metrics.per_thread_counter(
      kComponent, "snapshot_cache_item_load_count",
      "Storage keys loaded into a block's or view's snapshot cache. A key "
      "counts once per cache however many transactions read it, and a key "
      "the snapshot holds nothing under counts too.");
  snapshot_cache_item_load_bytes_metric = metrics.per_thread_counter(
      kComponent, "snapshot_cache_item_load_bytes",
      "XDR bytes of the storage items loaded into snapshot caches. Excludes "
      "the cache's own per-key overhead and the retrocausal queue blocks and "
      "entries an item loads later.");
  snapshot_cache_contract_load_count_metric = metrics.per_thread_counter(
      kComponent, "snapshot_cache_contract_load_count",
      "Contracts loaded and prepared into a snapshot cache.");
  snapshot_cache_contract_load_bytes_metric = metrics.per_thread_counter(
      kComponent, "snapshot_cache_contract_load_bytes",
      "XDR bytes of the contracts loaded into snapshot caches. Excludes the "
      "prepared image built from each.");
  snapshot_cache_created_count_metric = metrics.per_thread_counter(
      kComponent, "snapshot_cache_created_count",
      "Snapshot caches built for a block because no recycled one was free. "
      "Flat while collected blocks return their caches as fast as new blocks "
      "open.");
  snapshot_cache_reset_seconds_metric = metrics.histogram(
      kComponent, "snapshot_cache_reset_seconds",
      "Seconds to free everything one block loaded into its snapshot cache "
      "and shelve the cache for reuse.",
      {kSnapshotCacheResetBounds.begin(), kSnapshotCacheResetBounds.end()});
  register_resident_bytes(kComponent);
  metrics.mark_done_with_init(kComponent);
}

inline bool
hog_exec_metrics_initialized()
{
  return Metrics::instance().done_with_init(Metrics::ComponentName::kExecutor);
}

} // namespace hogd
