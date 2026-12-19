#include "hogd/hog_exec/interface/rpc_from_view_gateway.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

#include "hogd/base/coropoll.h"
#include "hogd/base/log.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/rpc_message_size.h"
#include "hogd/hog_exec/precompiles/context.h"
#include "hogd/hog_exec/runtime/event_server_proxy.h"
#include "hogd/hog_exec/runtime/item/database_proxy.h"
#include "hogd/hog_exec/runtime/item/storage_snapshot_cache.h"
#include "hogd/hog_exec/runtime/view/view.h"
#include "hogd/version.h"
#include "invoke_flag.hh"
#include "network.hh"
#include "rpc_types.hh"
#include "sched_db.hh"
#include "sched_exec.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "transaction_trace.hh"
#include "types.hh"
#include "view.hh"
#include "view_gateway.hh"
#include "x23/async.h"
#include "x23/corosync.h"
#include "x23/serialize.h"

namespace hogd {

namespace {

constexpr auto kRefreshProbeInterval = std::chrono::milliseconds(100);

DatabaseIdentifier
make_view_database_identifier(std::string const &db_executor_address)
{
  return ShardedDB(IntroExecResult{
      .exec_id = 0,
      .shards = {ShardCard{
          .protocol = version::kHogdProtocol(),
          .upid = {},
          .block_height = 0,
          .address_for_exec = db_executor_address.c_str(),
          .address_for_sched = "",
          .address_for_auth = "",
      }},
      .event = {},
  });
}

} // namespace

ViewGatewayRpc::ViewGatewayRpc(std::string const &db_executor_address,
                               std::string const &event_host,
                               std::uint16_t event_exec_port,
                               TracedViews traced_views)
  : traced_views_(traced_views),
    db_proxy_(make_view_database_identifier(db_executor_address)),
    event_server_proxy_(x23::HostPort{event_host, event_exec_port})
{
  refresh_thread_ = std::jthread(
      [this](std::stop_token const &stoken) { refresh_worker(stoken); });
}

ViewGatewayIntroOutcome
ViewGatewayRpc::viewgateway_intro(ProtocolCommit const &protocol)
{
  if (protocol != version::kHogdProtocol()) {
    return ViewGatewayIntroOutcome::ViewGatewayIntroMismatchedProtocol;
  }
  return ViewGatewayIntroOutcome::ViewGatewayIntroSuccess;
}

x23::Async<ViewGatewayResult>
ViewGatewayRpc::viewgateway_view(TransactionViewQuery query)
{
  // Same handoff the executor's entry points make, and for the same reason:
  // x23's reader calls serve() inline, so without this the view runs on the
  // reader up to its first database read and every other request on that
  // connection waits behind it.  This is also what earns the coroutine frame
  // -- the body cannot simply return run_view_with_retries(...), because that
  // takes its query by reference and would be left pointing at this frame's
  // local once the frame went away.
  co_await default_threadpool().bg();
  query = normalize_public_view_query(std::move(query));
  co_return co_await run_view_with_retries(query, /*trace=*/nullptr);
}

x23::Async<ViewGatewayTracedResult>
ViewGatewayRpc::viewgateway_view_traced(TransactionViewQuery query)
{
  using enum ViewGatewayOutcome;
  if (traced_views_ == TracedViews::kRefused) {
    co_return ViewGatewayTracedResult(ViewGatewayTracingUnavailable);
  }
  // Off the RPC reader, as in viewgateway_view.
  co_await default_threadpool().bg();
  query = normalize_public_view_query(std::move(query));
  InvocationFrameTrace trace;
  ViewGatewayResult view = co_await run_view_with_retries(query, &trace);
  ViewGatewayTracedResult result(view.outcome());
  switch (view.outcome()) {
  case ViewGatewayOk:
    result.payload().view = std::move(view.payload());
    result.payload().trace = std::move(trace);
    break;
  case ViewGatewayInvalidInput:
    result.error_code() = view.error_code();
    break;
  case ViewGatewayAbandoned:
  case ViewGatewayInternalError:
  case ViewGatewayTracingUnavailable:
    break;
  }
  co_return result;
}

x23::Async<ViewGatewayBatchResult>
ViewGatewayRpc::viewgateway_view_batch(ViewGatewayBatchQuery query)
{
  const auto received = std::chrono::steady_clock::now();
  co_await default_threadpool().bg();
  if (query.calls.empty() || query.budget_millis == 0 ||
      query.max_response_bytes == 0 ||
      (query.min_height && *query.min_height < 0)) {
    co_return ViewGatewayBatchResult(
        ViewGatewayBatchOutcome::ViewGatewayBatchInvalidRequest);
  }
  for (auto &call : query.calls) {
    if (call.invocation.gas_limit == 0) {
      co_return ViewGatewayBatchResult(
          ViewGatewayBatchOutcome::ViewGatewayBatchInvalidRequest);
    }
    call = normalize_public_view_query(std::move(call));
  }
  co_return co_await run_batch_with_retries(
      query, received + std::chrono::milliseconds(query.budget_millis));
}

x23::Async<ViewGatewayBatchResult>
ViewGatewayRpc::run_batch_attempt(ViewGatewayBatchQuery const &query,
                                  ViewState &state, ViewDeadline deadline)
{
  using Outcome = ViewGatewayBatchOutcome;
  ViewGatewayBatchResult batch(Outcome::ViewGatewayBatchOk);
  batch.payload().height = state.tip.value.proposal_header.block_height;
  const auto response_limit =
      std::min<std::size_t>(query.max_response_bytes, kBulkRpcMaxMessageSize);
  // The calls share one budget: together they may spend no more than a single
  // transaction could. Refused rather than clamped, as a transaction is.
  GasAmount gas_remaining =
      state.snapshot_cache.get_network_config_params().max_tx_gas;
  for (auto const &call : query.calls) {
    if (call.invocation.gas_limit > gas_remaining) {
      co_return ViewGatewayBatchResult(Outcome::ViewGatewayBatchInvalidRequest);
    }
    gas_remaining -= call.invocation.gas_limit;
  }
  auto response_bytes = x23::xdr_size(batch);
  if (response_bytes > response_limit) {
    co_return ViewGatewayBatchResult(Outcome::ViewGatewayBatchResponseTooLarge);
  }
  for (auto const &call : query.calls) {
    if (shutdown_flag_.load(std::memory_order_relaxed)) {
      co_return ViewGatewayBatchResult(Outcome::ViewGatewayBatchInternalError);
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      co_return ViewGatewayBatchResult(
          Outcome::ViewGatewayBatchDeadlineExceeded);
    }
    auto result =
        co_await run_view_attempt(call, state.tip, state, /*trace=*/nullptr);
    switch (result.outcome()) {
    case ViewGatewayOutcome::ViewGatewayAbandoned:
      co_return ViewGatewayBatchResult(Outcome::ViewGatewayBatchAbandoned);
    case ViewGatewayOutcome::ViewGatewayInternalError:
      co_return ViewGatewayBatchResult(Outcome::ViewGatewayBatchInternalError);
    case ViewGatewayOutcome::ViewGatewayInvalidInput:
      co_return ViewGatewayBatchResult(Outcome::ViewGatewayBatchInvalidRequest);
    case ViewGatewayOutcome::ViewGatewayOk:
      break;
    case ViewGatewayOutcome::ViewGatewayTracingUnavailable:
      panic("viewgateway: an untraced view reported tracing unavailable");
    }
    auto &payload = result.payload();
    TransactionViewResult call_result{.output = std::move(payload.output),
                                      .gas_consumed = payload.gas_consumed,
                                      .events = std::move(payload.events)};
    const auto call_bytes = x23::xdr_size(call_result);
    if (call_bytes > response_limit - response_bytes) {
      co_return ViewGatewayBatchResult(
          Outcome::ViewGatewayBatchResponseTooLarge);
    }
    response_bytes += call_bytes;
    batch.payload().results.push_back(std::move(call_result));
  }
  if (std::chrono::steady_clock::now() >= deadline) {
    co_return ViewGatewayBatchResult(Outcome::ViewGatewayBatchDeadlineExceeded);
  }
  co_return batch;
}

x23::Async<ViewGatewayBatchResult>
ViewGatewayRpc::run_batch_with_retries(ViewGatewayBatchQuery const &query,
                                       ViewDeadline deadline)
{
  using Outcome = ViewGatewayBatchOutcome;
  for (std::uint32_t attempt = 0; attempt < kMaxViewAttempts; ++attempt) {
    if (std::chrono::steady_clock::now() >= deadline) {
      co_return ViewGatewayBatchResult(
          Outcome::ViewGatewayBatchDeadlineExceeded);
    }
    if (shutdown_flag_.load(std::memory_order_relaxed)) {
      co_return ViewGatewayBatchResult(Outcome::ViewGatewayBatchInternalError);
    }
    auto *state = co_await get_current_view_state();
    if (!state) {
      co_return ViewGatewayBatchResult(Outcome::ViewGatewayBatchInternalError);
    }
    const auto id = state->get().block_id;
    const auto height = state->get().tip.value.proposal_header.block_height;
    ViewGatewayBatchResult result(Outcome::ViewGatewayBatchInternalError);
    try {
      if (std::chrono::steady_clock::now() >= deadline) {
        result.outcome(Outcome::ViewGatewayBatchDeadlineExceeded);
      }
      else if (query.min_height && height < *query.min_height) {
        result.outcome(Outcome::ViewGatewayBatchHeightUnavailable);
        result.height_unavailable() = {.requested = *query.min_height,
                                       .observed = height};
      }
      else {
        result = co_await run_batch_attempt(query, state->get(), deadline);
      }
      if (result.outcome() == Outcome::ViewGatewayBatchAbandoned &&
          attempt + 1 < kMaxViewAttempts &&
          std::chrono::steady_clock::now() < deadline) {
        if (!co_await rotate_view_state(id)) {
          result.outcome(Outcome::ViewGatewayBatchInternalError);
        }
      }
    } catch (std::exception const &error) {
      result.outcome(Outcome::ViewGatewayBatchInternalError);
      warn("viewgateway: batch failed: {}", error.what());
    }
    if (state->release_reference()) {
      co_await gc_view_state(id);
    }
    if (result.outcome() != Outcome::ViewGatewayBatchAbandoned) {
      co_return result;
    }
  }
  co_return ViewGatewayBatchResult(
      std::chrono::steady_clock::now() >= deadline
          ? Outcome::ViewGatewayBatchDeadlineExceeded
          : Outcome::ViewGatewayBatchAbandoned);
}

void
ViewGatewayRpc::shut_down()
{
  shutdown_flag_ = true;
  refresh_thread_.request_stop();

  // Called from the node's control path on its own thread, never an x23
  // ThreadPool worker, so it blocks on the coroutine that does the work -- and
  // it must be a coroutine, because taking view_state_lock_ requires awaiting.
  // Clearing the pin belongs to that coroutine for the same reason: every
  // other access to [current_view_block_id_] is under [view_state_lock_], and
  // request_stop() above only asks the refresh worker to stop rather than
  // waiting for it, so the worker can still be inside current_view_pin()
  // reading the pin while we are here.
  close_all_view_states()();
}

x23::Async<void>
ViewGatewayRpc::close_all_view_states()
{
  x23::CoroGuard g;
  co_await g(view_state_lock_);
  for (auto it = view_states_.begin(); it != view_states_.end();) {
    if (it->second.initiate_shutdown()) {
      auto close_res = co_await db_proxy_.close_viewing_snapshot(it->first);
      if (!close_res.has_value()) {
        warn("viewgateway: failed to close viewing snapshot {} on shutdown",
             it->first);
      }
      it = view_states_.erase(it);
    }
    else {
      ++it;
    }
  }
  current_view_block_id_ = 0;
  co_await g.reset_and_return();
  panic("unreachable");
}

x23::Async<void>
ViewGatewayRpc::gc_view_state(BlockID block_id)
{
  auto close_res = co_await db_proxy_.close_viewing_snapshot(block_id);
  if (!close_res.has_value()) {
    warn("viewgateway: failed to close viewing snapshot {}", block_id);
  }
  x23::CoroGuard g;
  co_await g(view_state_lock_);
  view_states_.erase(block_id);
  co_await g.reset_and_return();
  panic("unreachable");
}

void
ViewGatewayRpc::refresh_worker(std::stop_token const &stoken)
{
  std::mutex cv_mutex;
  std::condition_variable_any cv;

  while (!stoken.stop_requested()) {
    std::unique_lock g(cv_mutex);
    cv.wait_for(g, stoken, kRefreshProbeInterval, [] { return false; });

    if (stoken.stop_requested() ||
        shutdown_flag_.load(std::memory_order_relaxed)) {
      break;
    }
    // The refresh loop owns this thread and is never an x23 ThreadPool
    // worker, so it blocks on the probe rather than awaiting it.
    probe_refresh_tip()();
  }
}

// Reads the block id and height the view path is currently pinned to, or
// nullopt when there is nothing pinned (or we are shutting down). Split out so
// this guarded region can leave through reset_and_return -- see the note on
// view_state_lock_.
x23::Async<std::optional<std::pair<BlockID, BlockHeight>>>
ViewGatewayRpc::current_view_pin()
{
  using result_t = std::optional<std::pair<BlockID, BlockHeight>>;
  x23::CoroGuard g;
  co_await g(view_state_lock_);
  if (current_view_block_id_ == 0 ||
      shutdown_flag_.load(std::memory_order_relaxed)) {
    co_await g.reset_and_return(result_t{std::nullopt});
    panic("unreachable");
  }
  // find(), not at(): at() throws out_of_range if the invariant above ever
  // breaks, and an exception here would unwind through ~CoroGuard instead of
  // reset_and_return -- the nested unlock/resume chain view_state_lock_ exists
  // to avoid.  Same reasoning at every lookup under this lock.
  auto it = view_states_.find(current_view_block_id_);
  if (it == view_states_.end()) [[unlikely]] {
    warn("viewgateway: current view {} missing from view_states_",
         current_view_block_id_);
    co_await g.reset_and_return(result_t{std::nullopt});
    panic("unreachable");
  }
  ViewState const &current_state = it->second.get();
  co_await g.reset_and_return(result_t{
      std::pair{current_state.block_id,
                current_state.tip.value.proposal_header.block_height}});
  panic("unreachable");
}

x23::Async<void>
ViewGatewayRpc::probe_refresh_tip()
{
  auto pin = co_await current_view_pin();
  if (!pin.has_value()) {
    co_return;
  }
  auto [block_id, view_height] = *pin;

  // view_height is the pinned tip's height, so the view executes at
  // view_height + 1 -- which is what the read must state: served while the
  // view is fresh, refused once the chain moves past it. Both outcomes are
  // arms of should_refresh below.
  auto tip_res = co_await db_proxy_.get_db_tip(block_id, view_height + 1);
  bool should_refresh =
      !tip_res.has_value() ||
      tip_res.value().value.proposal_header.block_height > view_height;
  if (!should_refresh) {
    co_return;
  }

  x23::CoroGuard g;
  co_await g(view_state_lock_);
  if (current_view_block_id_ != block_id ||
      shutdown_flag_.load(std::memory_order_relaxed)) {
    co_await g.reset_and_return();
    panic("unreachable");
  }
  auto it = view_states_.find(block_id);
  if (it == view_states_.end()) [[unlikely]] {
    warn("viewgateway: view {} missing from view_states_", block_id);
    co_await g.reset_and_return();
    panic("unreachable");
  }
  ViewState const &current_state = it->second.get();
  if (!tip_res.has_value() ||
      tip_res.value().value.proposal_header.block_height >
          current_state.tip.value.proposal_header.block_height) {
    refresh_flag_.store(true, std::memory_order_release);
  }
  co_await g.reset_and_return();
  panic("unreachable");
}

// Returns the pinned view state with a reference acquired, or nullptr.
//
// Holds view_state_lock_ across the HogDb snapshot open/close below, which is
// exactly why that lock is a CoroLock; every exit goes through
// reset_and_return.
x23::Async<PerThreadARC<ViewGatewayRpc::ViewState> *>
ViewGatewayRpc::get_current_view_state()
{
  using result_t = PerThreadARC<ViewState> *;
  x23::CoroGuard g;
  co_await g(view_state_lock_);

  if (current_view_block_id_ != 0 &&
      refresh_flag_.exchange(false, std::memory_order_acquire)) {
    // The background refresh worker probes HogDb at a bounded cadence and sets
    // refresh_flag_ when the cached viewing snapshot falls behind the committed
    // tip.  The hot view path only consumes that flag so repeated views can
    // keep reusing the snapshot without polling HogDb on every request.
    auto res = co_await db_proxy_.open_viewing_snapshot();
    if (res.has_value() &&
        res.value().viewing_block_id != current_view_block_id_) {
      BlockID old_block_id = current_view_block_id_;
      // A missing entry means that state was already retired: nothing to shut
      // down, and nothing for the gc below to collect.
      auto old_it = view_states_.find(old_block_id);
      bool can_gc =
          old_it != view_states_.end() && old_it->second.initiate_shutdown();

      auto &snapshot = res.value();
      view_states_.try_emplace(snapshot.viewing_block_id,
                               snapshot.viewing_block_id, snapshot.tip,
                               db_proxy_);
      current_view_block_id_ = snapshot.viewing_block_id;

      if (can_gc) {
        auto close_res =
            co_await db_proxy_.close_viewing_snapshot(old_block_id);
        if (!close_res.has_value()) {
          warn("viewgateway: failed to close refreshed-out viewing snapshot {}",
               old_block_id);
        }
        view_states_.erase(old_block_id);
      }
    }
    else if (!res.has_value()) {
      warn("viewgateway: failed to open refreshed viewing snapshot");
    }
  }

  if (current_view_block_id_ == 0) {
    if (shutdown_flag_.load(std::memory_order_relaxed)) {
      co_await g.reset_and_return(result_t{nullptr});
      panic("unreachable");
    }
    auto res = co_await db_proxy_.open_viewing_snapshot();
    if (!res.has_value()) {
      warn("viewgateway: failed to open viewing snapshot");
      co_await g.reset_and_return(result_t{nullptr});
      panic("unreachable");
    }
    auto &snapshot = res.value();
    view_states_.try_emplace(snapshot.viewing_block_id,
                             snapshot.viewing_block_id, snapshot.tip,
                             db_proxy_);
    current_view_block_id_ = snapshot.viewing_block_id;
  }
  auto cur_it = view_states_.find(current_view_block_id_);
  if (cur_it == view_states_.end()) [[unlikely]] {
    warn("viewgateway: current view {} missing from view_states_",
         current_view_block_id_);
    co_await g.reset_and_return(result_t{nullptr});
    panic("unreachable");
  }
  auto *state = &cur_it->second;
  if (!state->try_acquire_reference()) {
    co_await g.reset_and_return(result_t{nullptr});
    panic("unreachable");
  }
  co_await g.reset_and_return(result_t{state});
  panic("unreachable");
}

x23::Async<bool>
ViewGatewayRpc::rotate_view_state(BlockID stale_block_id)
{
  x23::CoroGuard g;
  co_await g(view_state_lock_);
  if (current_view_block_id_ != stale_block_id) {
    co_await g.reset_and_return(true);
    panic("unreachable");
  }
  if (auto stale_it = view_states_.find(stale_block_id);
      stale_it != view_states_.end()) {
    stale_it->second.initiate_shutdown();
  }

  auto res = co_await db_proxy_.open_viewing_snapshot();
  if (!res.has_value()) {
    warn("viewgateway: failed to open replacement viewing snapshot");
    current_view_block_id_ = 0;
    co_await g.reset_and_return(false);
    panic("unreachable");
  }
  auto &snapshot = res.value();
  view_states_.try_emplace(snapshot.viewing_block_id, snapshot.viewing_block_id,
                           snapshot.tip, db_proxy_);
  current_view_block_id_ = snapshot.viewing_block_id;
  co_await g.reset_and_return(true);
  panic("unreachable");
}

x23::Async<ViewGatewayResult>
ViewGatewayRpc::run_view_with_retries(TransactionViewQuery const &query,
                                      InvocationFrameTrace *trace)
{
  for (std::uint32_t attempt = 0; attempt < kMaxViewAttempts; ++attempt) {
    if (shutdown_flag_.load(std::memory_order_relaxed)) {
      warn("viewgateway: shutdown requested before view attempt");
      co_return ViewGatewayResult(ViewGatewayOutcome::ViewGatewayInternalError);
    }

    auto *state = co_await get_current_view_state();
    if (!state) {
      co_return ViewGatewayResult(ViewGatewayOutcome::ViewGatewayInternalError);
    }

    BlockID state_block_id = state->get().block_id;
    ViewGatewayResult result =
        co_await run_view_attempt(query, state->get().tip, state->get(), trace);
    bool const abandoned =
        result.outcome() == ViewGatewayOutcome::ViewGatewayAbandoned;
    // Rotate while still holding the stale state, then release it.
    bool const rotated =
        abandoned && co_await rotate_view_state(state_block_id);
    if (state->release_reference()) {
      co_await gc_view_state(state_block_id);
    }

    if (!abandoned) {
      co_return result;
    }
    if (!rotated) {
      co_return ViewGatewayResult(ViewGatewayOutcome::ViewGatewayInternalError);
    }

    if (shutdown_flag_.load(std::memory_order_relaxed)) {
      warn("viewgateway: shutdown requested after abandoned view attempt");
      co_return ViewGatewayResult(ViewGatewayOutcome::ViewGatewayInternalError);
    }
  }

  co_return ViewGatewayResult(ViewGatewayOutcome::ViewGatewayAbandoned);
}

x23::Async<ViewGatewayResult>
ViewGatewayRpc::run_view_attempt(TransactionViewQuery const &query,
                                 DbTip const &tip, ViewState &view_state,
                                 InvocationFrameTrace *trace)
{
  // A public caller's gas is a claim on this server's workers, so it is capped
  // by the chain's per-transaction maximum. Refused rather than clamped, as a
  // transaction is. Calldata meets the same limit a nested Invoke does, before
  // the executor copies it.
  auto const &params = view_state.snapshot_cache.get_network_config_params();
  if (query.invocation.gas_limit > params.max_tx_gas ||
      query.invocation.calldata.size() > params.max_calldata_len) {
    ViewGatewayResult result(ViewGatewayOutcome::ViewGatewayInvalidInput);
    result.error_code() =
        SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput;
    co_return result;
  }

  static thread_local auto context = make_hog_exec_context();

  if (!view_block_timepoint_admissible(
          tip.value.proposal_header.block_timepoint, query.block_timepoint)) {
    ViewGatewayResult result(ViewGatewayOutcome::ViewGatewayInvalidInput);
    result.error_code() =
        SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput;
    co_return result;
  }

  // WAI: empty nondeterministic data causes ViewingModeData to default
  // TryInvoke outcomes to success. This is deliberate; see the comment on
  // ViewingModeData::view_try_invoke_bit() in execution_mode.h.
  ExpectedViewResult raw = co_await View::run_view_transaction(
      view_state.snapshot_cache,
      PerTransactionDatabaseProxy(db_proxy_, view_state.block_id,
                                  std::numeric_limits<TransactionID>::max(),
                                  params),
      PerTransactionEventServerProxy(event_server_proxy_, view_state.block_id,
                                     std::numeric_limits<TransactionID>::max()),
      query, *context, {}, trace);
  co_return view_gateway_result_from_raw_view_result(
      tip.value.proposal_header.block_height, std::move(raw));
}

ViewGatewayResult
view_gateway_result_from_raw_view_result(BlockHeight height,
                                         ExpectedViewResult raw)
{
  switch (raw.status()) {
  case TransactionViewStatus::Ok:
  {
    ViewGatewayResult result(ViewGatewayOutcome::ViewGatewayOk);
    result.payload().height = height;
    result.payload().output = std::move(raw.result().output);
    result.payload().gas_consumed = raw.result().gas_consumed;
    result.payload().events = std::move(raw.result().events);
    return result;
  }
  case TransactionViewStatus::InvalidInput:
  {
    // The request was rejected before any frame ran, so there is no frame
    // output to report. Hand the caller the executor's error code instead of
    // dressing the rejection up as a contract Fault.
    ViewGatewayResult result(ViewGatewayOutcome::ViewGatewayInvalidInput);
    result.error_code() = raw.error_code();
    return result;
  }
  case TransactionViewStatus::Abandoned:
    return ViewGatewayResult(ViewGatewayOutcome::ViewGatewayAbandoned);
  case TransactionViewStatus::InternalError:
  case TransactionViewStatus::NondeterministicDataValidationFailure:
    return ViewGatewayResult(ViewGatewayOutcome::ViewGatewayInternalError);
  }

  return ViewGatewayResult(ViewGatewayOutcome::ViewGatewayInternalError);
}

// Views assume auth without signature checks and never commit writes.
// Preserve caller context and forwarded tokens, but clear invoke flags.
TransactionViewQuery
normalize_public_view_query(TransactionViewQuery query)
{
  query.invoke_flags = std::to_underlying(InvokeFlag::None);
  return query;
}

} // namespace hogd
