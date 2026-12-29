// -*-C++-*-

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>

#include "hogd/base/perthread_arc.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/runtime/event_server_proxy.h"
#include "hogd/hog_exec/runtime/item/database_proxy.h"
#include "hogd/hog_exec/runtime/item/storage_snapshot_cache.h"
#include "hogd/hog_exec/runtime/view/view.h"
#include "view.hh"
#include "view_gateway.hh"
#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/corosync.h"

namespace hogd {

// Whether a view may run at `stated` against a snapshot whose tip is at
// `tip_timepoint` (both Unix nanoseconds): the next real block cannot be
// earlier than the tip, so neither can a view of it.
constexpr bool
view_block_timepoint_admissible(TimePoint tip_timepoint, TimePoint stated)
{
  return stated >= tip_timepoint;
}

// How much view work one server takes on. A batch counts as one view.
struct ViewLimits {
  // A running view holds at most one pool worker, so with three or more
  // workers the default leaves most of them to block execution.
  std::uint32_t max_running = static_cast<std::uint32_t>(
      std::max<std::size_t>(available_parallelism() / 4, 1));
  // Views past this many waiting to run are refused as Abandoned.
  std::uint32_t max_waiting = 64;
};

// Executor-owned read-only invocation server exposed to the public RPC gateway.
// The response height is captured from the DbTip used to construct the
// execution snapshot for the successful attempt.
class ViewGatewayRpc {
public:
  using rpc_service = ViewGateway1;

  // Batched views carry traces too. Only a local development node includes
  // them.
  ViewGatewayRpc(std::string const &db_executor_address,
                 std::string const &event_host, std::uint16_t event_exec_port,
                 View::Traces view_traces, ViewLimits limits = {});

  static ViewGatewayIntroOutcome
  viewgateway_intro(ProtocolCommit const &protocol);

  x23::Async<ViewGatewayResult> viewgateway_view(TransactionViewQuery query);
  // The budget includes queue time and is checked between calls and retries.
  // It does not interrupt a running VM or a pending database RPC. The public
  // gateway must also enforce its response deadline.
  x23::Async<ViewGatewayBatchResult>
  viewgateway_view_batch(ViewGatewayBatchQuery query);

  void shut_down();

  // Signal that the current ViewState should be replaced with a fresh
  // snapshot before the next view attempt.  This is a no-op if there is
  // no current ViewState.  Thread-safe; used by tests and by the background
  // refresh worker when it observes a newer committed tip.
  void request_refresh()
  {
    refresh_flag_.store(true, std::memory_order_release);
  }

private:
  friend class ViewGatewayBatchTest;
  using ViewDeadline = std::chrono::steady_clock::time_point;
  static constexpr std::uint32_t kMaxViewAttempts = 3;

  // The context the shared snapshot cache is opened with. No view reads its
  // timepoint -- each runs at its query's -- so it is simply the tip's.
  static BlockExecutionContext view_block_execution_context(DbTip const &tip)
  {
    return BlockExecutionContext{
        .block_height = tip.value.proposal_header.block_height + 1,
        .block_timepoint = tip.value.proposal_header.block_timepoint,
    };
  }

  struct ViewState {
    BlockID block_id;
    DbTip tip;
    StorageSnapshotCache snapshot_cache;

    // tip is declared first, so read it rather than the moved-from t.
    ViewState(BlockID id, DbTip t, DatabaseProxy &db_proxy)
      : block_id(id), tip(std::move(t)),
        snapshot_cache(id, view_block_execution_context(tip), db_proxy)
    {
      // The gateway fetched this tip when it opened the viewing snapshot;
      // seed it rather than paying load_db_tip()'s second fetch.
      snapshot_cache.set_db_tip(tip);
    }
  };

  // Counts a view against the limits until the result is destroyed. Null if
  // the server is full.
  [[nodiscard]] x23::Defer<> try_admit_view();

  x23::Async<ViewGatewayResult>
  run_view_with_retries(TransactionViewQuery const &query);
  x23::Async<ViewGatewayResult>
  run_view_attempt(TransactionViewQuery const &query, DbTip const &tip,
                   ViewState &view_state);

  x23::Async<ViewGatewayBatchResult>
  run_batch_with_retries(ViewGatewayBatchQuery const &query,
                         ViewDeadline deadline);
  x23::Async<ViewGatewayBatchResult>
  run_batch_attempt(ViewGatewayBatchQuery const &query, ViewState &state,
                    ViewDeadline deadline);

  // Returns a reference to the current view state, or null if shutdown is in
  // progress. Lazy-initializes the first viewing block tx. Caller must
  // eventually call release_reference().
  x23::Async<PerThreadARCRef<ViewState>> get_current_view_state();

  // Rotates the current view state after an Abandon. Initiates shutdown on
  // the old state and opens a new viewing block tx. Returns false if the
  // new block tx could not be opened.
  x23::Async<bool> rotate_view_state(BlockID stale_block_id);

  x23::Async<void> gc_view_state(BlockID block_id);

  void refresh_worker(std::stop_token const &stoken);
  x23::Async<void> probe_refresh_tip();
  x23::Async<void> close_all_view_states();
  x23::Async<std::optional<std::pair<BlockID, BlockHeight>>> current_view_pin();

  const View::Traces view_traces_;
  const std::uint64_t max_admitted_views_;
  std::atomic<std::uint64_t> admitted_views_ = 0;
  // Resumes a waiter inside release(), so a view that acquires it moves to
  // the pool before doing any work.
  x23::CoroSem running_views_;
  std::atomic<bool> shutdown_flag_ = false;
  std::atomic<bool> refresh_flag_ = false;
  DatabaseProxy db_proxy_;
  EventServerProxy event_server_proxy_;

  // A CoroLock, not a std::mutex: it is held across HogDb reads that now
  // suspend, and the view path runs on x23 ThreadPool workers where blocking
  // for a mutex would park a worker (and where a coroutine can resume on a
  // thread that did not lock it). Every holder releases it with
  // `co_await g.reset_and_return(...)` rather than letting ~CoroGuard run,
  // which would resume the next waiter as a nested call and can build an
  // unbounded unlock->resume chain under contention.
  x23::CoroLock view_state_lock_;
  BlockID current_view_block_id_ = 0;
  std::unordered_map<BlockID, PerThreadARC<ViewState>> view_states_;
  std::jthread refresh_thread_;
};

static_assert(is_ViewGateway1<ViewGatewayRpc *, x23::MaybeAsync>);

class ViewGatewayServer : public RpcServer<ViewGatewayRpc> {
public:
  ViewGatewayServer(std::string const &db_executor_address,
                    std::string const &event_host,
                    std::uint16_t event_exec_port, View::Traces view_traces,
                    ViewLimits limits = {})
    : RpcServer(db_executor_address, event_host, event_exec_port, view_traces,
                limits)
  {}
};

ViewGatewayResult
view_gateway_result_from_raw_view_result(BlockHeight height,
                                         ExpectedViewResult raw);

TransactionViewQuery normalize_public_view_query(TransactionViewQuery query);

} // namespace hogd
