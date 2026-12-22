#pragma once

#include "hogd/hog_exec/runtime/event_server_proxy.h"
#include "hogd/hog_exec/runtime/item/database_proxy.h"
#include "hogd/hog_exec/runtime/item/storage_snapshot_cache.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "transaction.hh"
#include "transaction_trace.hh"
#include "view.hh"
#include "x23/async.h"

namespace hogd {

class View {
public:
  View() = delete;

  // Whether an Ok result carries the trace of query.invocation's frame.
  enum class Traces { kOmitted, kIncluded };

  // The syscalls the view runs read tip-derived values (executing height,
  // network hash, configuration parameters) off `snapshot_cache`, whose tip
  // the caller must have loaded or seeded before calling this. The block
  // timepoint is the exception: the view runs at query.block_timepoint,
  // whatever the cache's BlockExecutionContext says. Checking it against the
  // tip is the caller's job.
  static x23::Async<ExpectedViewResult> run_view_transaction(
      StorageSnapshotCache &snapshot_cache, PerTransactionDatabaseProxy proxy,
      PerTransactionEventServerProxy event_proxy,
      TransactionViewQuery const &query, RuntimeContext &context,
      NondeterministicProposalData ndet, Traces traces);
};

} // namespace hogd
