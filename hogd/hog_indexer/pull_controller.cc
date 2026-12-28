#include "hogd/hog_indexer/pull_controller.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "hogd/base/log.h"
#include "hogd/base/rpc_client.h"
#include "hogd/hog_indexer/db.h"
#include "hogd/hog_indexer/metrics.h"
#include "hogd/hog_indexer/recent_tx_failure_cache.h"
#include "hogd/hog_indexer/status.h"
#include "hogd/metrics/health.h"
#include "hogd/version.h"
#include "hogd/xdr/event_pair_codec.h"
#include "hogd/xdr/indexer_payload_validation.h"
#include "indexer.hh"
#include "types.hh"
#include "x23/fastclock.h"
#include "x23/rpc_common.h"
#include "x23/serialize.h"
#include "x23/sockio.h"
#include "x23/vec.h"

namespace hogd {

namespace {

constexpr std::string_view kLostEventServer =
    "lost the event server connection";

template<typename T>
bool
xdr_equal(const T &lhs, const T &rhs)
{
  return x23::serialize(lhs) == x23::serialize(rhs);
}

} // namespace

IndexerPullController::IndexerPullController(
    std::string event_server_addr, IndexDB &db,
    RecentTxFailureCache &failure_cache, IndexerPullControllerOptions options)
  : event_server_addr_(std::move(event_server_addr)), db_(db),
    failure_cache_(failure_cache), options_(options)
{
  mark_not_ready("connecting to the event server");
  thread_ = std::jthread([this](const std::stop_token &stop) { run(stop); });
}

IndexerPullController::~IndexerPullController()
{
  stopping_.store(true, std::memory_order_release);
  fail_event_client();
  thread_.request_stop();
  wake_.notify_all();
  if (thread_.joinable()) {
    thread_.join();
  }
}

void
IndexerPullController::wait_until_caught_up()
{
  std::unique_lock lock(wait_mutex_);
  wake_.wait(lock, [this] { return caught_up_; });
}

bool
IndexerPullController::wait_until_caught_up_for(
    std::chrono::milliseconds timeout)
{
  std::unique_lock lock(wait_mutex_);
  return wake_.wait_for(lock, timeout, [this] { return caught_up_; });
}

bool
IndexerPullController::connect_once()
{
  x23::HostPort event_address;
  if (!event_address.parse(event_server_addr_)) {
    panic("invalid event server address: {}", event_server_addr_);
  }
  auto resolved = event_address.to_addr(/*dns=*/true);
  if (!resolved) {
    warn("failed to resolve event server {}: {}", event_server_addr_,
         resolved.error().error_code().message());
    return false;
  }
  auto client = make_rpc_client<EventIndexer1>(*resolved, /*retry=*/false,
                                               kIndexerRpcMaxMessageSize)();
  if (!client) {
    return false;
  }
  std::lock_guard lock(event_client_mutex_);
  if (stopping_.load(std::memory_order_acquire)) {
    return false;
  }
  event_client_.emplace(std::move(*client));
  return true;
}

bool
IndexerPullController::initialize_origin_if_needed(
    const IndexerOutboxOrigin &origin)
{
  const IndexerProgress before = db_.durable_progress();
  if (before.state() == IndexerProgressState::IndexerProgressInitialized &&
      xdr_equal(before.initialized().origin, origin)) {
    return false;
  }

  const IndexerEpochResult initialized = db_.initialize_epoch(origin);
  if (initialized.outcome() != IndexerEpochOutcome::IndexerEpochInitialized &&
      initialized.outcome() != IndexerEpochOutcome::IndexerEpochUnchanged) {
    panic("event supplied an inadmissible indexer origin (outcome {}): {}",
          initialized.outcome(), initialized.diagnostic());
  }
  const IndexerProgress after = db_.durable_progress();
  if (after.state() != IndexerProgressState::IndexerProgressInitialized ||
      !xdr_equal(after.initialized(), initialized.progress()) ||
      !xdr_equal(after.initialized().origin, origin)) {
    panic(
        "indexer epoch initialization returned inconsistent durable progress");
  }
  return !xdr_equal(before, after);
}

bool
IndexerPullController::pull_tx_failures(event_indexer_client_t &client)
{
  try {
    IndexerTxFailureNoticeBatch notices =
        client.event_indexer_pull_tx_failures()();
    IndexerStatus<BlockHeight> watermark_status = db_.latest_block();
    if (!watermark_status) {
      error("indexer tx-failure pull: {}", watermark_status.error());
      return false;
    }
    const BlockHeight watermark = *watermark_status;
    for (const IndexerTxFailureNotice &notice : notices) {
      failure_cache_.report(notice.tx_hash, notice.diagnostic, watermark);
    }
    failure_cache_.prune(watermark);
    return true;
  } catch (const x23::XdrBadInput &e) {
    panic("malformed indexer tx-failure pull reply: {}", e.what());
  } catch (const x23::XdrLengthError &e) {
    panic("malformed indexer tx-failure pull reply: {}", e.what());
  } catch (const x23::XdrException &e) {
    if (!stopping_.load(std::memory_order_acquire)) {
      warn("indexer tx-failure pull transport failed: {}", e.what());
    }
    return false;
  } catch (const std::exception &e) {
    panic("internal indexer tx-failure pull failure: {}", e.what());
  }
}

IndexerCommittedBlock
IndexerPullController::decode_block(EventIndexerPulledBlock &pulled)
{
  const x23::Buf events_file = std::move(pulled.events_file);
  auto pairs = EventPairCodec::decode(events_file, "in pull reply");
  if (!pairs) {
    panic("malformed indexer pull reply: {}", pairs.error());
  }
  return IndexerCommittedBlock{
      .payload =
          {
              .format_version = pulled.format_version,
              .consensus_value = std::move(pulled.consensus_value),
              .event_logs = std::move(pairs->event_logs),
              .tx_bodies = std::move(pairs->tx_bodies),
              .outbound_messages = std::move(pulled.outbound_messages),
          },
      .identity = std::move(pulled.identity),
  };
}

void
IndexerPullController::run(const std::stop_token &stop)
{
  while (!stop.stop_requested()) {
    std::optional<event_indexer_client_t> client;
    {
      std::lock_guard lock(event_client_mutex_);
      client = event_client_;
    }
    if (!client) {
      try {
        if (!connect_once()) {
          if (!wait(stop, options_.retry_delay)) {
            return;
          }
          continue;
        }
      } catch (const x23::XdrException &e) {
        if (!stopping_.load(std::memory_order_acquire)) {
          warn("indexer event connection failed: {}", e.what());
        }
        if (!wait(stop, options_.retry_delay)) {
          return;
        }
        continue;
      }
      {
        std::lock_guard lock(event_client_mutex_);
        client = event_client_;
      }
      if (!client) {
        continue;
      }
    }

    bool retry_delay = false;
    bool caught_up_delay = false;
    try {
      const IndexerProgress requested_progress = db_.durable_progress();
      EventIndexerPullRequest request{
          .protocol = version::kHogdProtocol(),
          .progress = requested_progress,
      };
      // Only a pull on a connection already answered caught up asks the
      // server to hold it until the next publication, by sending its cursor
      // in the CaughtUp state. The first pull of a connection is answered at
      // once, so a restart or reconnect with persisted progress on an idle
      // chain still learns it is caught up. The durable cursor itself stays
      // Initialized; the caught-up reply is checked against it below.
      if (requested_progress.state() ==
              IndexerProgressState::IndexerProgressInitialized &&
          caught_up_now()) {
        request.progress =
            IndexerProgress(IndexerProgressState::IndexerProgressCaughtUp);
        request.progress.initialized() = requested_progress.initialized();
      }
      EventIndexerPullResult result =
          client->event_indexer_pull_next(request)();
      if (stop.stop_requested()) {
        return;
      }

      switch (result.outcome()) {
      case EventIndexerPullOutcome::EventIndexerPullBlock:
      {
        mark_behind();
        EventIndexerPulledBlock pulled = std::move(result.pulled_block());
        const IndexerCommittedBlock block = decode_block(pulled);
        initialize_origin_if_needed(pulled.origin);
        const IndexerProgress before_apply = db_.durable_progress();
        const BlockHeight pulled_height =
            block.payload.consensus_value.proposal_header.block_height;
        const IndexerCommittedBlockIdentity pulled_identity = block.identity;
        const std::size_t pulled_event_logs = block.payload.event_logs.size();
        const auto apply_start = x23::fastclock::now();
        IndexerBlockApplyResult applied =
            db_.apply_committed_block(pulled.origin, block);
        const auto apply_end = x23::fastclock::now();
        if (applied.outcome() !=
                IndexerBlockApplyOutcome::IndexerBlockApplied &&
            applied.outcome() !=
                IndexerBlockApplyOutcome::IndexerBlockDuplicate) {
          panic("event block could not be durably applied (outcome {})",
                applied.outcome());
        }
        const IndexerProgress durable = db_.durable_progress();
        if (durable.state() !=
                IndexerProgressState::IndexerProgressInitialized ||
            !xdr_equal(durable.initialized(), applied.progress()) ||
            !xdr_equal(applied.progress().origin, pulled.origin) ||
            applied.progress().contiguous_height != pulled_height ||
            applied.progress().last_consensus_hash !=
                pulled_identity.consensus_hash) {
          panic("applied event block disagrees with durable indexer progress");
        }
        // The strict-ingest path is otherwise silent while healthy, so an idle
        // pull loop and an ingesting one look identical from the log. CI and
        // metrics-history log analysis key on this line to prove the indexer
        // consumed committed blocks (metrics_history#1061).
        if (applied.outcome() ==
            IndexerBlockApplyOutcome::IndexerBlockApplied) {
          const double apply_seconds =
              static_cast<double>((apply_end - apply_start).count()) / 1e9;
          info("applied committed block {} ({} event logs) in {} ns ({:.3f} s)",
               static_cast<std::int64_t>(pulled_height), pulled_event_logs,
               (apply_end - apply_start).count(), apply_seconds);
          record_indexer_apply(applied.progress().contiguous_height,
                               apply_seconds);
        }
        else {
          info("skipped duplicate committed block {}",
               static_cast<std::int64_t>(pulled_height));
        }
        const bool advanced =
            before_apply.state() !=
                IndexerProgressState::IndexerProgressInitialized ||
            before_apply.initialized().contiguous_height !=
                applied.progress().contiguous_height;
        if (advanced) {
          failure_cache_.prune(applied.progress().contiguous_height);
          Health::instance().set_current_block_height(
              applied.progress().contiguous_height)();
        }
        break;
      }
      case EventIndexerPullOutcome::EventIndexerPullCaughtUp:
      {
        const bool progress_changed =
            initialize_origin_if_needed(result.origin());
        const IndexerProgress durable = db_.durable_progress();
        if (progress_changed) {
          mark_behind();
          break;
        }
        if (!xdr_equal(durable, requested_progress) ||
            durable.state() !=
                IndexerProgressState::IndexerProgressInitialized ||
            !xdr_equal(durable.initialized().origin, result.origin())) {
          panic("caught-up reply disagrees with current durable progress");
        }
        mark_caught_up();
        caught_up_delay = true;
        break;
      }
      case EventIndexerPullOutcome::EventIndexerPullNotReady:
        mark_not_ready("the event server is not ready");
        retry_delay = true;
        break;
      case EventIndexerPullOutcome::EventIndexerPullMismatchedProtocol:
      case EventIndexerPullOutcome::EventIndexerPullProgressConflict:
      case EventIndexerPullOutcome::EventIndexerPullInternalFailure:
        panic("fatal indexer pull outcome {}: {}", result.outcome(),
              result.diagnostic());
      }

      if (!pull_tx_failures(*client)) {
        mark_not_ready(std::string(kLostEventServer));
        reset_event_client();
        retry_delay = true;
      }
    } catch (const x23::XdrCallFailed &e) {
      if (stopping_.load(std::memory_order_acquire)) {
        return;
      }
      panic("event rejected indexer pull RPC: {}", e.what());
    } catch (const x23::XdrBadInput &e) {
      panic("malformed indexer pull reply: {}", e.what());
    } catch (const x23::XdrLengthError &e) {
      panic("malformed indexer pull reply: {}", e.what());
    } catch (const x23::XdrException &e) {
      if (stopping_.load(std::memory_order_acquire)) {
        return;
      }
      warn("indexer pull transport failed: {}", e.what());
      mark_not_ready(std::string(kLostEventServer));
      reset_event_client();
      retry_delay = true;
    } catch (const std::exception &e) {
      panic("internal indexer pull failure: {}", e.what());
    }

    const auto delay =
        caught_up_delay ? options_.caught_up_poll_delay : options_.retry_delay;
    if ((retry_delay || caught_up_delay) && !wait(stop, delay)) {
      return;
    }
  }
}

void
IndexerPullController::mark_caught_up()
{
  {
    std::lock_guard lock(wait_mutex_);
    caught_up_ = true;
    ever_caught_up_ = true;
    not_ready_detail_.clear();
    publish_readiness_locked();
  }
  wake_.notify_all();
}

void
IndexerPullController::mark_serving()
{
  std::lock_guard lock(wait_mutex_);
  serving_ = true;
  publish_readiness_locked();
}

bool
IndexerPullController::caught_up_now()
{
  std::lock_guard lock(wait_mutex_);
  return caught_up_;
}

void
IndexerPullController::mark_behind()
{
  std::lock_guard lock(wait_mutex_);
  caught_up_ = false;
  not_ready_detail_.clear();
  publish_readiness_locked();
}

void
IndexerPullController::mark_not_ready(std::string detail)
{
  CHECK(!detail.empty());
  std::lock_guard lock(wait_mutex_);
  caught_up_ = false;
  not_ready_detail_ = std::move(detail);
  publish_readiness_locked();
}

void
IndexerPullController::publish_readiness_locked()
{
  const bool was_ready = ever_caught_up_ && serving_;
  if (!not_ready_detail_.empty()) {
    Health::instance().set_status(was_ready ? Health::Status::kError
                                            : Health::Status::kStarting,
                                  not_ready_detail_)();
  }
  else if (!ever_caught_up_) {
    Health::instance().set_status(Health::Status::kStarting,
                                  "replaying from the event server")();
  }
  else if (!serving_) {
    Health::instance().set_status(Health::Status::kStarting,
                                  "not serving queries yet")();
  }
  else {
    Health::instance().set_status(Health::Status::kOk)();
  }
}

void
IndexerPullController::fail_event_client()
{
  std::optional<event_indexer_client_t> client;
  {
    std::lock_guard lock(event_client_mutex_);
    client = event_client_;
  }
  if (client) {
    client->__send_call.get()->fail();
  }
}

void
IndexerPullController::reset_event_client()
{
  std::lock_guard lock(event_client_mutex_);
  event_client_.reset();
}

bool
IndexerPullController::wait(std::stop_token stop,
                            std::chrono::milliseconds delay)
{
  std::unique_lock lock(wait_mutex_);
  return !wake_.wait_for(lock, std::move(stop), delay, [] { return false; });
}

} // namespace hogd
