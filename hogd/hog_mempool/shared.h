#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <source_location>
#include <string>
#include <sys/socket.h>
#include <utility>
#include <vector>

#include "auth_rpc.hh"
#include "coord_sched.hh"
#include "db_sched.hh"
#include "event_rpc.hh"
#include "exec_sched.hh"
#include "hogd/base/coropoll.h"
#include "hogd/base/log.h"
#include "hogd/base/rpc_client.h"
#include "hogd/base/time.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h" // IWYU pragma: keep
#include "hogd/crypto/crypto.h"
#include "hogd/metrics/metrics.h"
#include "hogd/metrics/shared.h"
#include "hogd/xdr/proposal_hash.h"
#include "loadgen.hh"
#include "parallel.hh"
#include "proposal.hh"
#include "sched_coord.hh"
#include "sched_db.hh"
#include "transaction.hh"
#include "x23/async.h"
#include "x23/rpc.h"
#include "x23/serialize.h"
#include "x23/sockio.h"
#include "x23/vec.h"

namespace hogd {

using auth_sched_client_t = rpc_try_client_t<AuthMempool1>;

using coord_sched_client_t =
    CoordScheduler1::client<x23::RpcStream<x23::RpcLogger>::ClientRef>;

using db_sched_client_t = rpc_try_client_t<DbSched1>;

using event_sched_client_t = rpc_try_client_t<EventSched1>;

using exec_sched_client_t = rpc_try_client_t<ExecutorSched1>;

using loadgen_client_t =
    LoadgenInterfaceV1::client<x23::RpcStream<x23::RpcLogger>::ClientRef>;

using sched_coord_client_t =
    SchedulerCoord1::client<x23::RpcStream<x23::RpcLogger>::ClientRef>;

using sched_db_client_t =
    SchedDb1::client<x23::RpcStream<x23::RpcLogger>::ClientRef>;

// Unwraps the replies of the services the mempool cannot run without: a call
// that fails ends the process.
class RequiredReply {
public:
  RequiredReply() = delete;

  template<typename T>
  static T get(x23::XdrStatus<T> reply,
               std::source_location caller = std::source_location::current())
  {
    if (!reply) [[unlikely]] {
      panic("RPC from {}:{} failed: {}", caller.file_name(), caller.line(),
            reply.error());
    }
    return std::move(*reply);
  }
};

template<typename T>
inline auto
create_client(const sockaddr_storage &ss, bool retry = false,
              size_t max_message_size = x23::default_max_message_size)
{
  return make_rpc_client<T>(ss, retry, max_message_size);
}

template<typename T>
inline auto
create_client(x23::HostPort &host_port, bool retry = false,
              size_t max_message_size = x23::default_max_message_size)
{
  auto ss_or_error = host_port.to_addr(/*dns=*/true);
  CHECK(ss_or_error.has_value());
  return create_client<T>(*ss_or_error, retry, max_message_size);
}

template<typename T>
inline auto
create_client(const std::string &host, uint16_t port, bool retry = false,
              size_t max_message_size = x23::default_max_message_size)
{
  x23::HostPort host_port{host.c_str(), port};
  return create_client<T>(host_port, retry, max_message_size);
}

inline constexpr char kSchedulerRole[] = "scheduler";
inline constexpr char kSchedulerCommittedPosition[] = "committed";

class MempoolMetrics {
public:
  static MempoolMetrics &instance()
  {
    static MempoolMetrics metrics;

    // Initialize the metrics library on the first call to this function.
    Metrics &registry = Metrics::instance();
    if (!registry.done_with_init(Metrics::ComponentName::kMempool)) {
      static std::mutex init_mutex;
      std::lock_guard<std::mutex> lock(init_mutex);
      if (registry.done_with_init(Metrics::ComponentName::kMempool)) {
        return metrics;
      }
      metrics.init();
    }
    return metrics;
  }

  Metrics::Gauge current_block_height;
  Metrics::Gauge scheduler_pending_tx_count;
  Metrics::Gauge scheduler_tx_cache_size;
  Metrics::Gauge validation_in_progress_count;
  Metrics::Gauge last_submit_unvetted_duration_ms;
  Metrics::Gauge last_submit_vetted_duration_ms;
  Metrics::Gauge last_nomination_duration_ms;
  Metrics::Gauge last_validation_duration_ms;
  Metrics::Gauge last_commit_duration_ms;
  Metrics::Gauge last_commit_interval_ms;
  Metrics::Gauge last_scheduler_remove_duration_ms;

  // Full distributions, in seconds, for the gauges above.
  Metrics::Histogram ingestion_commit_lock_wait_seconds;
  Metrics::Histogram ingestion_commit_lock_hold_seconds;
  Metrics::Histogram block_commit_lock_wait_seconds;
  Metrics::Histogram block_commit_lock_hold_seconds;
  Metrics::Histogram auth_changed_commit_lock_wait_seconds;
  Metrics::Histogram auth_changed_commit_lock_hold_seconds;
  Metrics::Histogram scheduler_global_lock_wait_seconds;
  Metrics::Histogram scheduler_global_lock_hold_seconds;
  Metrics::Histogram ingestion_auth_rpc_seconds;
  Metrics::Counter ingestion_auth_retry_count;
  Metrics::Histogram submit_unvetted_duration_seconds;
  Metrics::Histogram submit_vetted_duration_seconds;
  Metrics::Histogram nomination_duration_seconds;
  Metrics::Histogram validation_duration_seconds;
  Metrics::Histogram commit_duration_seconds;
  Metrics::Histogram commit_interval_seconds;
  Metrics::Histogram block_period_seconds;
  Metrics::Histogram block_transactions;
  Metrics::Histogram block_transaction_bytes;
  Metrics::Histogram scheduler_remove_duration_seconds;

  Metrics::Counter submitted_unvetted_tx_count;
  Metrics::Counter submitted_vetted_tx_count;
  Metrics::Counter accepted_unvetted_tx_count;
  Metrics::Counter accepted_vetted_tx_count;
  Metrics::Counter discarded_capacity_tx_count;
  Metrics::Counter rejected_capacity_rpc_count;
  Metrics::Counter rejected_malformed_unvetted_rpc_count;
  Metrics::Counter rejected_malformed_vetted_rpc_count;
  Metrics::Counter auth_failed_tx_count;
  Metrics::Counter nomination_attempt_count;
  Metrics::Counter nomination_success_count;
  Metrics::Counter nomination_error_count;
  Metrics::Counter nomination_scheduled_tx_count;
  Metrics::Counter nomination_nominated_tx_count;
  Metrics::Counter nomination_failed_tx_count;
  Metrics::Counter validation_attempt_count;
  Metrics::Counter validation_ok_count;
  Metrics::Counter validation_invalid_count;
  Metrics::Counter validation_too_late_count;
  Metrics::Counter validation_missing_txs_count;
  Metrics::Counter validation_unknown_parent_count;
  Metrics::Counter validation_db_failed_count;
  Metrics::Counter validation_executor_failed_count;
  Metrics::Counter validation_malformed_count;
  Metrics::Counter validation_tx_count;
  Metrics::Counter commit_attempt_count;
  Metrics::Counter commit_success_count;
  Metrics::Counter commit_block_not_found_count;
  Metrics::Counter commit_concurrent_count;
  Metrics::Counter commit_reenqueued_tx_count;
  Metrics::Counter commit_removed_tx_count;

private:
  void init();
};

inline ssize_t
mempool_duration_ms(double seconds)
{
  return static_cast<ssize_t>(seconds * 1000.0);
}

// Upper bounds, in seconds, for RPC and scheduler work: 100 us to 5 s.
inline constexpr std::array<double, 15> kMempoolWorkLatencyBounds = {
    0.0001, 0.00025, 0.0005, 0.001, 0.0025, 0.005, 0.01, 0.025,
    0.05,   0.1,     0.25,   0.5,   1,      2.5,   5};

// Upper bounds, in seconds, for time between commits. Dense around the ~2 s
// devnet round so a slowdown shows up within a bucket or two.
inline constexpr std::array<double, 15> kMempoolRoundLatencyBounds = {
    0.25, 0.5, 1, 1.5, 1.75, 2, 2.25, 2.5, 3, 4, 5, 7.5, 10, 20, 60};

// Upper bounds for transactions per committed block: 1 to 1M, 1-2-5 series.
inline constexpr std::array<double, 19> kMempoolBlockTransactionsBounds = {
    1,    2,    5,     10,    20,    50,     100,    200,    500,    1000,
    2000, 5000, 10000, 20000, 50000, 100000, 200000, 500000, 1000000};

// Upper bounds, in bytes, for the XDR size of a committed block's
// transactions: powers of two from 1 KiB to 512 MiB. The firehose drops
// subscribers on records above its 4 MiB default, so 2 MiB and 4 MiB must be
// exact bucket edges.
inline constexpr std::array<double, 20> kMempoolBlockTransactionBytesBounds =
    [] {
      std::array<double, 20> bounds{};
      for (size_t i = 0; i < bounds.size(); ++i) {
        bounds[i] = static_cast<double>(size_t{1} << (10 + i));
      }
      return bounds;
    }();
static_assert(kMempoolBlockTransactionBytesBounds[11] == 2.0 * 1024 * 1024);
static_assert(kMempoolBlockTransactionBytesBounds[12] == 4.0 * 1024 * 1024);
static_assert(kMempoolBlockTransactionBytesBounds.back() ==
              512.0 * 1024 * 1024);

template<size_t N>
std::vector<double>
histogram_bounds(const std::array<double, N> &bounds)
{
  return {bounds.begin(), bounds.end()};
}

inline void
MempoolMetrics::init()
{
  Metrics &metrics = Metrics::instance();
  constexpr Metrics::ComponentName kComponent =
      Metrics::ComponentName::kMempool;

  current_block_height =
      metrics.gauge(Metrics::ComponentName::kMempool, "current_block_height",
                    "The height of the last block committed by the mempool.");
  scheduler_pending_tx_count = metrics.gauge(
      kComponent, "scheduler_pending_tx_count",
      "The number of transactions currently pending in the scheduler.");
  scheduler_tx_cache_size =
      metrics.gauge(kComponent, "scheduler_tx_cache_size",
                    "The number of transactions cached by transaction hash.");
  validation_in_progress_count =
      metrics.gauge(kComponent, "validation_in_progress_count",
                    "The number of block validations currently in progress.");
  last_submit_unvetted_duration_ms = metrics.gauge(
      kComponent, "last_submit_unvetted_duration_ms",
      "The duration of the last unvetted transaction submission RPC in "
      "milliseconds.");
  last_submit_vetted_duration_ms = metrics.gauge(
      kComponent, "last_submit_vetted_duration_ms",
      "The duration of the last vetted transaction submission RPC in "
      "milliseconds.");
  last_nomination_duration_ms =
      metrics.gauge(kComponent, "last_nomination_duration_ms",
                    "The duration of the last nomination RPC in milliseconds.");
  last_validation_duration_ms =
      metrics.gauge(kComponent, "last_validation_duration_ms",
                    "The duration of the last validation RPC in milliseconds.");
  last_commit_duration_ms =
      metrics.gauge(kComponent, "last_commit_duration_ms",
                    "The duration of the last commit RPC in milliseconds.");
  last_commit_interval_ms = metrics.gauge(
      kComponent, "last_commit_interval_ms",
      "The interval from the end of the previous commit to the start of the "
      "last commit in milliseconds.");
  last_scheduler_remove_duration_ms = metrics.gauge(
      kComponent, "last_scheduler_remove_duration_ms",
      "The duration of the last scheduler removal pass in milliseconds.");

  submitted_unvetted_tx_count = metrics.per_thread_counter(
      kComponent, "submitted_unvetted_tx_count",
      "Transactions submitted through the unvetted submission RPC.");
  submitted_vetted_tx_count = metrics.per_thread_counter(
      kComponent, "submitted_vetted_tx_count",
      "Transactions submitted through the vetted submission RPC.");
  accepted_unvetted_tx_count = metrics.per_thread_counter(
      kComponent, "accepted_unvetted_tx_count",
      "Unvetted submitted transactions accepted into the scheduler.");
  accepted_vetted_tx_count = metrics.per_thread_counter(
      kComponent, "accepted_vetted_tx_count",
      "Vetted submitted transactions accepted into the scheduler.");
  discarded_capacity_tx_count = metrics.per_thread_counter(
      kComponent, "discarded_capacity_tx_count",
      "Unvetted submitted transactions discarded because the mempool was at "
      "capacity.");
  rejected_capacity_rpc_count = metrics.per_thread_counter(
      kComponent, "rejected_capacity_rpc_count",
      "Unvetted submission RPCs rejected because the mempool was at capacity.");
  rejected_malformed_unvetted_rpc_count = metrics.per_thread_counter(
      kComponent, "rejected_malformed_unvetted_rpc_count",
      "Unvetted submission RPCs rejected due to malformed transaction "
      "batches.");
  rejected_malformed_vetted_rpc_count = metrics.per_thread_counter(
      kComponent, "rejected_malformed_vetted_rpc_count",
      "Vetted submission RPCs rejected due to malformed transaction "
      "batches.");
  auth_failed_tx_count = metrics.per_thread_counter(
      kComponent, "auth_failed_tx_count",
      "Submitted transactions rejected by authentication.");
  nomination_attempt_count =
      metrics.per_thread_counter(kComponent, "nomination_attempt_count",
                                 "Block nomination attempts.");
  nomination_success_count =
      metrics.per_thread_counter(kComponent, "nomination_success_count",
                                 "Successful block nominations.");
  nomination_error_count =
      metrics.per_thread_counter(kComponent, "nomination_error_count",
                                 "Failed block nominations.");
  nomination_scheduled_tx_count = metrics.per_thread_counter(
      kComponent, "nomination_scheduled_tx_count",
      "Transactions scheduled during nomination attempts.");
  nomination_nominated_tx_count = metrics.per_thread_counter(
      kComponent, "nomination_nominated_tx_count",
      "Transactions included in successful nominations.");
  nomination_failed_tx_count = metrics.per_thread_counter(
      kComponent, "nomination_failed_tx_count",
      "Transactions scheduled for nomination that failed proposal execution.");
  validation_attempt_count =
      metrics.per_thread_counter(kComponent, "validation_attempt_count",
                                 "Block validation attempts.");
  validation_ok_count =
      metrics.per_thread_counter(kComponent, "validation_ok_count",
                                 "Successful block validations.");
  validation_invalid_count =
      metrics.per_thread_counter(kComponent, "validation_invalid_count",
                                 "Invalid block validations.");
  validation_too_late_count = metrics.per_thread_counter(
      kComponent, "validation_too_late_count",
      "Validation requests for blocks older than the current mempool height.");
  validation_missing_txs_count = metrics.per_thread_counter(
      kComponent, "validation_missing_txs_count",
      "Validation requests that could not complete due to missing "
      "transactions.");
  validation_unknown_parent_count = metrics.per_thread_counter(
      kComponent, "validation_unknown_parent_count",
      "Validation requests whose parent block was unknown to the database.");
  validation_db_failed_count = metrics.per_thread_counter(
      kComponent, "validation_db_failed_count",
      "Validation requests that failed due to database errors.");
  validation_executor_failed_count = metrics.per_thread_counter(
      kComponent, "validation_executor_failed_count",
      "Validation requests that failed due to executor errors.");
  validation_malformed_count = metrics.per_thread_counter(
      kComponent, "validation_malformed_count",
      "Validation requests rejected due to malformed nominations.");
  validation_tx_count = metrics.per_thread_counter(
      kComponent, "validation_tx_count",
      "Transactions included in validation requests.");
  commit_attempt_count =
      metrics.per_thread_counter(kComponent, "commit_attempt_count",
                                 "Block commit attempts.");
  commit_success_count =
      metrics.per_thread_counter(kComponent, "commit_success_count",
                                 "Successful block commits.");
  commit_block_not_found_count = metrics.per_thread_counter(
      kComponent, "commit_block_not_found_count",
      "Commit requests for blocks that were not nominated or validated by "
      "this mempool.");
  commit_concurrent_count = metrics.per_thread_counter(
      kComponent, "commit_concurrent_count",
      "Commit requests rejected because another commit holds the validation "
      "gate closed.");
  commit_reenqueued_tx_count = metrics.per_thread_counter(
      kComponent, "commit_reenqueued_tx_count",
      "Transactions returned to the scheduler after another block committed.");
  commit_removed_tx_count = metrics.per_thread_counter(
      kComponent, "commit_removed_tx_count",
      "Transactions removed from the scheduler after block commits.");

  ingestion_commit_lock_wait_seconds =
      metrics.histogram(kComponent, "ingestion_commit_lock_wait_seconds",
                        "Ingestion diagnostics: ingestion commit lock "
                        "wait seconds. Aggregate across callers.",
                        histogram_bounds(kMempoolWorkLatencyBounds));
  ingestion_commit_lock_hold_seconds =
      metrics.histogram(kComponent, "ingestion_commit_lock_hold_seconds",
                        "Ingestion diagnostics: ingestion commit lock "
                        "hold seconds. Aggregate across callers.",
                        histogram_bounds(kMempoolWorkLatencyBounds));
  block_commit_lock_wait_seconds =
      metrics.histogram(kComponent, "block_commit_lock_wait_seconds",
                        "Ingestion diagnostics: block commit lock wait "
                        "seconds. Aggregate across callers.",
                        histogram_bounds(kMempoolWorkLatencyBounds));
  block_commit_lock_hold_seconds =
      metrics.histogram(kComponent, "block_commit_lock_hold_seconds",
                        "Ingestion diagnostics: block commit lock hold "
                        "seconds. Aggregate across callers.",
                        histogram_bounds(kMempoolWorkLatencyBounds));
  auth_changed_commit_lock_wait_seconds = metrics.histogram(
      kComponent, "auth_changed_commit_lock_wait_seconds",
      "Ingestion diagnostics: seconds an auth data change waits for the "
      "commit lock before re-verifying pending transactions.",
      histogram_bounds(kMempoolWorkLatencyBounds));
  auth_changed_commit_lock_hold_seconds = metrics.histogram(
      kComponent, "auth_changed_commit_lock_hold_seconds",
      "Ingestion diagnostics: seconds an auth data change holds the commit "
      "lock, including its re-verification of pending transactions.",
      histogram_bounds(kMempoolWorkLatencyBounds));
  scheduler_global_lock_wait_seconds =
      metrics.histogram(kComponent, "scheduler_global_lock_wait_seconds",
                        "Ingestion diagnostics: scheduler global lock "
                        "wait seconds. Aggregate across callers.",
                        histogram_bounds(kMempoolWorkLatencyBounds));
  scheduler_global_lock_hold_seconds =
      metrics.histogram(kComponent, "scheduler_global_lock_hold_seconds",
                        "Ingestion diagnostics: scheduler global lock "
                        "hold seconds. Aggregate across callers.",
                        histogram_bounds(kMempoolWorkLatencyBounds));
  ingestion_auth_rpc_seconds =
      metrics.histogram(kComponent, "ingestion_auth_rpc_seconds",
                        "Ingestion diagnostics: ingestion auth rpc "
                        "seconds. Aggregate across callers.",
                        histogram_bounds(kMempoolWorkLatencyBounds));
  ingestion_auth_retry_count = metrics.per_thread_counter(
      kComponent, "ingestion_auth_retry_count",
      "Authentication RPC retries across block commits.");
  submit_unvetted_duration_seconds = metrics.histogram(
      kComponent, "submit_unvetted_duration_seconds",
      "Duration of unvetted transaction submission RPCs in seconds.",
      histogram_bounds(kMempoolWorkLatencyBounds));
  submit_vetted_duration_seconds = metrics.histogram(
      kComponent, "submit_vetted_duration_seconds",
      "Duration of vetted transaction submission RPCs in seconds.",
      histogram_bounds(kMempoolWorkLatencyBounds));
  nomination_duration_seconds =
      metrics.histogram(kComponent, "nomination_duration_seconds",
                        "Duration of nomination RPCs in seconds.",
                        histogram_bounds(kMempoolWorkLatencyBounds));
  validation_duration_seconds =
      metrics.histogram(kComponent, "validation_duration_seconds",
                        "Duration of validation RPCs in seconds.",
                        histogram_bounds(kMempoolWorkLatencyBounds));
  commit_duration_seconds =
      metrics.histogram(kComponent, "commit_duration_seconds",
                        "Duration of successful commit RPCs in seconds.",
                        histogram_bounds(kMempoolWorkLatencyBounds));
  commit_interval_seconds = metrics.histogram(
      kComponent, "commit_interval_seconds",
      "Time from the end of one successful commit to the start of the next, "
      "in seconds.",
      histogram_bounds(kMempoolRoundLatencyBounds));
  block_period_seconds = metrics.histogram(
      kComponent, "block_period_seconds",
      "Time from the start of one successful commit to the start of the next, "
      "in seconds: the round time.",
      histogram_bounds(kMempoolRoundLatencyBounds));
  block_transactions =
      metrics.histogram(kComponent, "block_transactions",
                        "Transactions in each successfully committed block.",
                        histogram_bounds(kMempoolBlockTransactionsBounds));
  block_transaction_bytes = metrics.histogram(
      kComponent, "block_transaction_bytes",
      "XDR size in bytes of the signed transactions in each successfully "
      "committed block. Transaction bytes only, not the block's firehose "
      "record, which also carries event logs and the consensus value.",
      histogram_bounds(kMempoolBlockTransactionBytesBounds));
  scheduler_remove_duration_seconds =
      metrics.histogram(kComponent, "scheduler_remove_duration_seconds",
                        "Duration of scheduler removal passes in seconds.",
                        histogram_bounds(kMempoolWorkLatencyBounds));

  register_resident_bytes(kComponent);
  metrics.mark_done_with_init(kComponent);
}

} // namespace hogd
