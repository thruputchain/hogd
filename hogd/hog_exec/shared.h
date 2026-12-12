#pragma once

#include <array>
#include <cstdint>

#include "hogd/metrics/shared.h"

namespace hogd {

inline Metrics::Counter successful_proposed_tx_count_metric;
inline Metrics::Counter failed_proposed_tx_count_metric;
inline Metrics::Counter successful_validation_tx_count_metric;
inline Metrics::Counter failed_validation_tx_count_metric;
inline Metrics::Counter gas_consumed_metric;

// One observation per block the executor collects, recorded as its snapshot
// cache is reset. Each histogram's _sum is the running total across blocks.
inline Metrics::Histogram snapshot_cache_block_items_metric;
inline Metrics::Histogram snapshot_cache_block_item_bytes_metric;
inline Metrics::Histogram snapshot_cache_block_contracts_metric;
inline Metrics::Histogram snapshot_cache_block_contract_bytes_metric;
inline Metrics::Histogram snapshot_cache_reset_seconds_metric;
// Snapshot caches built because no recycled one was free when a block opened.
inline Metrics::Counter snapshot_cache_created_count_metric;

// Upper bounds for entries a block loads: powers of four, 1 to 16M.
inline constexpr std::array<double, 13> kSnapshotCacheCountBounds = {
    1,      4,      16,      64,        256,       1024,      4096,
    16'384, 65'536, 262'144, 1'048'576, 4'194'304, 16'777'216};

// Upper bounds for bytes a block loads: powers of four, 1 KiB to 64 GiB.
inline constexpr std::array<double, 14> kSnapshotCacheByteBounds = {
    0x1p10, 0x1p12, 0x1p14, 0x1p16, 0x1p18, 0x1p20, 0x1p22,
    0x1p24, 0x1p26, 0x1p28, 0x1p30, 0x1p32, 0x1p34, 0x1p36};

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
  snapshot_cache_block_items_metric = metrics.histogram(
      kComponent, "snapshot_cache_block_items",
      "Storage keys one block loaded into its snapshot cache: each key counts "
      "once however many transactions read it, and a key the snapshot holds "
      "nothing under counts too.",
      {kSnapshotCacheCountBounds.begin(), kSnapshotCacheCountBounds.end()});
  snapshot_cache_block_item_bytes_metric = metrics.histogram(
      kComponent, "snapshot_cache_block_item_bytes",
      "XDR bytes of the storage items one block loaded into its snapshot "
      "cache. Excludes the cache's own per-key overhead and the retrocausal "
      "queue blocks and entries an item loads later.",
      {kSnapshotCacheByteBounds.begin(), kSnapshotCacheByteBounds.end()});
  snapshot_cache_block_contracts_metric = metrics.histogram(
      kComponent, "snapshot_cache_block_contracts",
      "Contracts one block loaded and prepared into its snapshot cache.",
      {kSnapshotCacheCountBounds.begin(), kSnapshotCacheCountBounds.end()});
  snapshot_cache_block_contract_bytes_metric = metrics.histogram(
      kComponent, "snapshot_cache_block_contract_bytes",
      "XDR bytes of the contracts one block loaded into its snapshot cache. "
      "Excludes the prepared image built from each.",
      {kSnapshotCacheByteBounds.begin(), kSnapshotCacheByteBounds.end()});
  snapshot_cache_reset_seconds_metric = metrics.histogram(
      kComponent, "snapshot_cache_reset_seconds",
      "Seconds to free everything one block loaded into its snapshot cache "
      "and shelve the cache for reuse.",
      {kSnapshotCacheResetBounds.begin(), kSnapshotCacheResetBounds.end()});
  snapshot_cache_created_count_metric = metrics.counter(
      kComponent, "snapshot_cache_created_count",
      "Snapshot caches built for a block because no recycled one was free. "
      "Flat while collected blocks return their caches as fast as new blocks "
      "open.");
  register_resident_bytes(kComponent);
  metrics.mark_done_with_init(kComponent);
}

inline bool
hog_exec_metrics_initialized()
{
  return Metrics::instance().done_with_init(Metrics::ComponentName::kExecutor);
}

// What one collected block's snapshot cache held, and what freeing it cost.
struct BlockSnapshotCacheSample {
  uint64_t items = 0;
  uint64_t item_bytes = 0;
  uint64_t contracts = 0;
  uint64_t contract_bytes = 0;
  double reset_seconds = 0;
};

// Both recorders below are no-ops until init_hog_exec_metrics(), so a harness
// that opens blocks without registering executor metrics still runs.

// Records a snapshot cache built for a block, none being free to reuse.
inline void
record_snapshot_cache_created()
{
  if (!snapshot_cache_created_count_metric) {
    return;
  }
  snapshot_cache_created_count_metric.increment();
}

// Records a collected block.
inline void
record_block_snapshot_cache(BlockSnapshotCacheSample const &sample)
{
  if (!snapshot_cache_reset_seconds_metric) {
    return;
  }
  snapshot_cache_block_items_metric.record(static_cast<double>(sample.items));
  snapshot_cache_block_item_bytes_metric.record(
      static_cast<double>(sample.item_bytes));
  snapshot_cache_block_contracts_metric.record(
      static_cast<double>(sample.contracts));
  snapshot_cache_block_contract_bytes_metric.record(
      static_cast<double>(sample.contract_bytes));
  snapshot_cache_reset_seconds_metric.record(sample.reset_seconds);
}

} // namespace hogd
