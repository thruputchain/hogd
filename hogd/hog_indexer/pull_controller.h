#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

#include "hogd/hog_indexer/shared.h"
#include "indexer.hh"

namespace hogd {

class IndexDB;
class RecentTxFailureCache;
struct IndexerOutboxOrigin;

struct IndexerPullControllerOptions {
  std::chrono::milliseconds retry_delay = std::chrono::milliseconds(100);
  // Pause after a caught-up reply before asking again. The event server
  // answers the first caught-up pull at a progress immediately and parks a
  // repeat of it until the next publication, so the re-ask is what arms the
  // park and there is nothing to wait for first. Nonzero only matters against
  // a server that answers every caught-up pull eagerly.
  std::chrono::milliseconds caught_up_poll_delay = std::chrono::milliseconds(0);
};

// Owns the standalone indexer's event connection and durable replay loop.
class IndexerPullController {
public:
  IndexerPullController(std::string event_server_addr, IndexDB &db,
                        RecentTxFailureCache &failure_cache,
                        IndexerPullControllerOptions options = {});
  ~IndexerPullController();

  IndexerPullController(const IndexerPullController &) = delete;
  IndexerPullController &operator=(const IndexerPullController &) = delete;

  void wait_until_caught_up();
  bool wait_until_caught_up_for(std::chrono::milliseconds timeout);
  // The indexer serves queries. It is ready only after this and its first
  // catch-up: protocol/operator.x defines STARTING as "not yet able to serve
  // its role".
  void mark_serving();

private:
  void run(const std::stop_token &stop);
  // Moves the block out of [pulled], leaving its origin.
  static IndexerCommittedBlock decode_block(EventIndexerPulledBlock &pulled);
  bool connect_once();
  bool pull_tx_failures(event_indexer_client_t &client);
  bool initialize_origin_if_needed(const IndexerOutboxOrigin &origin);
  bool wait(std::stop_token stop, std::chrono::milliseconds delay);
  void fail_event_client();
  void mark_caught_up();
  // A pull succeeded but is behind the event server. Lag is not a readiness
  // condition (protocol/docs/rpc-conventions.md), so this does not make a
  // ready indexer not ready.
  void mark_behind();
  // The indexer cannot follow the event server; [detail] says why. The reason
  // stays until a pull succeeds again.
  void mark_not_ready(std::string detail);
  // Publishes the readiness that the state below implies. Caller holds
  // wait_mutex_, so publications from the pull thread and mark_serving() are
  // in state order.
  void publish_readiness_locked();
  // True once this connection has been answered caught up and nothing has
  // since marked it behind or not ready. Such a pull sends its cursor in the
  // CaughtUp state so the server holds it until the next publication.
  bool caught_up_now();
  void reset_event_client();

  std::string event_server_addr_;
  IndexDB &db_;
  RecentTxFailureCache &failure_cache_;
  IndexerPullControllerOptions options_;
  std::mutex event_client_mutex_;
  std::optional<event_indexer_client_t> event_client_;
  std::mutex wait_mutex_;
  std::condition_variable_any wake_;
  bool caught_up_ = false;
  bool ever_caught_up_ = false;
  bool serving_ = false;
  // Why the last pull failed; empty after a successful pull.
  std::string not_ready_detail_;
  std::atomic<bool> stopping_ = false;
  std::jthread thread_;
};

} // namespace hogd
