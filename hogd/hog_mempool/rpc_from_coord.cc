#include "hogd/hog_mempool/rpc_from_coord.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "auth_rpc.hh"
#include "consensus.hh"
#include "coord_sched.hh"
#include "db_sched.hh"
#include "event_rpc.hh"
#include "exec_result.hh"
#include "exec_sched.hh"
#include "header.hh"
#include "hogd/base/async_join.h"
#include "hogd/base/block_id.h"
#include "hogd/base/chunked_vector.h"
#include "hogd/base/coropoll.h"
#include "hogd/base/log.h"
#include "hogd/base/os.h"
#include "hogd/base/time.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/base/xdr_util.h"
#include "hogd/container/merkle/allocator.h"
#include "hogd/container/merkle/hex_array.h"
#include "hogd/container/merkle/merkle_trie.h"
#include "hogd/container/merkle/node.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_mempool/config_hash.h"
#include "hogd/hog_mempool/scheduler.h"
#include "hogd/hog_mempool/shared.h"
#include "hogd/loadgen/ingestion_diagnostics.h"
#include "hogd/xdr/signed_transaction_hash.h"
#include "parallel.hh"
#include "proposal.hh"
#include "proposal_hash.h"
#include "rpc_types.hh"
#include "sched_coord.hh"
#include "sched_event.hh"
#include "sched_gateway.hh"
#include "transaction.hh"
#include "types.hh"
#include "validator.hh"
#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/corosync.h"
#include "x23/dag.h"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {

namespace {

enum class CommitMetricsOutcome { kOk, kBlockNotFound, kConcurrent };

template<typename T>
void
remove_indices(x23::XdrVec<T> &remove_from, const x23::Vec<size_t> &indices)
{
  size_t write_idx = 0;
  size_t num_erased = 0;
  for (size_t read_idx = 0; read_idx < remove_from.size(); read_idx++) {
    if (num_erased < indices.size() && read_idx == indices[num_erased]) {
      // We are erasing this element, so skip it.
      ++num_erased;
    }
    else {
      remove_from[write_idx++] = std::move(remove_from[read_idx]);
    }
  }
  remove_from.resize(write_idx);
}

x23::Async<void>
hash_transactions(const SignedTransactionBatch &txs,
                  TransactionHashBatch &tx_hashes,
                  SignedTransactionHashBatch &signed_tx_hashes)
{
  tx_hashes.resize(txs.size());
  signed_tx_hashes.resize(txs.size());
  const std::vector<ChunkRange> chunks =
      make_chunks(txs.size(), available_parallelism());
  std::vector<x23::Async<void>> handles;
  handles.reserve(chunks.size());
  for (const ChunkRange &chunk : chunks) {
    handles.push_back([](const ChunkRange *chunk,
                         const SignedTransactionBatch &txs,
                         TransactionHashBatch &tx_hashes,
                         SignedTransactionHashBatch &signed_tx_hashes) noexcept
                          -> x23::Async<void> {
      co_await default_coropoll().pool_.bg();
      for (size_t i = chunk->start; i < chunk->end; i++) {
        const SignedTransactionHashes hashes = hash_signed_transaction(txs[i]);
        tx_hashes[i] = hashes.tx_hash;
        signed_tx_hashes[i] = hashes.signed_tx_hash;
      }
      co_return;
    }(&chunk, txs, tx_hashes, signed_tx_hashes));
  }
  co_await AsyncJoin::all(handles);
  co_return;
}

bool
tx_succeeded(const ExecResult &r)
{
  return r == ExecResult::ExecResultTxDeterministicError ||
         r == ExecResult::ExecResultOK ||
         r == ExecResult::ExecResultTxRootFrameReverted;
}

bool
tx_failed(const ExecResult &r)
{
  return !tx_succeeded(r);
}

// Folds the outcomes of two batches of one block's validation. An executor
// failure outranks an invalid transaction: once this node could not complete
// the block's execution, no result from that run shows the block is invalid.
SchedulerValidationOutcome
combine_batch_outcomes(SchedulerValidationOutcome a,
                       SchedulerValidationOutcome b)
{
  if (a == SchedulerValidationOutcome::SchedulerValidationDbFailed ||
      b == SchedulerValidationOutcome::SchedulerValidationDbFailed) {
    return SchedulerValidationOutcome::SchedulerValidationDbFailed;
  }
  if (a == SchedulerValidationOutcome::SchedulerValidationExecutorFailed ||
      b == SchedulerValidationOutcome::SchedulerValidationExecutorFailed) {
    return SchedulerValidationOutcome::SchedulerValidationExecutorFailed;
  }
  if (a == SchedulerValidationOutcome::SchedulerValidationInvalid ||
      b == SchedulerValidationOutcome::SchedulerValidationInvalid) {
    return SchedulerValidationOutcome::SchedulerValidationInvalid;
  }
  CHECK_EQ(a, SchedulerValidationOutcome::SchedulerValidationOK);
  CHECK_EQ(b, SchedulerValidationOutcome::SchedulerValidationOK);
  return SchedulerValidationOutcome::SchedulerValidationOK;
}

SchedulerTransactionStatus
transaction_status_for_exec(const ExecResult result)
{
  switch (result) {
  case ExecResult::ExecResultMalformedTransaction:
  case ExecResult::ExecResultTxValidationFailure:
  case ExecResult::ExecResultFailedGasSponsorship:
    return SchedulerTransactionStatus::SchedulerTransactionDropped;
  default:
    return SchedulerTransactionStatus::SchedulerTransactionRetry;
  }
}

template<typename T>
x23::DagDeps
dag_deps_from_nodes(const x23::Vec<x23::DagNode<T>> &nodes)
{
  x23::DagDeps deps;
  deps.ids.reserve(nodes.size());
  for (const x23::DagNode<T> &node : nodes) {
    deps.ids.push_back(node.id());
  }
  return deps;
}

x23::DagDeps
merge_dag_deps(x23::DagDeps a, const x23::DagDeps &b)
{
  a.ids.reserve(a.ids.size() + b.ids.size());
  a.ids.insert(a.ids.end(), std::make_move_iterator(b.ids.begin()),
               std::make_move_iterator(b.ids.end()));
  return a;
}

// Runs the body of an [x23::Defer] that records metrics.
template<typename F>
void
// NOLINTNEXTLINE(bugprone-exception-escape)
record_metric_cleanup(F &&f) noexcept
{
  std::forward<F>(f)();
}

SchedGatewaySubmitOutcome
submit_outcome_for_auth(AuthErrorCode code)
{
  switch (code) {
  case AuthErrorCode::kAuthSuccess:
    return SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted;
  case AuthErrorCode::kAuthFailed:
    return SchedGatewaySubmitOutcome::SchedGatewaySubmitAuthenticationRejected;
  case AuthErrorCode::kAuthStaleBlockHeight:
    return SchedGatewaySubmitOutcome::SchedGatewaySubmitRetryable;
  case AuthErrorCode::kAuthInternal:
    return SchedGatewaySubmitOutcome::SchedGatewaySubmitInternalError;
  }
  error("Invalid auth error code: {}", static_cast<int>(code));
  return SchedGatewaySubmitOutcome::SchedGatewaySubmitInternalError;
}

} // namespace

void
MempoolCoordinatorRpc::record_submitted_vetted(size_t count)
{
  MempoolMetrics::instance().submitted_vetted_tx_count.increment(count);
}

void
MempoolCoordinatorRpc::record_submitted_unvetted(size_t count)
{
  MempoolMetrics::instance().submitted_unvetted_tx_count.increment(count);
}

void
MempoolCoordinatorRpc::record_nomination_attempt(
    const NominationTelemetry &telemetry)
{
  MempoolMetrics::instance().last_nomination_duration_ms.record(
      mempool_duration_ms(telemetry.duration));
  MempoolMetrics::instance().nomination_duration_seconds.record(
      telemetry.duration);
  MempoolMetrics::instance().nomination_attempt_count.increment();
  if (telemetry.succeeded) {
    MempoolMetrics::instance().nomination_success_count.increment();
  }
  else {
    MempoolMetrics::instance().nomination_error_count.increment();
  }
  MempoolMetrics::instance().nomination_scheduled_tx_count.increment(
      telemetry.scheduled_tx_count);
  MempoolMetrics::instance().nomination_nominated_tx_count.increment(
      telemetry.nominated_tx_count);
  MempoolMetrics::instance().nomination_failed_tx_count.increment(
      telemetry.failed_tx_count);
}

void
MempoolCoordinatorRpc::record_validation_attempt(
    SchedulerValidationOutcome outcome, double duration, size_t tx_count)
{
  MempoolMetrics::instance().last_validation_duration_ms.record(
      mempool_duration_ms(duration));
  MempoolMetrics::instance().validation_duration_seconds.record(duration);
  MempoolMetrics::instance().validation_attempt_count.increment();
  MempoolMetrics::instance().validation_tx_count.increment(tx_count);
  switch (outcome) {
  case SchedulerValidationOutcome::SchedulerValidationOK:
    MempoolMetrics::instance().validation_ok_count.increment();
    break;
  case SchedulerValidationOutcome::SchedulerValidationInvalid:
    MempoolMetrics::instance().validation_invalid_count.increment();
    break;
  case SchedulerValidationOutcome::SchedulerValidationTooLateToValidate:
    MempoolMetrics::instance().validation_too_late_count.increment();
    break;
  case SchedulerValidationOutcome::SchedulerValidationMissingTxs:
    MempoolMetrics::instance().validation_missing_txs_count.increment();
    break;
  case SchedulerValidationOutcome::SchedulerValidationUnknownParentBlock:
    MempoolMetrics::instance().validation_unknown_parent_count.increment();
    break;
  case SchedulerValidationOutcome::SchedulerValidationDbFailed:
    MempoolMetrics::instance().validation_db_failed_count.increment();
    break;
  case SchedulerValidationOutcome::SchedulerValidationExecutorFailed:
    MempoolMetrics::instance().validation_executor_failed_count.increment();
    break;
  case SchedulerValidationOutcome::SchedulerValidationMalformed:
    MempoolMetrics::instance().validation_malformed_count.increment();
    break;
  }
}

x23::Async<void>
MempoolCoordinatorRpc::schedulercoord_submit_unvetted(
    ParallelSignedTransactionBatch batch)
{
  IngestionInterval ingestion_interval("submit_coordinator", true);
  if (!ready()) {
    co_return;
  }
  ElapsedTimer timer;
  x23::Defer record_duration([&] {
    record_metric_cleanup([&] {
      const double elapsed = timer.elapsed();
      MempoolMetrics::instance().last_submit_unvetted_duration_ms.record(
          mempool_duration_ms(elapsed));
      MempoolMetrics::instance().submit_unvetted_duration_seconds.record(
          elapsed);
    });
  });
  if (scheduler_->size() >= mempool_tx_size_limit_) {
    MempoolMetrics::instance().rejected_capacity_rpc_count.increment();
    info(
        "submit_unvetted rejected txs as the mempool has too many pending txs");
    co_return;
  }
  co_await submit_unvetted(std::move(batch));
  co_return;
}

x23::Async<SchedGatewaySubmitBatchResult>
MempoolCoordinatorRpc::submit_unvetted_with_outcomes(
    ParallelSignedTransactionBatch batch)
{
  IngestionInterval ingestion_interval("submit_gateway", true);
  ElapsedTimer timer;
  x23::Defer record_duration([&] {
    record_metric_cleanup([&] {
      const double elapsed = timer.elapsed();
      MempoolMetrics::instance().last_submit_unvetted_duration_ms.record(
          mempool_duration_ms(elapsed));
      MempoolMetrics::instance().submit_unvetted_duration_seconds.record(
          elapsed);
    });
  });
  co_return co_await submit_unvetted(std::move(batch));
}

namespace {

// Each call writes one disjoint slice. Failed RPCs leave it at kAuthInternal.
x23::Async<void>
verify_auth_rpc(auth_sched_client_t &client,
                std::variant<BlockHeight, SnapshotAuthParent> parent,
                x23::span<const SignedTransaction> part,
                AuthErrorCodeBatch &results, size_t start)
{
  if (const auto *id = std::get_if<SnapshotAuthParent>(&parent)) {
    AuthMempool1::try_client auth{client.__send_call};
    auto verified =
        co_await auth.authmempool_verify_snapshot_transactions(*id, part);
    if (verified && verified->size() == part.size())
      std::ranges::copy(*verified, results.begin() + start);
    co_return;
  }
  const auto height = std::get<BlockHeight>(parent);
  const AuthErrorCodeBatch verified =
      co_await client.authmempool_verify_transactions(height, part);
  CHECK_EQ(verified.size(), part.size());
  std::ranges::copy(verified, results.begin() + start);
}

} // namespace

x23::Async<AuthErrorCodeBatch>
MempoolCoordinatorRpc::verify_in_auth_rpcs(
    std::variant<BlockHeight, SnapshotAuthParent> parent,
    const SignedTransactionBatch &txs)
{
  // Every call writes its slots; a slot left unwritten fails closed.
  AuthErrorCodeBatch results;
  results.resize(txs.size(), AuthErrorCode::kAuthInternal);
  const size_t rpcs = (txs.size() + kAuthRpcTxs - 1) / kAuthRpcTxs;
  std::vector<x23::Async<void>> calls;
  calls.reserve(rpcs);
  for (size_t r = 0; r < rpcs; r++) {
    const size_t start = r * kAuthRpcTxs;
    const size_t end = std::min(start + kAuthRpcTxs, txs.size());
    calls.push_back(
        verify_auth_rpc(*auth_clients_[r % auth_clients_.size()], parent,
                        x23::span<const SignedTransaction>(txs.data() + start,
                                                           end - start),
                        results, start));
  }
  co_await AsyncJoin::all(calls);
  co_return results;
}

x23::Async<AuthErrorCodeBatch>
MempoolCoordinatorRpc::verify_submission(const SignedTransactionBatch &txs,
                                         InstrumentedCoroGuard &commit_guard)
{
  auto pending = std::make_shared<SubmissionAuth>();
  for (size_t i = 0; i < txs.size(); i++) {
    const ContractAddress &account = txs[i].tx.invocation.invoked_address;
    pending->accounts[account].push_back(i);
    pending->dirty.insert(account);
  }

  AuthErrorCodeBatch results;
  results.resize(txs.size());

  co_await commit_guard(commit_lock_);

  std::erase_if(submission_auth_,
                [](const std::weak_ptr<SubmissionAuth> &entry) {
                  return entry.expired();
                });
  submission_auth_.push_back(pending);
  bool repeated_auth = false;
  BlockHeight verify_height = scheduler_->current_block();
  while (true) {
    const BlockHeight height = scheduler_->current_block();
    // Wait for the [auth_data_changed()] callback to complete for [height].
    if (auth_data_height_.load() < height) {
      commit_guard.reset();
      co_await wait_for_block_commit(height);
      co_await commit_guard(commit_lock_);
      continue;
    }

    // The authentication server cannot authenticate txs against an older block
    // height--it returns [AuthErrorCode::kAuthStaleBlockHeight] in this case.
    if (verify_height != height) {
      for (size_t i = 0; i < results.size(); i++) {
        if (results[i] == AuthErrorCode::kAuthStaleBlockHeight) {
          pending->dirty.insert(txs[i].tx.invocation.invoked_address);
        }
      }
    }
    if (pending->dirty.empty()) {
      co_return results;
    }

    std::unordered_set<ContractAddress, SipHash24Hasher> dirty =
        std::exchange(pending->dirty, {});
    verify_height = height;
    commit_guard.reset();

    SignedTransactionBatch retry_txs;
    x23::Vec<size_t> indices;
    for (const ContractAddress &account : dirty) {
      for (size_t i : pending->accounts.at(account)) {
        retry_txs.push_back(txs[i]);
        indices.push_back(i);
      }
    }
    if (submission_auth_test_hook_) {
      co_await submission_auth_test_hook_(verify_height, retry_txs,
                                          /*after_auth=*/false);
    }
    ElapsedTimer auth_timer;
    if (repeated_auth)
      MempoolMetrics::instance().ingestion_auth_retry_count.increment();
    repeated_auth = true;
    const AuthErrorCodeBatch verified =
        co_await verify_in_auth_rpcs(verify_height, retry_txs);
    MempoolMetrics::instance().ingestion_auth_rpc_seconds.record(
        auth_timer.elapsed());
    if (submission_auth_test_hook_) {
      co_await submission_auth_test_hook_(verify_height, retry_txs,
                                          /*after_auth=*/true);
    }
    for (size_t i = 0; i < indices.size(); i++) {
      results[indices[i]] = verified[i];
    }
    // Changes during this RPC remain in [pending->dirty] for the next pass.
    co_await commit_guard(commit_lock_);
  }
}

x23::Async<SchedGatewaySubmitBatchResult>
MempoolCoordinatorRpc::submit_unvetted(ParallelSignedTransactionBatch batch)
{
  auto txs = std::make_shared<SignedTransactionBatch>();
  auto original_indices = std::make_shared<x23::Vec<size_t>>();
  bool malformed = false;
  auto outcomes = std::make_shared<SchedGatewaySubmitOutcomeBatch>();
  auto tx_hashes = std::make_shared<TransactionHashBatch>();
  auto signed_tx_hashes = std::make_shared<SignedTransactionHashBatch>();
  auto commit_guard = std::make_shared<InstrumentedCoroGuard>(
      MempoolMetrics::instance().ingestion_commit_lock_wait_seconds,
      MempoolMetrics::instance().ingestion_commit_lock_hold_seconds);
  x23::Dag submit_dag("schedulercoord_submit_unvetted", default_threadpool());

  auto decode_node =
      submit_dag.async<void>("decode batch", [&]() -> x23::Async<void> {
        // Not [mempool_tx_size_limit_]: [enforce capacity] below admits an
        // over-capacity batch up to the free slots rather than dropping it.
        if (!(co_await parallel_batch_to_t(batch, *txs, kNoBatchSizeLimit))) {
          MempoolMetrics::instance()
              .rejected_malformed_unvetted_rpc_count.increment();
          info("submit_unvetted rejected malformed transaction batch");
          malformed = true;
          submit_dag.fail(x23::DagFailureKind::Cancelled, "decode batch");
          co_return;
        }
        record_submitted_unvetted(txs->size());
        outcomes->resize(txs->size());
        std::fill(outcomes->begin(), outcomes->end(),
                  SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
        original_indices->reserve(txs->size());
        for (size_t i = 0; i < txs->size(); i++) {
          original_indices->push_back(i);
        }
        co_return;
      });

  auto ready_node = submit_dag.async<void>(
      "check readiness", submit_dag.after(decode_node),
      [&]() -> x23::Async<void> {
        if (!ready()) {
          std::fill(outcomes->begin(), outcomes->end(),
                    SchedGatewaySubmitOutcome::SchedGatewaySubmitRetryable);
          submit_dag.fail(x23::DagFailureKind::Cancelled, "check readiness");
        }
        co_return;
      });

  auto hash_node = submit_dag.async<void>(
      "hash transactions", submit_dag.after(decode_node),
      [&, tx_hashes, signed_tx_hashes]() -> x23::Async<void> {
        co_await hash_transactions(*txs, *tx_hashes, *signed_tx_hashes);
      });

  auto verify_node = submit_dag.async<AuthErrorCodeBatch>(
      "verify transactions", submit_dag.after(ready_node, hash_node),
      [&]() -> x23::Async<AuthErrorCodeBatch> {
        co_return co_await verify_submission(*txs, *commit_guard);
      });

  auto prune_node = submit_dag.async<void>(
      "prune auth failures", submit_dag.after(verify_node),
      [&]() -> x23::Async<void> {
        const AuthErrorCodeBatch &auth_ret = verify_node.get();
        // Auth is a trusted component and must return exactly one result per
        // submitted transaction; otherwise we cannot attribute auth results to
        // transactions and must not admit the batch.
        CHECK_EQ(auth_ret.size(), txs->size());
        SignedTransactionBatch authenticated_txs;
        x23::Vec<size_t> authenticated_indices;
        TransactionHashBatch authenticated_hashes;
        SignedTransactionHashBatch authenticated_signed_hashes;
        authenticated_txs.reserve(txs->size());
        authenticated_indices.reserve(txs->size());
        authenticated_hashes.reserve(txs->size());
        authenticated_signed_hashes.reserve(txs->size());
        size_t num_auth_failures = 0;
        for (size_t i = 0; i < auth_ret.size(); i++) {
          const AuthErrorCode &code = auth_ret[i];
          const size_t original_idx = (*original_indices)[i];
          const SchedGatewaySubmitOutcome outcome =
              submit_outcome_for_auth(code);
          if (outcome ==
              SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted) {
            authenticated_txs.push_back(std::move((*txs)[i]));
            authenticated_indices.push_back(original_idx);
            authenticated_hashes.push_back((*tx_hashes)[i]);
            authenticated_signed_hashes.push_back((*signed_tx_hashes)[i]);
          }
          else {
            (*outcomes)[original_idx] = outcome;
            num_auth_failures++;
          }
        }
        MempoolMetrics::instance().auth_failed_tx_count.increment(
            num_auth_failures);
        *txs = std::move(authenticated_txs);
        *original_indices = std::move(authenticated_indices);
        *tx_hashes = std::move(authenticated_hashes);
        *signed_tx_hashes = std::move(authenticated_signed_hashes);
        co_return;
      });

  auto capacity_node = submit_dag.async<void>(
      "enforce capacity", submit_dag.after(prune_node),
      [&]() -> x23::Async<void> {
        // Authentication must run first: a bad signing of a body that is
        // already pending is still rejected, while an authenticated duplicate
        // remains admitted without consuming another capacity slot.
        const ssize_t scheduler_size = scheduler_->size();
        const bool already_full = scheduler_size >= mempool_tx_size_limit_;
        size_t num_slots_left =
            already_full
                ? 0
                : static_cast<size_t>(mempool_tx_size_limit_ - scheduler_size);

        // If every authenticated entry fits even when they are all distinct,
        // there is no need to identify duplicates here. [add_txs()] already
        // deduplicates while adding the batch, and the scheduler can grow by
        // at most [txs->size()]. Besides avoiding unnecessary account-bucket
        // lookups, this leaves the parallel hashes above as the only hashes of
        // these transaction bodies.
        if (num_slots_left >= txs->size()) {
          co_return;
        }

        SignedTransactionBatch capacity_txs;
        x23::Vec<size_t> capacity_indices;
        TransactionHashBatch capacity_hashes;
        SignedTransactionHashBatch capacity_signed_hashes;
        capacity_txs.reserve(txs->size());
        capacity_indices.reserve(txs->size());
        capacity_hashes.reserve(txs->size());
        capacity_signed_hashes.reserve(txs->size());
        std::unordered_set<TransactionHash, SipHash24Hasher>
            selected_new_hashes;
        size_t num_discarded = 0;
        for (size_t i = 0; i < txs->size(); i++) {
          const TransactionHash &tx_hash = (*tx_hashes)[i];
          const bool already_pending =
              selected_new_hashes.contains(tx_hash) ||
              scheduler_->is_pending((*txs)[i], tx_hash);
          if (already_pending || num_slots_left > 0) {
            // Keep an already-pending duplicate in both vectors so they remain
            // aligned and [add_txs()] can report it as admitted. It does not
            // consume another capacity slot or get enqueued again.
            if (!already_pending) {
              num_slots_left--;
              selected_new_hashes.insert(tx_hash);
            }
            capacity_txs.push_back(std::move((*txs)[i]));
            capacity_indices.push_back((*original_indices)[i]);
            capacity_hashes.push_back(tx_hash);
            capacity_signed_hashes.push_back((*signed_tx_hashes)[i]);
          }
          else {
            (*outcomes)[(*original_indices)[i]] =
                SchedGatewaySubmitOutcome::SchedGatewaySubmitRetryable;

            scheduler_->record_transaction_outcome(
                tx_hash,
                /*status=*/
                SchedulerTransactionStatus::SchedulerTransactionRetry,
                scheduler_->current_block(),
                /*error_source=*/
                SchedulerTransactionErrorSource::
                    SchedulerTransactionErrorScheduler,
                /*error_code=*/
                static_cast<int32_t>(
                    SchedulerErrorCode::SchedulerErrorCapacity));
            num_discarded++;
          }
        }

        if (num_discarded > 0) {
          if (already_full) {
            MempoolMetrics::instance().rejected_capacity_rpc_count.increment();
            info("submit_unvetted rejected new txs as the mempool has too many "
                 "pending txs");
          }
          else {
            MempoolMetrics::instance().discarded_capacity_tx_count.increment(
                num_discarded);
          }
        }
        *txs = std::move(capacity_txs);
        *original_indices = std::move(capacity_indices);
        *tx_hashes = std::move(capacity_hashes);
        *signed_tx_hashes = std::move(capacity_signed_hashes);
        co_return;
      });

  auto add_node = submit_dag.async<void>(
      "add txs", submit_dag.after(capacity_node),
      [&, commit_guard, original_indices, outcomes]() -> x23::Async<void> {
        // Careful: it is tempting to overlap the overhead of
        // [authmempool_verify_transactions()] with that of
        // [scheduler_->add_txs()] (and then after remove any unverified txs
        // from the scheduler). But this would make the txs visible to
        // nominate() and validate() before the txs have been verified.
        const SchedGatewaySubmitOutcomeBatch add_outcomes =
            co_await scheduler_->add_txs(
                *txs, *tx_hashes, *signed_tx_hashes,
                Scheduler::CachedVariant::kSubmitUnvetted);
        CHECK_EQ(add_outcomes.size(), txs->size());
        CHECK_EQ(original_indices->size(), txs->size());
        SignedTransactionBatch admitted_txs;
        admitted_txs.reserve(txs->size());
        for (size_t i = 0; i < add_outcomes.size(); i++) {
          const SchedGatewaySubmitOutcome outcome = add_outcomes[i];
          (*outcomes)[(*original_indices)[i]] = outcome;
          if (outcome ==
              SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted) {
            admitted_txs.push_back(std::move((*txs)[i]));
          }
        }
        *txs = std::move(admitted_txs);
        MempoolMetrics::instance().accepted_unvetted_tx_count.increment(
            txs->size());
        // [commit_guard] is a smart pointer that has a [reset()] method just
        // like [x23::CoroGuard]. clang-tidy prefers that we dereference
        // [commit_guard] with [*] below rather than write
        // [commit_guard->reset()], just so that this is more readable.
        (*commit_guard).reset();
        co_return;
      });

  submit_dag.async<void>(
      "launch vetted notify", submit_dag.after(add_node),
      [&, txs]() -> x23::Async<void> {
        pending_detached_coroutines_.fetch_add(1, std::memory_order_acquire);
        [](MempoolCoordinatorRpc &coord,
           std::shared_ptr<SignedTransactionBatch> txs) -> x23::Detached {
          // We serialize and send the response in a detached coroutine so that
          // the admission RPC does not wait on the coordinator notification.
          ParallelBatch response;
          if (auto status = co_await t_to_parallel_batch(*txs, response);
              !status) {
            error("failed to encode vetted transactions: {}", status.error());
            coord.pending_detached_coroutines_.fetch_sub(
                1, std::memory_order_release);
            co_return;
          }
          co_await coord.coord_client_->coordscheduler_notify_vetted(response);
          coord.pending_detached_coroutines_.fetch_sub(
              1, std::memory_order_release);
        }(*this, txs);
        co_return;
      });

  co_await submit_dag.run();
  if (!submit_dag.ok() && submit_dag.failure().exception) {
    std::rethrow_exception(submit_dag.failure().exception);
  }
  if (const char *dot_dir = std::getenv("MEMPOOL_DAG_DOT_DIR");
      dot_dir != nullptr && *dot_dir != '\0') {
    static std::atomic<size_t> dot_counter{0};
    const size_t dot_idx = dot_counter.fetch_add(1, std::memory_order_relaxed);
    const std::filesystem::path dot_path =
        std::filesystem::path(dot_dir) /
        ("mempool_submit_unvetted_" + std::to_string(dot_idx) + ".dot");
    std::ofstream graph_dot(dot_path, std::ios::out | std::ios::trunc);
    graph_dot << submit_dag.dot();
  }
  if (malformed) {
    co_return SchedGatewaySubmitBatchResult(
        SchedGatewaySubmitBatchOutcome::SchedGatewaySubmitBatchMalformed);
  }
  SchedGatewaySubmitBatchResult result(
      SchedGatewaySubmitBatchOutcome::SchedGatewaySubmitBatchOK);
  result.outcomes() = std::move(*outcomes);
  co_return result;
}

x23::Async<void>
MempoolCoordinatorRpc::schedulercoord_submit_vetted(
    ValidatorID validator_id, ParallelSignedTransactionBatch batch)
{
  // Catch-up submits before the runtime is ready; dropping the batch would
  // fail its validation on missing transactions, so wait as proposal does.
  co_await startup_.wait_for(StartupPhase::kReady);
  ElapsedTimer timer;
  x23::Defer record_duration([&] {
    record_metric_cleanup([&] {
      const double elapsed = timer.elapsed();
      MempoolMetrics::instance().last_submit_vetted_duration_ms.record(
          mempool_duration_ms(elapsed));
      MempoolMetrics::instance().submit_vetted_duration_seconds.record(elapsed);
    });
  });

  // We deliberately do not discard *vetted* txs even if the mempool is at
  // capacity because we want to avoid this deadlock:
  // 1. The mempool receives a block to validate.
  // 2. The mempool is missing txs from that block, so it requests them from the
  //    coordinator.
  // 3. The coordinator sends the requested txs to the mempool via this current
  //    RPC call ([schedulercoord_submit_vetted()]).
  // 4. If the mempool is at capacity and we were to check for that here, the
  //    mempool would drop the txs.
  // 5. Now the block can never be validated by this mempool because the
  //    requested txs are never enqueued in the mempool. Note that if the
  //    validated block becomes committed on other nodes, this mempool will
  //    never be able to advance to future blocks in the chain. And furthermore,
  //    this mempool will never be asked to nominate a block, so it will be
  //    unable to process and erase the currently enqueued txs, so it will never
  //    free up capacity.
  auto txs = std::make_shared<SignedTransactionBatch>();
  auto tx_hashes = std::make_shared<TransactionHashBatch>();
  auto signed_tx_hashes = std::make_shared<SignedTransactionHashBatch>();
  auto commit_guard = std::make_shared<InstrumentedCoroGuard>(
      MempoolMetrics::instance().ingestion_commit_lock_wait_seconds,
      MempoolMetrics::instance().ingestion_commit_lock_hold_seconds);
  std::vector<Repair> rejected;
  x23::Dag submit_dag("schedulercoord_submit_vetted", default_threadpool());

  auto decode_node =
      submit_dag.async<void>("decode batch", [&]() -> x23::Async<void> {
        // Not [mempool_tx_size_limit_]: [enforce capacity] below admits an
        // over-capacity batch up to the free slots rather than dropping it.
        if (!(co_await parallel_batch_to_t(batch, *txs, kNoBatchSizeLimit))) {
          MempoolMetrics::instance()
              .rejected_malformed_vetted_rpc_count.increment();
          info("submit_vetted rejected malformed transaction batch");
          submit_dag.fail(x23::DagFailureKind::Cancelled, "decode batch");
          co_return;
        }
        record_submitted_vetted(txs->size());
        co_return;
      });

  auto hash_node = submit_dag.async<void>(
      "hash transactions", submit_dag.after(decode_node),
      [&, tx_hashes, signed_tx_hashes]() -> x23::Async<void> {
        co_await hash_transactions(*txs, *tx_hashes, *signed_tx_hashes);
      });

  auto verify_node = submit_dag.async<AuthErrorCodeBatch>(
      "verify transactions", submit_dag.after(hash_node),
      [&]() -> x23::Async<AuthErrorCodeBatch> {
        co_return co_await verify_submission(*txs, *commit_guard);
      });

  auto prune_node = submit_dag.async<void>(
      "prune auth failures", submit_dag.after(verify_node),
      [&]() -> x23::Async<void> {
        const AuthErrorCodeBatch &auth_ret = verify_node.get();
        CHECK_EQ(auth_ret.size(), txs->size());
        x23::Vec<size_t> to_remove_indices;
        for (size_t i = 0; i < auth_ret.size(); i++) {
          const AuthErrorCode &code = auth_ret[i];
          if (code == AuthErrorCode::kAuthFailed) {
            rejected.push_back({(*signed_tx_hashes)[i], (*tx_hashes)[i],
                                std::move((*txs)[i])});
          }
          if (code != AuthErrorCode::kAuthSuccess) {
            to_remove_indices.push_back(i);
          }
        }
        MempoolMetrics::instance().auth_failed_tx_count.increment(
            to_remove_indices.size());
        if (!to_remove_indices.empty()) {
          remove_indices(/*remove_from=*/*txs, /*indices=*/to_remove_indices);
          remove_indices(/*remove_from=*/*tx_hashes,
                         /*indices=*/to_remove_indices);
          remove_indices(/*remove_from=*/*signed_tx_hashes,
                         /*indices=*/to_remove_indices);
        }
        co_return;
      });

  submit_dag.async<void>(
      "add txs", submit_dag.after(prune_node),
      [&, commit_guard]() -> x23::Async<void> {
        // The coordinator supplies vetted txs in the encodings a block under
        // validation executes, so they replace other encodings of their
        // bodies.
        co_await scheduler_->add_txs(*txs, *tx_hashes, *signed_tx_hashes,
                                     Scheduler::CachedVariant::kSubmitVetted);
        MempoolMetrics::instance().accepted_vetted_tx_count.increment(
            txs->size());
        // [commit_guard] is a smart pointer that has a [reset()] method just
        // like [x23::CoroGuard]. clang-tidy prefers that we dereference
        // [commit_guard] with [*] below rather than write
        // [commit_guard->reset()], just so that this is more readable.
        (*commit_guard).reset();
        co_return;
      });

  co_await submit_dag.run();
  if (!submit_dag.ok() && submit_dag.failure().exception) {
    std::rethrow_exception(submit_dag.failure().exception);
  }
  if (!rejected.empty()) {
    // Admission has released commit_lock_ before we enter the validation gate.
    co_await repair_snapshot_transactions(rejected);
  }
  if (const char *dot_dir = std::getenv("MEMPOOL_DAG_DOT_DIR");
      dot_dir != nullptr && *dot_dir != '\0') {
    static std::atomic<size_t> dot_counter{0};
    const size_t dot_idx = dot_counter.fetch_add(1, std::memory_order_relaxed);
    const std::filesystem::path dot_path =
        std::filesystem::path(dot_dir) /
        ("mempool_submit_vetted_" + std::to_string(dot_idx) + ".dot");
    std::ofstream graph_dot(dot_path, std::ios::out | std::ios::trunc);
    graph_dot << submit_dag.dot();
  }
  co_return;
}

x23::Async<void>
MempoolCoordinatorRpc::repair_snapshot_transactions(
    const std::vector<Repair> &rejected)
{
  co_await enter_validation_gate();
  x23::Defer release([this] { decrement_num_validations_in_progress(); });

  // Vetted submission carries no parent ID. Match only signed hashes that
  // validation explicitly requested on a still-live parent.
  std::vector<PendingBlock *> parents;
  {
    x23::CoroGuard guard;
    co_await guard(pending_blocks_lock_);
    for (auto &[_, block] : pending_blocks_) {
      if (!block.repairs.empty())
        parents.push_back(&block);
    }
  }

  for (auto *block : parents) {
    std::vector<const Repair *> requested;
    {
      x23::CoroGuard guard;
      co_await guard(pending_blocks_lock_);
      for (const auto &tx : rejected) {
        auto it = block->repairs.find(tx.signed_hash);
        if (it != block->repairs.end() && !it->second)
          requested.push_back(&tx);
      }
    }
    if (requested.empty())
      continue;

    const auto path =
        co_await pending_path(block->block_id, last_committed_block_.id);
    Scheduler::AuthChecks checks;
    for (const auto *ancestor : path)
      checks.include(ancestor->auth_writes);
    std::erase_if(requested, [&](const Repair *repair) {
      return !checks.changed_accounts.contains(
          repair->tx.tx.invocation.invoked_address);
    });
    if (requested.empty())
      continue;
    SignedTransactionBatch txs;
    for (const auto *repair : requested)
      txs.push_back(repair->tx);
    const SnapshotAuthParent parent{.tip = last_committed_block_.id,
                                    .parent = block->block_id,
                                    .tip_height = scheduler_->current_block()};
    auto codes = co_await verify_in_auth_rpcs(parent, txs);
    x23::CoroGuard guard;
    co_await guard(pending_blocks_lock_);
    for (size_t i = 0; i < codes.size(); ++i) {
      if (codes[i] == AuthErrorCode::kAuthSuccess) {
        block->repairs.at(requested[i]->signed_hash) =
            std::make_shared<Repair>(*requested[i]);
      }
    }
  }
}

// x23's send_call serializes its arguments before it first suspends, so a
// forwarder may return the client's Async without awaiting it, even when it
// takes parameters by value.
x23::Async<DbSchedResult>
MempoolCoordinatorRpc::create_snapshot(BlockID prev_block_id, BlockID block_id,
                                       BlockExecutionMode mode)
{
  return db_sched_client_->dbsched_create_snapshot(prev_block_id, block_id,
                                                   mode);
}

x23::Async<RPCError>
MempoolCoordinatorRpc::eventsched_open_block(BlockID block_id)
{
  return event_sched_client_->eventsched_open_block(block_id);
}

x23::Async<DbSchedResult>
MempoolCoordinatorRpc::abandon_snapshot(BlockID block_id)
{
  return db_sched_client_->dbsched_abandon_snapshot(block_id);
}

x23::Async<RPCError>
MempoolCoordinatorRpc::eventsched_abandon_block(BlockID block_id)
{
  return event_sched_client_->eventsched_abandon_block(block_id);
}

x23::Async<DbBlockResult>
MempoolCoordinatorRpc::close_snapshot(PendingBlock &block)
{
  DbSched1::try_client db{db_sched_client_->__send_call};
  auto result = co_await db.dbsched_close_snapshot_with_auth(block.block_id);
  if (!result)
    co_return DbBlockResult(DbSchedResult::DbSchedResultError);
  block.auth_writes = std::move(result->accounts);
  co_return std::move(result->closed);
}

x23::Async<RPCError>
MempoolCoordinatorRpc::eventsched_commit_block(BlockID block_id,
                                               const ConsensusValue &value)
{
  return event_sched_client_->eventsched_commit_block(block_id, value);
}

x23::Async<EventBlockResult>
MempoolCoordinatorRpc::eventsched_close_block(BlockID block_id,
                                              BlockHeight block_height)
{
  return event_sched_client_->eventsched_close_block(block_id, block_height);
}

x23::Async<DbBlockResult>
MempoolCoordinatorRpc::commit_snapshot(BlockID block_id, ConsensusValue value)
{
  return db_sched_client_->dbsched_commit_snapshot(block_id, value);
}

x23::Async<void>
MempoolCoordinatorRpc::finish_block(BlockID block_id, size_t executor_idx)
{
  auto r = co_await one_client_per_executor()[executor_idx]
               .executorsched_finish_block(block_id);
  CHECK_EQ(r, ExecResult::ExecResultOK);
  co_return;
}

x23::Vec<x23::DagNode<void>>
MempoolCoordinatorRpc::add_finish_all_executors_nodes(
    x23::Dag &dag, const PendingBlock &cache, const x23::DagDeps &deps,
    const x23::Vec<x23::DagCleanup> &cleanups)
{
  CHECK_EQ(cleanups.size(), one_client_per_executor().size());
  x23::Vec<x23::DagNode<void>> nodes;
  nodes.reserve(one_client_per_executor().size());
  for (size_t i = 0; i < one_client_per_executor().size(); i++) {
    nodes.push_back(
        dag.async<void>("finish executor", deps, [&, i]() -> x23::Async<void> {
          co_await finish_block(cache.block_id,
                                /*executor_idx=*/i);
          cleanups[i].disarm();
          co_return;
        }));
  }
  return nodes;
}

std::optional<SHA256Hash>
MempoolCoordinatorRpc::try_get_txset_hash(
    const x23::XdrVec<TransactionHash> &hashes)
{
  MerkleTriePrefix trie(/*allocator_type=*/Allocator<Node>::Type::kBump);
  WorkerPool &worker_pool = WorkerPool::get_default_pool();
  const size_t num_threads = available_parallelism();
  const std::vector<ChunkRange> chunks =
      make_chunks(hashes.size(), num_threads);

  std::atomic<bool> duplicate_hash{false};
  // JobScope joins every submitted insertion job before `trie` and `hashes`
  // can leave scope, even if a later submit() throws mid-loop. Without it, an
  // allocation failure while queuing a chunk would let this frame unwind while
  // an earlier worker still holds `&trie`, producing a use-after-return.
  {
    WorkerPool::JobScope scope(worker_pool);
    scope.reserve(chunks.size());
    for (const ChunkRange &chunk : chunks) {
      scope.submit([chunk, &trie, &hashes, &duplicate_hash] {
        for (size_t j = chunk.start; j < chunk.end; j++) {
          // We add each tx hash to the Merkle trie as a key with an empty
          // value. So in essence, we are using the Merkle trie as a set.
          //
          // The set insertion is itself the uniqueness check: a repeated hash
          // is the one input the trie rejects, so we report it to the caller
          // instead of running a separate dedup pass over [hashes].
          if (!trie.insert(HexArray(hashes[j]), std::span<const std::byte>())) {
            duplicate_hash.store(true, std::memory_order_relaxed);
            return;
          }
        }
      });
    }
    scope.wait();
  }
  if (duplicate_hash.load(std::memory_order_relaxed)) {
    return std::nullopt;
  }
  trie.generate_all_hashes(num_threads);
  return trie.get_root_hash();
}

SHA256Hash
MempoolCoordinatorRpc::get_txset_hash(
    const x23::XdrVec<TransactionHash> &hashes)
{
  const std::optional<SHA256Hash> txset_hash = try_get_txset_hash(hashes);
  // Callers of this overload hash a txset this node built itself, which the
  // mempool has already deduplicated. Use [try_get_txset_hash()] for hashes
  // that came off the wire.
  CHECK(txset_hash.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  return *txset_hash;
}

x23::Async<void>
MempoolCoordinatorRpc::propose_batch(
    BlockID block_id, x23::span<const SignedTransaction> txs,
    x23::XdrVec<NondeterministicProposalData> &transaction_nominations,
    x23::span<ExecResult> ret_chunk, size_t executor_idx)
{
  ExecProposeBatchResult res =
      co_await exec_clients_[executor_idx].executorsched_propose_batch(block_id,
                                                                       txs);
  if (propose_batch_result_test_hook_) {
    propose_batch_result_test_hook_(res);
  }
  CHECK_EQ(res.size(), txs.size());
  // Record nomination metadata for txs that succeeded on the executor and mark
  // the per-tx status in [ret_chunk] so upstream callers can rebuild summaries.
  for (size_t i = 0; i < res.size(); i++) {
    const ExecProposeResult &result = res[i];
    CHECK(result.result() != ExecResult::ExecResultUnrecoverable);
    ret_chunk[i] = result.result();
    if (tx_succeeded(ret_chunk[i])) {
      transaction_nominations.push_back(result.proposal_data());
    }
  }
}

// This function spawns a coroutine and sends [txs] to the executors. The
// coroutine splits [txs] into smaller chunks so that (1) the smaller chunks can
// be multiplexed across multiple TCP connections and (2) the executor can begin
// executing txs without having to wait for *all* txs to arrive first.
x23::Async<void>
MempoolCoordinatorRpc::multiplex_large_chunk_across_executors(
    BlockID block_id, x23::span<const SignedTransaction> txs,
    x23::Vec<x23::XdrVec<NondeterministicProposalData>> &nomination_chunks,
    x23::span<ExecResult> ret)
{
  co_await default_coropoll().pool_.bg();

  const std::vector<ChunkRange> chunks =
      make_chunks_for_max_size(txs.size(), kChunkSize);

  x23::Vec<x23::Async<void>> handles;
  handles.reserve(chunks.size());

  nomination_chunks.resize(chunks.size(), {});
  CHECK_EQ(ret.size(), txs.size());

  // Each iteration in this loop creates a small chunk and sends it to the
  // executor via [propose_batch()].
  for (size_t i = 0; i < chunks.size(); i++) {
    const ChunkRange &chunk = chunks[i];
    x23::span<const SignedTransaction> tx_chunk(txs.begin() + chunk.start,
                                                txs.begin() + chunk.end);
    x23::span<ExecResult> ret_chunk(ret.begin() + chunk.start,
                                    ret.begin() + chunk.end);

    // We multiplex the small chunks across multiple TCP connections and
    // multiple executors by setting the [executor_idx] to [i %
    // exec_clients_.size()].
    handles.push_back(propose_batch(block_id, tx_chunk, nomination_chunks[i],
                                    ret_chunk,
                                    /*executor_idx=*/i % exec_clients_.size()));
  }

  // Wait for the executor to finish executing the txs.
  co_await AsyncJoin::all(handles);
}

x23::Async<void>
MempoolCoordinatorRpc::propose_batch_in_chunks(
    BlockID block_id, x23::span<SignedTransaction> txs,
    x23::XdrVec<NondeterministicProposalData> &transaction_nominations,
    x23::span<ExecResult> ret)
{
  // We split the [txs] into [kNumBigChunks] chunks and then send each chunk
  // from a different coroutine. Each coroutine then further splits the chunk
  // into even smaller chunks. This latter split is useful so that (1) we can
  // send the smaller chunks across multiple TCP streams and (2) so that the
  // executor can begin executing txs without having to wait for *all* of the
  // txs to arrive first.
  const size_t kNumBigChunks = available_parallelism();
  const std::vector<ChunkRange> large_chunks =
      make_chunks(txs.size(), kNumBigChunks);

  x23::Vec<x23::Async<void>> handles;
  handles.reserve(large_chunks.size());

  // The nomination data is placed into this vector, with one entry reserved for
  // each coroutine.
  x23::Vec<x23::Vec<x23::XdrVec<NondeterministicProposalData>>>
      nomination_chunks(large_chunks.size(), {});
  // The tx outcomes are written to [ret].
  CHECK_EQ(ret.size(), txs.size());
  for (size_t i = 0; i < large_chunks.size(); i++) {
    const ChunkRange &chunk = large_chunks[i];
    x23::span<const SignedTransaction> tx_chunk(txs.begin() + chunk.start,
                                                txs.begin() + chunk.end);
    // The executor outcome for each tx is written into this span.
    x23::span<ExecResult> status_chunk(ret.begin() + chunk.start,
                                       ret.begin() + chunk.end);

    handles.push_back(multiplex_large_chunk_across_executors(
        block_id, tx_chunk, nomination_chunks[i], status_chunk));
  }

  transaction_nominations.reserve(txs.size());
  co_await AsyncJoin::all(handles);
  for (const auto &chunks : nomination_chunks) {
    for (const x23::XdrVec<NondeterministicProposalData> &nominated_txs :
         chunks) {
      transaction_nominations += nominated_txs;
    }
  }
}

x23::Async<ExecResult>
MempoolCoordinatorRpc::open_proposal_block(
    BlockID block_id, BlockExecutionContext block_execution,
    size_t executor_idx)
{
  return one_client_per_executor()[executor_idx]
      .executorsched_open_proposal_block(block_id, block_execution);
}

MempoolCoordinatorRpc::InitializeBlockNodes
MempoolCoordinatorRpc::add_initialize_block_nodes(
    x23::Dag &dag, const PendingBlock &cache, const x23::DagDeps &deps,
    const x23::DagCleanup &snapshot_cleanup,
    const x23::DagCleanup &event_cleanup,
    const x23::Vec<x23::DagCleanup> &executor_cleanups)
{
  CHECK_EQ(executor_cleanups.size(), one_client_per_executor().size());
  InitializeBlockNodes nodes;
  nodes.create_snapshot = dag.async<DbSchedResult>(
      "create proposal snapshot", deps, [&]() -> x23::Async<DbSchedResult> {
        const DbSchedResult result = co_await create_snapshot(
            cache.parent_id, cache.block_id,
            BlockExecutionMode::kBlockExecutionModeProposal);
        if (result == DbSchedResult::DbSchedResultOK) {
          snapshot_cleanup.arm();
        }
        co_return result;
      });

  // Executor proposal blocks depend on the event block being open because they
  // can send event RPCs as soon as they start processing.
  nodes.open_event =
      dag.async<RPCError>("open event block", deps,
                          [&]() -> x23::Async<RPCError> {
                            const RPCError result =
                                co_await eventsched_open_block(cache.block_id);
                            if (result == RPCError::kRPCNone) {
                              event_cleanup.arm();
                            }
                            co_return result;
                          });

  nodes.open_proposal_blocks.reserve(one_client_per_executor().size());
  for (size_t i = 0; i < one_client_per_executor().size(); i++) {
    nodes.open_proposal_blocks.push_back(dag.async<ExecResult>(
        "open executor proposal block",
        dag.after(nodes.open_event, nodes.create_snapshot),
        [&, i]() -> x23::Async<ExecResult> {
          const ExecResult result =
              co_await open_proposal_block(cache.block_id,
                                           cache.block_execution,
                                           /*executor_idx=*/i);
          if (result == ExecResult::ExecResultOK) {
            executor_cleanups[i].arm();
          }
          co_return result;
        }));
  }

  x23::DagDeps check_initialized_deps =
      dag.after(nodes.create_snapshot, nodes.open_event);
  for (const x23::DagNode<ExecResult> &node : nodes.open_proposal_blocks) {
    check_initialized_deps.ids.push_back(node.id());
  }

  x23::Vec<x23::DagNode<ExecResult>> open_proposal_blocks =
      nodes.open_proposal_blocks;
  nodes.initialized = dag.async<bool>(
      "check initialized block", std::move(check_initialized_deps),
      [&, create_snapshot = nodes.create_snapshot,
       open_event = nodes.open_event,
       open_proposal_blocks]() -> x23::Async<bool> {
        const DbSchedResult create_snapshot_result = create_snapshot.get();
        bool open_proposal_block_success = true;
        for (const x23::DagNode<ExecResult> &node : open_proposal_blocks) {
          if (node.get() != ExecResult::ExecResultOK) {
            open_proposal_block_success = false;
          }
        }

        if (create_snapshot_result != DbSchedResult::DbSchedResultOK ||
            open_event.get() != RPCError::kRPCNone ||
            !open_proposal_block_success) {
          co_return false;
        }
        co_return true;
      });
  return nodes;
}

// Only send transactions affected by a speculative or committed key change.
x23::Async<bool>
MempoolCoordinatorRpc::check_parent_auth(PendingBlock &cache,
                                         const std::vector<size_t> &positions)
{
  SignedTransactionBatch committed;
  SignedTransactionBatch speculative;
  for (auto i : positions) {
    const auto &tx = cache.txs[i];
    if (pending_auth_.changed_accounts.contains(
            tx.tx.invocation.invoked_address)) {
      speculative.push_back(tx);
    }
    else {
      committed.push_back(tx);
    }
  }
  AuthErrorCodeBatch pending_results;
  AuthErrorCodeBatch committed_results;
  if (!speculative.empty()) {
    const SnapshotAuthParent parent{
        .tip = last_committed_block_.id,
        .parent = cache.parent_id,
        .tip_height = last_committed_block_.value.proposal_header.block_height};
    pending_results = co_await verify_in_auth_rpcs(parent, speculative);
  }
  if (!committed.empty()) {
    committed_results =
        co_await verify_in_auth_rpcs(scheduler_->current_block(), committed);
  }

  std::vector<size_t> rejected;
  size_t pi = 0, ci = 0;
  for (auto i : positions) {
    const auto &address = cache.txs[i].tx.invocation.invoked_address;
    const bool changed = pending_auth_.changed_accounts.contains(address);
    const auto result =
        changed ? pending_results[pi++] : committed_results[ci++];
    if (result == AuthErrorCode::kAuthFailed) {
      rejected.push_back(i);
    }
    else if (result != AuthErrorCode::kAuthSuccess) {
      co_return false;
    }
    else if (!changed) {
      scheduler_->confirm_committed_auth(address, cache.signed_tx_hashes[i]);
    }
  }
  if (rejected.empty())
    co_return true;

  // Hold branch-local rejects out of later scheduling chunks. Discarding
  // the parent can make them eligible again.
  size_t write = rejected.front();
  auto next = rejected.begin();
  for (size_t i = write; i < cache.txs.size(); ++i) {
    if (next != rejected.end() && *next == i) {
      cache.deferred.push_back(cache.tx_hashes[i]);
      ++next;
      continue;
    }
    cache.txs[write] = std::move(cache.txs[i]);
    cache.tx_hashes[write] = cache.tx_hashes[i];
    cache.signed_tx_hashes[write] = cache.signed_tx_hashes[i];
    ++write;
  }
  cache.txs.resize(write);
  cache.tx_hashes.resize(write);
  cache.signed_tx_hashes.resize(write);
  co_return true;
}

MempoolCoordinatorRpc::ScheduleNodes
MempoolCoordinatorRpc::add_schedule_nodes(x23::Dag &dag, PendingBlock &cache,
                                          x23::DagDeps scheduling_deps,
                                          const x23::DagDeps &proposal_deps)
{
  ScheduleNodes nodes;
  nodes.txset_trie =
      std::make_shared<MerkleTriePrefix>(Allocator<Node>::Type::kBump);
  cache.transaction_nomination_chunks.clear();
  cache.transaction_nomination_chunks.resize(kNumSchedulerIterations, {});

  struct ScheduledChunk {
    size_t start{0};
    size_t end{0};
    bool active{false};
  };

  struct SummarizedChunk {
    size_t start{0};
    size_t end{0};
    bool active{false};
  };

  struct ScheduleState {
    x23::Vec<ScheduledChunk> scheduled_chunks;
    x23::Vec<SummarizedChunk> summarized_chunks;
    x23::Vec<x23::XdrVec<TransactionHash>> txset_hash_chunks;
    size_t num_tx_outcomes_processed{0};
    size_t tx_write_idx{0};
    size_t num_scheduled{0};
    bool stopped{false};
  };
  auto state = std::make_shared<ScheduleState>();
  state->scheduled_chunks.resize(kNumSchedulerIterations, {});
  state->summarized_chunks.resize(kNumSchedulerIterations, {});
  state->txset_hash_chunks.resize(kNumSchedulerIterations, {});
  nodes.schedule_chunks.reserve(kNumSchedulerIterations);
  nodes.propose_chunks.reserve(kNumSchedulerIterations);
  nodes.txset_insert_chunks.reserve(kNumSchedulerIterations);
  nodes.serialize_chunks.reserve(kNumSchedulerIterations * 3);

  nodes.nomination_cleanup = dag.cleanup(
      "rollback scheduler nomination", [&, state]() -> x23::Async<void> {
        scheduler_->reenqueue_txs(cache.tx_hashes.begin(),
                                  cache.tx_hashes.end());
        scheduler_->reenqueue_txs(cache.deferred.begin(), cache.deferred.end(),
                                  /*rejected_at_tip=*/cache.parent_id ==
                                      last_committed_block_.id);
        {
          InstrumentedCoroGuard scheduler_guard(
              MempoolMetrics::instance().scheduler_global_lock_wait_seconds,
              MempoolMetrics::instance().scheduler_global_lock_hold_seconds);
          co_await scheduler_guard(scheduler_->global_lock_);
          scheduler_->abandon_pending_nomination(cache.block_id);
        }
        cache.clear_nomination();
        co_return;
      });
  const x23::DagCleanup nomination_cleanup = nodes.nomination_cleanup;

  nodes.start_nomination = dag.async<void>(
      "start scheduler nomination", std::move(scheduling_deps),
      [&, nomination_cleanup]() -> x23::Async<void> {
        InstrumentedCoroGuard scheduler_guard(
            MempoolMetrics::instance().scheduler_global_lock_wait_seconds,
            MempoolMetrics::instance().scheduler_global_lock_hold_seconds);
        co_await scheduler_guard(scheduler_->global_lock_);
        scheduler_->start_pending_nomination(cache.block_id);
        nomination_cleanup.arm();
        co_return;
      });

  x23::DagNode<void> previous_schedule_node;
  for (size_t i = 0; i < kNumSchedulerIterations; i++) {
    x23::DagDeps deps = i == 0 ? dag.after(nodes.start_nomination)
                               : dag.after(previous_schedule_node);
    auto schedule_node = dag.async<void>(
        "schedule nomination chunk", std::move(deps),
        [&, state, i]() -> x23::Async<void> {
          if (state->stopped) {
            co_return;
          }
          {
            InstrumentedCoroGuard scheduler_guard(
                MempoolMetrics::instance().scheduler_global_lock_wait_seconds,
                MempoolMetrics::instance().scheduler_global_lock_hold_seconds);
            co_await scheduler_guard(scheduler_->global_lock_);
            scheduler_->schedule(kMaxBlockSize / kNumSchedulerIterations,
                                 cache.tx_hashes, cache.signed_tx_hashes,
                                 cache.txs, &pending_auth_);
          }
          const size_t start = state->num_scheduled;
          if (cache.tx_hashes.size() == start) {
            state->stopped = true;
            co_return;
          }
          if (!pending_auth_.positions.empty() &&
              !(co_await check_parent_auth(cache, pending_auth_.positions))) {
            dag.fail(x23::DagFailureKind::Cancelled, "parent auth lookup");
            co_return;
          }
          const size_t end = cache.tx_hashes.size();
          if (end == start)
            co_return;
          state->scheduled_chunks[i] = ScheduledChunk{
              .start = start,
              .end = end,
              .active = true,
          };
          state->num_scheduled = end;
        });
    nodes.schedule_chunks.push_back(schedule_node);
    auto propose_node = dag.async<void>(
        "propose nomination chunk",
        merge_dag_deps(proposal_deps, dag.after(schedule_node)),
        [&, state, i]() -> x23::Async<void> {
          if (!state->scheduled_chunks[i].active) {
            co_return;
          }
          const size_t start = state->scheduled_chunks[i].start;
          const size_t end = state->scheduled_chunks[i].end;
          x23::span<ExecResult> ret_span(cache.statuses.begin() + start,
                                         cache.statuses.begin() + end);
          // [schedule()] appends transactions to the end of [txs]. We reserve
          // [txs] up front in [schedulercoord_propose_block()], so spans into
          // it do not become invalid when later schedule nodes append more txs.
          x23::span<SignedTransaction> txs_span(cache.txs.begin() + start,
                                                cache.txs.begin() + end);
          co_await propose_batch_in_chunks(
              cache.block_id, txs_span, cache.transaction_nomination_chunks[i],
              ret_span);
        });
    nodes.propose_chunks.push_back(propose_node);
    previous_schedule_node = schedule_node;
  }

  x23::Vec<x23::DagNode<void>> summary_nodes;
  summary_nodes.reserve(kNumSchedulerIterations);
  x23::DagNode<void> previous_summary_node;
  for (size_t i = 0; i < kNumSchedulerIterations; i++) {
    x23::DagDeps summary_deps =
        i == 0 ? dag.after(nodes.propose_chunks[i])
               : dag.after(nodes.propose_chunks[i], previous_summary_node);
    auto summary_node = dag.async<void>(
        "summarize nomination schedule", std::move(summary_deps),
        [&, state, i]() -> x23::Async<void> {
          if (i == 0) {
            cache.failed_tx_hashes.clear();
            cache.failed_tx_results.clear();
            CHECK(cache.result_tx_nominations.empty());
          }

          if (state->scheduled_chunks[i].active) {
            const size_t result_start = cache.result_tx_hashes.size();
            x23::XdrVec<NondeterministicProposalData> &chunk_nominations =
                cache.transaction_nomination_chunks[i];
            cache.result_tx_nominations.append(
                std::make_move_iterator(chunk_nominations.begin()),
                std::make_move_iterator(chunk_nominations.end()));

            // We need to remove failed txs from [cache.txs],
            // so [tx_write_idx] tracks where to overwrite
            // successful txs to in [cache.txs].
            for (size_t tx_idx = state->num_tx_outcomes_processed;
                 tx_idx < state->scheduled_chunks[i].end; tx_idx++) {
              if (tx_succeeded(cache.statuses[tx_idx])) {
                const TransactionHash &tx_hash = cache.tx_hashes[tx_idx];
                cache.result_tx_hashes.push_back(tx_hash);
                cache.result_signed_tx_hashes.push_back(
                    cache.signed_tx_hashes[tx_idx]);
                state->txset_hash_chunks[i].push_back(tx_hash);
                if (state->tx_write_idx != tx_idx) {
                  cache.txs[state->tx_write_idx] = std::move(cache.txs[tx_idx]);
                }
                state->tx_write_idx++;
              }
              else {
                cache.failed_tx_hashes.push_back(cache.tx_hashes[tx_idx]);
                cache.failed_tx_results.push_back(cache.statuses[tx_idx]);
              }
            }
            state->num_tx_outcomes_processed = state->scheduled_chunks[i].end;
            state->summarized_chunks[i] = SummarizedChunk{
                .start = result_start,
                .end = cache.result_tx_hashes.size(),
                .active = true,
            };
          }

          if (i + 1 == kNumSchedulerIterations) {
            CHECK_EQ(state->num_tx_outcomes_processed, cache.tx_hashes.size());
            CHECK_EQ(cache.result_tx_hashes.size(),
                     cache.result_tx_nominations.size());
            CHECK_EQ(cache.result_signed_tx_hashes.size(),
                     cache.result_tx_hashes.size());
          }
          co_return;
        });
    summary_nodes.push_back(summary_node);
    previous_summary_node = summary_node;
  }
  nodes.summarize = previous_summary_node;

  for (size_t i = 0; i < kNumSchedulerIterations; i++) {
    auto txset_insert_node = dag.cpu<void>(
        "insert txset hash batch", dag.after(summary_nodes[i]),
        [&, state, i, txset_trie = nodes.txset_trie]() {
          if (!state->scheduled_chunks[i].active) {
            return;
          }
          const x23::XdrVec<TransactionHash> &tx_hashes =
              state->txset_hash_chunks[i];
          WorkerPool &worker_pool = WorkerPool::get_default_pool();
          const size_t num_threads = std::max(available_parallelism() / 2, 1UL);
          const std::vector<ChunkRange> chunks =
              make_chunks(tx_hashes.size(), num_threads);
          // JobScope joins every insertion job before `tx_hashes` leaves scope,
          // even if a later submit() throws mid-loop.
          WorkerPool::JobScope scope(worker_pool);
          scope.reserve(chunks.size());
          for (const ChunkRange &chunk : chunks) {
            scope.submit([chunk, &tx_hashes, txset_trie] {
              for (size_t j = chunk.start; j < chunk.end; j++) {
                CHECK(txset_trie->insert(HexArray(tx_hashes[j]),
                                         std::span<const std::byte>()));
              }
            });
          }
          scope.wait();
          return;
        });
    nodes.txset_insert_chunks.push_back(txset_insert_node);
  }

  x23::DagNode<void> previous_hash_serialize_node;
  x23::DagNode<void> previous_nomination_serialize_node;
  x23::DagNode<void> previous_txs_serialize_node;
  for (size_t i = 0; i < kNumSchedulerIterations; i++) {
    x23::DagDeps hash_serialize_deps =
        i == 0 ? dag.after(summary_nodes[i])
               : dag.after(summary_nodes[i], previous_hash_serialize_node);
    auto hash_serialize_node = dag.async<void>(
        "serialize nomination tx hashes", std::move(hash_serialize_deps),
        [&, state, i]() -> x23::Async<void> {
          Proposal &proposal = cache.proposal_result.proposed_block().proposal;
          if (i == 0) {
            proposal.transactions.signed_hash = {};
          }
          if (!state->summarized_chunks[i].active) {
            co_return;
          }
          // The proposal names each tx by the exact encoding this node
          // executed. The txset trie keys the same txs by [TransactionHash].
          const size_t start = state->summarized_chunks[i].start;
          const size_t end = state->summarized_chunks[i].end;
          x23::span<const SignedTransactionHash> signed_tx_hashes_span(
              cache.result_signed_tx_hashes.begin() + start,
              cache.result_signed_tx_hashes.begin() + end);
          if (auto status = co_await append_to_parallel_batch(
                  signed_tx_hashes_span, proposal.transactions.signed_hash);
              !status) {
            error("failed to encode nomination tx hashes: {}", status.error());
            dag.fail(x23::DagFailureKind::Cancelled,
                     "serialize nomination tx hashes");
          }
          co_return;
        });
    nodes.serialize_chunks.push_back(hash_serialize_node);
    previous_hash_serialize_node = hash_serialize_node;

    x23::DagDeps nomination_serialize_deps =
        i == 0
            ? dag.after(summary_nodes[i])
            : dag.after(summary_nodes[i], previous_nomination_serialize_node);
    auto nomination_serialize_node = dag.async<void>(
        "serialize nomination nondeterministic data",
        std::move(nomination_serialize_deps),
        [&, state, i]() -> x23::Async<void> {
          Proposal &proposal = cache.proposal_result.proposed_block().proposal;
          if (i == 0) {
            proposal.transactions.nondeterministic_data = {};
          }
          if (!state->summarized_chunks[i].active) {
            co_return;
          }
          const size_t start = state->summarized_chunks[i].start;
          const size_t end = state->summarized_chunks[i].end;
          x23::span<const NondeterministicProposalData> nominations_span(
              cache.result_tx_nominations.begin() + start,
              cache.result_tx_nominations.begin() + end);
          if (auto status = co_await append_to_parallel_batch(
                  nominations_span,
                  proposal.transactions.nondeterministic_data);
              !status) {
            error("failed to encode nomination data: {}", status.error());
            dag.fail(x23::DagFailureKind::Cancelled,
                     "serialize nomination nondeterministic data");
          }
          co_return;
        });
    nodes.serialize_chunks.push_back(nomination_serialize_node);
    previous_nomination_serialize_node = nomination_serialize_node;

    x23::DagDeps txs_serialize_deps =
        i == 0 ? dag.after(summary_nodes[i])
               : dag.after(summary_nodes[i], previous_txs_serialize_node);
    auto txs_serialize_node = dag.async<void>(
        "serialize nominated txs", std::move(txs_serialize_deps),
        [&, state, i]() -> x23::Async<void> {
          if (i == 0) {
            cache.proposal_result.proposed_block().txs = {};
          }
          if (!state->summarized_chunks[i].active) {
            co_return;
          }
          const size_t start = state->summarized_chunks[i].start;
          const size_t end = state->summarized_chunks[i].end;
          x23::span<const SignedTransaction> txs_span(cache.txs.begin() + start,
                                                      cache.txs.begin() + end);
          if (auto status = co_await append_to_parallel_batch(
                  txs_span, cache.proposal_result.proposed_block().txs);
              !status) {
            error("failed to encode nominated txs: {}", status.error());
            dag.fail(x23::DagFailureKind::Cancelled, "serialize nominated txs");
          }
          co_return;
        });
    nodes.serialize_chunks.push_back(txs_serialize_node);
    previous_txs_serialize_node = txs_serialize_node;
  }
  nodes.resize_txs =
      dag.async<void>("resize nominated txs", dag.after(nodes.summarize),
                      [&, state]() -> x23::Async<void> {
                        cache.txs.resize(state->tx_write_idx);
                        co_return;
                      });
  return nodes;
}

MempoolCoordinatorRpc::FinishNominationNodes
MempoolCoordinatorRpc::add_finish_nominating_block_nodes(
    x23::Dag &dag, const DbTip &db_tip, const ProposalContext &context,
    PendingBlock &cache, const x23::DagDeps &proposal_deps,
    const x23::DagDeps &proposal_txs_deps,
    const x23::Vec<x23::DagCleanup> &executor_cleanups,
    const std::shared_ptr<MerkleTriePrefix> &txset_trie,
    const x23::DagDeps &txset_hash_deps)
{
  FinishNominationNodes nodes;
  nodes.finish_executors =
      add_finish_all_executors_nodes(dag, cache, proposal_deps,
                                     executor_cleanups);
  nodes.close_snapshot = dag.async<DbBlockResult>(
      "close proposal snapshot", proposal_deps,
      [&]() -> x23::Async<DbBlockResult> {
        auto result = co_await close_snapshot(cache);
        if (result.result() != DbSchedResult::DbSchedResultOK)
          dag.fail(x23::DagFailureKind::Cancelled, "close proposal snapshot");
        co_return result;
      });
  nodes.proposal_txs_hash = dag.cpu<ProposalTxsHash>(
      "compute proposal txs hash", proposal_txs_deps, [&cache] {
        return proposal_txs_compatibility_hash(
            cache.proposal_result.proposed_block().proposal.transactions);
      });
  nodes.close_event = dag.async<EventBlockResult>(
      "close event block", proposal_deps,
      [&]() -> x23::Async<EventBlockResult> {
        co_return co_await eventsched_close_block(
            cache.block_id, db_tip.value.proposal_header.block_height + 1);
      });
  nodes.txset_hash =
      dag.cpu<SHA256Hash>("compute txset hash", txset_hash_deps, [txset_trie] {
        const size_t num_threads = available_parallelism();
        txset_trie->generate_all_hashes(num_threads);
        return txset_trie->get_root_hash();
      });
  nodes.build_header = dag.async<void>(
      "build nomination header",
      dag.after(nodes.close_snapshot, nodes.close_event, nodes.txset_hash),
      [&, close_snapshot = nodes.close_snapshot,
       close_event = nodes.close_event,
       txset_hash = nodes.txset_hash]() -> x23::Async<void> {
        {
          DbBlockResult result = close_snapshot.get();
          CHECK_EQ(result.result(), DbSchedResult::DbSchedResultOK);
          cache.db_tip.value.proposal_header.storage_hash =
              result.block().storage_hash;
          cache.db_tip.storage_long_hash = result.block().storage_long_hash;
          cache.db_tip.value.proposal_header.config_hash =
              compute_config_hash(result.block().config_hash_preimage);
        }
        {
          EventBlockResult result = close_event.get();
          CHECK_EQ(result.error(), RPCError::kRPCNone);
          cache.db_tip.value.proposal_header.events_hash =
              result.roots().events_hash;
          cache.db_tip.value.proposal_header.outbound_hash =
              result.roots().outbound_hash;
        }
        Proposal &proposal = cache.proposal_result.proposed_block().proposal;
        proposal.header = ProposalHeader{
            .ext = {},
            .network_hash = network_hash_,
            .config_hash = cache.db_tip.value.proposal_header.config_hash,
            .proposer = context.proposer,
            .block_timepoint = context.block_timepoint,
            .block_height = db_tip.value.proposal_header.block_height + 1,
            .txs_hash = txset_hash.get(),
            .storage_hash = cache.db_tip.value.proposal_header.storage_hash,
            .events_hash = cache.db_tip.value.proposal_header.events_hash,
            .outbound_hash = cache.db_tip.value.proposal_header.outbound_hash};
        co_return;
      });
  return nodes;
}

x23::Async<void>
MempoolCoordinatorRpc::abandon_block(const PendingBlock &cache)
{
  CHECK_EQ(co_await abandon_snapshot(cache.block_id),
           DbSchedResult::DbSchedResultOK);
  CHECK_EQ(co_await eventsched_abandon_block(cache.block_id),
           RPCError::kRPCNone);
}

x23::Async<MempoolCoordinatorRpc::JointCommitResult>
MempoolCoordinatorRpc::commit_block(BlockID block_id,
                                    const ConsensusValue &value)
{
  JointCommitResult result;
  auto commit_db = [&]() -> x23::Async<void> {
    result.db = co_await commit_snapshot(block_id, value);
  };
  auto commit_event = [&]() -> x23::Async<void> {
    result.event_commit = co_await eventsched_commit_block(block_id, value);
  };
  std::array<x23::Async<void>, 2> commits{commit_db(), commit_event()};
  co_await AsyncJoin::all(commits);
  co_return result;
}

// Descendant first, excluding the ancestor. A gap or a different branch
// returns an empty path.
x23::Async<std::vector<MempoolCoordinatorRpc::PendingBlock *>>
MempoolCoordinatorRpc::pending_path(BlockID id, BlockID ancestor)
{
  x23::CoroGuard guard;
  co_await guard(pending_blocks_lock_);
  std::vector<PendingBlock *> path;
  while (id != ancestor) {
    auto it = pending_blocks_.find(id);
    if (it == pending_blocks_.end())
      co_return std::vector<PendingBlock *>{};
    path.push_back(&it->second);
    id = it->second.parent_id;
  }
  co_return path;
}

std::vector<BlockID>
MempoolCoordinatorRpc::pending_subtree(BlockID root) const
{
  std::unordered_multimap<BlockID, BlockID> children;
  for (const auto &[id, block] : pending_blocks_)
    children.emplace(block.parent_id, id);
  std::vector<BlockID> subtree{root};
  for (size_t i = 0; i < subtree.size(); ++i) {
    auto [it, end] = children.equal_range(subtree[i]);
    for (; it != end; ++it)
      subtree.push_back(it->second);
  }
  return subtree;
}

x23::Async<SchedulerProposalResult>
MempoolCoordinatorRpc::schedulercoord_propose_block(BlockID parent_id,
                                                    ProposalContext context)
{
  IngestionInterval ingestion_interval("propose", false);
  co_await startup_.wait_for(StartupPhase::kReady);
  if (context.protocol != 0) {
    co_return SchedulerProposalResult(
        SchedulerProposalOutcome::SchedulerProposalError);
  }

  ElapsedTimer timer;
  NominationTelemetry nomination_telemetry;
  x23::Defer record_nomination_stats([&] {
    if (nomination_telemetry.retry) {
      return;
    }
    nomination_telemetry.duration = timer.elapsed();
    record_metric_cleanup(
        [&] { record_nomination_attempt(nomination_telemetry); });
  });
  x23::CoroGuard cg;
  co_await cg(nominated_block_cache_lock_);

  auto can_extend = [&](const DbTip &tip) {
    const auto &header = tip.value.proposal_header;
    return header.block_height >= 1 &&
           header.block_height < std::numeric_limits<BlockHeight>::max() &&
           context.block_timepoint >= header.block_timepoint;
  };
  // A lost reply can be retried even after we extend that proposal.
  const auto pending =
      std::ranges::find(reserved_chain_, parent_id, &PendingBlock::parent_id);
  if (pending != reserved_chain_.end()) {
    const auto &block = **pending;
    const auto &header = block.db_tip.value.proposal_header;
    if (!block.proposed_here() || header.proposer != context.proposer ||
        header.block_timepoint != context.block_timepoint) {
      co_return SchedulerProposalResult(
          SchedulerProposalOutcome::SchedulerProposalError);
    }
    info("schedulercoord_propose_block returning pending block {} for parent "
         "{} at timepoint {}",
         block.block_id, parent_id, context.block_timepoint);
    nomination_telemetry.retry = true;
    co_return block.rebuild_proposal_reply();
  }
  const auto &tail = reserved_chain_.empty() ? last_committed_block_
                                             : reserved_chain_.back()->db_tip;
  if (parent_id != tail.id) {
    const auto path = co_await pending_path(parent_id, tail.id);
    if (path.empty() || !can_extend(path.front()->db_tip)) {
      co_return SchedulerProposalResult(
          SchedulerProposalOutcome::SchedulerProposalError);
    }
    // Keep peer transactions schedulable until we select their branch.
    co_await wait_for_auth_data(scheduler_->current_block());
    co_await wait_for_transfer_data(scheduler_->current_block());
    x23::CoroGuard guard;
    co_await guard(scheduler_->global_lock_);
    for (auto *peer : std::views::reverse(path)) {
      CHECK(!peer->proposed_here());
      reserved_chain_.push_back(peer);
      pending_auth_.include(peer->auth_writes);
      scheduler_->reserve_validated_txs(peer->txs, peer->tx_hashes);
    }
  }
  const DbTip &parent = reserved_chain_.empty()
                            ? last_committed_block_
                            : reserved_chain_.back()->db_tip;
  if (!can_extend(parent)) {
    co_return SchedulerProposalResult(
        SchedulerProposalOutcome::SchedulerProposalError);
  }

  if (!reserved_chain_.empty()) {
    auto &head = *reserved_chain_.front();
    if (head.ages_pending) {
      // Keep the transaction reservations. The scheduler has only one
      // scratch age map, so replay ages in commit order like validation.
      x23::CoroGuard guard;
      co_await guard(scheduler_->global_lock_);
      scheduler_->abandon_pending_nomination(head.block_id);
      head.ages_pending = false;
    }
  }

  PendingBlock cache{};
  cache.parent_id = parent_id;
  cache.statuses.resize(kMaxBlockSize, ExecResult::ExecResultSystemError);
  std::atomic<BlockID> proposal_block_id{0};
  x23::Dag nomination_dag("schedulercoord_nominate", default_threadpool());
  x23::DagCleanup cache_cleanup =
      nomination_dag.cleanup("clear proposal cache", [&]() -> x23::Async<void> {
        cache.clear_nomination();
        co_return;
      });
  x23::DagCleanup snapshot_cleanup = nomination_dag.cleanup(
      "abandon proposal snapshot", [&]() -> x23::Async<void> {
        CHECK_EQ(co_await abandon_snapshot(proposal_block_id.load()),
                 DbSchedResult::DbSchedResultOK);
        co_return;
      });
  x23::DagCleanup event_cleanup = nomination_dag.cleanup(
      "abandon proposal event block", [&]() -> x23::Async<void> {
        CHECK_EQ(co_await eventsched_abandon_block(proposal_block_id.load()),
                 RPCError::kRPCNone);
        co_return;
      });
  x23::Vec<x23::DagCleanup> executor_cleanups;
  executor_cleanups.reserve(one_client_per_executor().size());
  for (size_t i = 0; i < one_client_per_executor().size(); i++) {
    executor_cleanups.push_back(
        nomination_dag.cleanup("finish proposal executor",
                               [&, i]() -> x23::Async<void> {
                                 co_await finish_block(proposal_block_id.load(),
                                                       /*executor_idx=*/i);
                                 co_return;
                               }));
  }

  // native-token transfers and auth changes from the previous block both affect
  // the scheduling priorities for this block, but neither depends on the other.
  auto transfer_data_node = nomination_dag.async<void>(
      "wait transfer data", [&]() -> x23::Async<void> {
        co_await wait_for_transfer_data(
            last_committed_block_.value.proposal_header.block_height);
        co_return;
      });
  auto auth_data_node =
      nomination_dag.async<void>("wait auth data", [&]() -> x23::Async<void> {
        co_await wait_for_auth_data(
            last_committed_block_.value.proposal_header.block_height);
        co_return;
      });

  auto prepare_cache_node = nomination_dag.async<void>(
      "prepare nomination cache", [&]() -> x23::Async<void> {
        cache.block_id = BlockIdGenerator::generate(BlockIdLane::kMempool);
        // Fixed before execution; every executor gets this same value.
        cache.block_execution = BlockExecutionContext{
            .block_height = parent.value.proposal_header.block_height + 1,
            .block_timepoint = context.block_timepoint,
        };
        proposal_block_id.store(cache.block_id);
        cache_cleanup.arm();
        cache.txs.reserve(kMaxBlockSize);
        cache.tx_hashes.reserve(kMaxBlockSize);
        cache.signed_tx_hashes.reserve(kMaxBlockSize);
        cache.result_tx_hashes.reserve(kMaxBlockSize);
        cache.result_signed_tx_hashes.reserve(kMaxBlockSize);
        cache.result_tx_nominations.reserve(kMaxBlockSize);
        // We set the outcome here because doing so resets
        // [cache.proposal_result.proposed_block()]. We
        // fill in [proposed_block()] throughout this function, so we want our
        // writes to it preserved.
        cache.proposal_result.outcome(
            SchedulerProposalOutcome::SchedulerProposalOK);
        co_return;
      });

  InitializeBlockNodes initialize_block_nodes =
      add_initialize_block_nodes(nomination_dag, cache,
                                 nomination_dag.after(transfer_data_node,
                                                      auth_data_node,
                                                      prepare_cache_node),
                                 snapshot_cleanup, event_cleanup,
                                 executor_cleanups);
  auto check_initialize_block_node = nomination_dag.async<void>(
      "check initialize block",
      nomination_dag.after(initialize_block_nodes.initialized),
      [&]() -> x23::Async<void> {
        if (!initialize_block_nodes.initialized.get()) {
          nomination_dag.fail(x23::DagFailureKind::Cancelled,
                              "initialize block");
        }
        co_return;
      });
  ScheduleNodes schedule_nodes =
      add_schedule_nodes(nomination_dag, cache,
                         nomination_dag.after(transfer_data_node,
                                              auth_data_node,
                                              prepare_cache_node),
                         nomination_dag.after(check_initialize_block_node));
  FinishNominationNodes finish_nodes = add_finish_nominating_block_nodes(
      nomination_dag, parent, context, cache,
      dag_deps_from_nodes(schedule_nodes.propose_chunks),
      dag_deps_from_nodes(schedule_nodes.serialize_chunks), executor_cleanups,
      schedule_nodes.txset_trie,
      dag_deps_from_nodes(schedule_nodes.txset_insert_chunks));

  co_await nomination_dag.run();
  if (nomination_dag.ok()) {
    schedule_nodes.nomination_cleanup.disarm();
    cache_cleanup.disarm();
    snapshot_cleanup.disarm();
    event_cleanup.disarm();
  }
  for (const x23::DagFailure &failure : nomination_dag.cleanup_failures()) {
    error("scheduler proposal cleanup '{}' failed: {}", failure.node,
          failure.message());
  }
  if (!nomination_dag.ok()) {
    co_await release_validated_suffix();
    if (nomination_dag.failure().exception)
      std::rethrow_exception(nomination_dag.failure().exception);
  }
  if (const char *dot_dir = std::getenv("MEMPOOL_DAG_DOT_DIR");
      dot_dir != nullptr && *dot_dir != '\0') {
    static std::atomic<size_t> dot_counter{0};
    const size_t dot_idx = dot_counter.fetch_add(1, std::memory_order_relaxed);
    const std::filesystem::path dot_path =
        std::filesystem::path(dot_dir) /
        ("mempool_" + std::to_string(dot_idx) + ".dot");
    std::ofstream graph_dot(dot_path, std::ios::out | std::ios::trunc);
    graph_dot << nomination_dag.dot();
  }

  if (!nomination_dag.ok()) {
    debug("schedulercoord_nominate ret");
    co_return SchedulerProposalResult(
        SchedulerProposalOutcome::SchedulerProposalError);
  }

  // We set [cache.proposal_result.outcome()] to
  // [SchedulerProposalOutcome::SchedulerProposalOK] above. See the comments
  // there.
  cache.proposal_result.proposed_block().block_id = cache.block_id;
  nomination_telemetry.succeeded = true;
  nomination_telemetry.scheduled_tx_count = cache.tx_hashes.size();
  nomination_telemetry.nominated_tx_count = cache.result_tx_hashes.size();
  nomination_telemetry.failed_tx_count = cache.failed_tx_hashes.size();
  const Proposal &proposal = cache.proposal_result.proposed_block().proposal;
  ConsensusValue value{.protocol = 0,
                       .ext = {},
                       .prev_hash = sha256(parent.value),
                       .proposal_header = proposal.header,
                       .proposal_txs_hash =
                           finish_nodes.proposal_txs_hash.get(),
                       .upgrades = {}};
  // default_wallet and network_config come from the parent tip: the
  // cache's db_tip only ever receives storage/event hashes from the
  // scheduler's close result, never the chain-configuration fields.
  cache.db_tip = DbTip{.id = cache.proposal_result.proposed_block().block_id,
                       .storage_long_hash = cache.db_tip.storage_long_hash,
                       .value = std::move(value),
                       .default_wallet = parent.default_wallet,
                       .network_config = parent.network_config};
  debug("schedulercoord_nominate ret");
  cache.ages_pending = reserved_chain_.empty() && cache.deferred.empty();
  if (!cache.ages_pending) {
    x23::CoroGuard guard;
    co_await guard(scheduler_->global_lock_);
    scheduler_->reenqueue_txs(cache.deferred.begin(), cache.deferred.end(),
                              /*rejected_at_tip=*/cache.parent_id ==
                                  last_committed_block_.id);
    scheduler_->abandon_pending_nomination(cache.block_id);
  }
  auto reply = cache.take_proposal_reply();
  // Keep the inputs for retry and commit. Release scheduling scratch space.
  cache.statuses = {};
  cache.result_tx_nominations.shrink_to_fit();
  cache.transaction_nomination_chunks = {};
  cache.signed_tx_hashes = {};
  cache.result_signed_tx_hashes.shrink_to_fit();
  cache.deferred = {};
  cache.txs.shrink_to_fit();
  cache.tx_hashes.shrink_to_fit();
  cache.result_tx_hashes.shrink_to_fit();
  pending_auth_.include(cache.auth_writes);
  x23::CoroGuard guard;
  co_await guard(pending_blocks_lock_);
  const auto [it, inserted] =
      pending_blocks_.emplace(cache.block_id, std::move(cache));
  CHECK(inserted);
  reserved_chain_.push_back(&it->second);
  co_return reply;
}

SchedulerProposalResult
MempoolCoordinatorRpc::PendingBlock::take_proposal_reply()
{
  // Copy with the payloads set aside, so the copy stays cheap. If it throws,
  // the segment sizes are still here and a retry can rebuild the reply.
  SchedulerProposedBlock &kept = proposal_result.proposed_block();
  ProposalTxs &kept_txs = kept.proposal.transactions;
  auto txs_xdr = std::move(kept.txs.xdr);
  auto hashes_xdr = std::move(kept_txs.signed_hash.xdr);
  auto data_xdr = std::move(kept_txs.nondeterministic_data.xdr);
  kept.txs.xdr = {};
  kept_txs.signed_hash.xdr = {};
  kept_txs.nondeterministic_data.xdr = {};
  SchedulerProposalResult reply = proposal_result;
  SchedulerProposedBlock &block = reply.proposed_block();
  block.txs.xdr = std::move(txs_xdr);
  block.proposal.transactions.signed_hash.xdr = std::move(hashes_xdr);
  block.proposal.transactions.nondeterministic_data.xdr = std::move(data_xdr);
  return reply;
}

SchedulerProposalResult
MempoolCoordinatorRpc::PendingBlock::rebuild_proposal_reply() const
{
  SchedulerProposalResult reply = proposal_result;
  SchedulerProposedBlock &block = reply.proposed_block();
  // A batch's payload is its objects' encodings in order, however they are
  // split into segments, so the kept segment sizes still describe it.
  auto encode = [](const auto &objs, auto &batch) {
    size_t num_bytes = 0;
    for (const uint32_t segment_bytes : batch.segment_bytes) {
      num_bytes += segment_bytes;
    }
    batch.xdr.reserve(num_bytes);
    for (const auto &obj : objs) {
      const auto status = x23::try_serialize_to(&batch.xdr, obj);
      CHECK(status.has_value());
    }
    CHECK_EQ(batch.xdr.size(), num_bytes);
  };
  encode(txs, block.txs);
  encode(result_signed_tx_hashes, block.proposal.transactions.signed_hash);
  encode(result_tx_nominations,
         block.proposal.transactions.nondeterministic_data);
  return reply;
}

x23::Async<SchedulerValidationOutcome>
MempoolCoordinatorRpc::validate_batch_chunk(
    BlockID block_id, x23::span<const ProposedTransaction> txs,
    size_t executor_idx)
{
  ExecValidateBatchResult res =
      co_await exec_clients_[executor_idx].executorsched_validate_batch(
          block_id, txs);
  CHECK_EQ(res.size(), txs.size());
  CHECK(!std::ranges::contains(res, ExecResult::ExecResultUnrecoverable));
  // A system error means the executor could not run a transaction (e.g. its
  // block was cancelled mid-flight), which says nothing about the block, so it
  // must never make the block invalid.
  if (std::ranges::contains(res, ExecResult::ExecResultSystemError)) {
    co_return SchedulerValidationOutcome::SchedulerValidationExecutorFailed;
  }
  // Otherwise validation succeeds if every entry in the executor response is a
  // deterministic outcome (OK, deterministic error, or root frame revert).
  co_return std::ranges::any_of(res, tx_failed)
      ? SchedulerValidationOutcome::SchedulerValidationInvalid
      : SchedulerValidationOutcome::SchedulerValidationOK;
}

x23::Async<MempoolCoordinatorRpc::PreparedValidationChunk>
MempoolCoordinatorRpc::prepare_validation_chunk(
    x23::span<const SignedTransactionHash> signed_tx_hashes,
    x23::span<const NondeterministicProposalData> tx_nominations,
    x23::span<TransactionHash> tx_hashes, const ValidationAuth &auth)
{
  CHECK_EQ(tx_hashes.size(), signed_tx_hashes.size());
  PreparedValidationChunk prepared;
  prepared.proposed_txs.resize(signed_tx_hashes.size());
  enum class Lookup { kMissing, kVerified, kRecheck, kRepaired };
  x23::Vec<Lookup> tx_found(signed_tx_hashes.size(), Lookup::kMissing);

  const std::vector<ChunkRange> lookup_chunks =
      make_chunks(signed_tx_hashes.size(), available_parallelism());
  x23::Vec<x23::Async<void>> lookup_handles;
  lookup_handles.reserve(lookup_chunks.size());

  for (const ChunkRange &lookup_chunk : lookup_chunks) {
    lookup_handles.push_back(
        [](const ChunkRange *lookup_chunk,
           x23::span<const SignedTransactionHash> signed_tx_hashes,
           x23::span<const NondeterministicProposalData> tx_nominations,
           x23::span<TransactionHash> tx_hashes,
           x23::Vec<ProposedTransaction> &proposed_txs,
           x23::Vec<Lookup> &tx_found,
           std::shared_ptr<Scheduler> scheduler) noexcept -> x23::Async<void> {
          co_await default_coropoll().pool_.bg();

          for (size_t i = lookup_chunk->start; i < lookup_chunk->end; i++) {
            // The proposal names the exact encoding to execute. A body cached
            // under a different signing is missing, and the coordinator
            // fetches the proposer's encoding.
            bool needs_auth = false;
            auto found_tx =
                scheduler->find_signed_tx(signed_tx_hashes[i], &tx_hashes[i],
                                          &needs_auth);
            if (!found_tx) {
              continue;
            }
            proposed_txs[i] = {.signed_tx = *found_tx,
                               .nondeterministic_proposal_data =
                                   tx_nominations[i]};
            tx_found[i] = needs_auth ? Lookup::kRecheck : Lookup::kVerified;
          }
          co_return;
        }(&lookup_chunk, signed_tx_hashes, tx_nominations, tx_hashes,
                                                          prepared.proposed_txs,
                                                          tx_found,
                                                          scheduler_));
  }
  co_await AsyncJoin::all(lookup_handles);

  if (auth.parent.parent != auth.parent.tip &&
      std::ranges::contains(tx_found, Lookup::kMissing)) {
    x23::CoroGuard guard;
    co_await guard(pending_blocks_lock_);
    auto &repairs = pending_blocks_.at(auth.parent.parent).repairs;
    for (size_t i = 0; i < tx_found.size(); ++i) {
      if (tx_found[i] != Lookup::kMissing)
        continue;
      const auto &hash = signed_tx_hashes[i];
      auto it = repairs.find(hash);
      if (it == repairs.end()) {
        if (!auth.checks.changed_accounts.empty() &&
            repairs.size() < kMaxBlockSize)
          repairs.try_emplace(hash);
        continue;
      }
      if (const auto &repair = it->second) {
        tx_hashes[i] = repair->hash;
        prepared.proposed_txs[i] = {.signed_tx = repair->tx,
                                    .nondeterministic_proposal_data =
                                        tx_nominations[i]};
        tx_found[i] = Lookup::kRepaired;
      }
    }
  }

  SignedTransactionBatch recheck;
  SignedTransactionBatch speculative;
  std::vector<size_t> positions;
  for (size_t i = 0; i < tx_found.size(); i++) {
    if (tx_found[i] == Lookup::kRepaired)
      continue;
    if (tx_found[i] == Lookup::kMissing) {
      prepared.missing_signed_tx_hashes.push_back(signed_tx_hashes[i]);
    }
    else if (auth.checks.changed_accounts.contains(
                 prepared.proposed_txs[i]
                     .signed_tx.tx.invocation.invoked_address)) {
      speculative.push_back(prepared.proposed_txs[i].signed_tx);
    }
    else if (tx_found[i] == Lookup::kRecheck) {
      positions.push_back(i);
      recheck.push_back(prepared.proposed_txs[i].signed_tx);
    }
  }
  if (!recheck.empty()) {
    auto codes =
        co_await verify_in_auth_rpcs(scheduler_->current_block(), recheck);
    for (size_t i = 0; i < codes.size(); ++i) {
      if (codes[i] != AuthErrorCode::kAuthSuccess) {
        prepared.missing_signed_tx_hashes.push_back(
            signed_tx_hashes[positions[i]]);
      }
      else {
        scheduler_->confirm_committed_auth(
            recheck[i].tx.invocation.invoked_address,
            signed_tx_hashes[positions[i]]);
      }
    }
  }

  // Never transfer a branch-local result into the committed admission cache.
  if (!speculative.empty()) {
    const auto codes = co_await verify_in_auth_rpcs(auth.parent, speculative);
    for (const auto code : codes) {
      if (code == AuthErrorCode::kAuthFailed) {
        prepared.outcome =
            SchedulerValidationOutcome::SchedulerValidationInvalid;
      }
      else if (code != AuthErrorCode::kAuthSuccess) {
        prepared.outcome =
            SchedulerValidationOutcome::SchedulerValidationDbFailed;
        break;
      }
    }
  }
  if (!prepared.missing_signed_tx_hashes.empty() ||
      prepared.outcome != SchedulerValidationOutcome::SchedulerValidationOK) {
    prepared.proposed_txs.clear();
  }

  co_return prepared;
}

x23::Async<MempoolCoordinatorRpc::PreparedAndValidatedChunk>
MempoolCoordinatorRpc::prepare_and_validate_chunk(
    BlockID block_id, x23::span<const SignedTransactionHash> signed_tx_hashes,
    x23::span<const NondeterministicProposalData> tx_nominations,
    x23::span<TransactionHash> tx_hashes, const ValidationAuth &auth)
{
  co_await default_coropoll().pool_.bg();

  PreparedValidationChunk prepared =
      co_await prepare_validation_chunk(signed_tx_hashes, tx_nominations,
                                        tx_hashes, auth);

  PreparedAndValidatedChunk ret{
      .missing_signed_tx_hashes = std::move(prepared.missing_signed_tx_hashes),
      .outcome = prepared.outcome,
  };
  if (!ret.missing_signed_tx_hashes.empty() ||
      ret.outcome != SchedulerValidationOutcome::SchedulerValidationOK) {
    co_return ret;
  }

  ret.outcome = co_await validate_batch(block_id, prepared.proposed_txs);
  ret.txs.reserve(prepared.proposed_txs.size());
  for (ProposedTransaction &proposed_tx : prepared.proposed_txs) {
    ret.txs.push_back(std::move(proposed_tx.signed_tx));
  }
  co_return ret;
}

x23::Async<SchedulerValidationOutcome>
MempoolCoordinatorRpc::validate_batch(BlockID block_id,
                                      const x23::Vec<ProposedTransaction> &txs)
{
  // We split the [txs] into [kNumBigChunks] chunks and then send each chunk
  // from a different coroutine. Each coroutine then further splits the chunk
  // into smaller RPC-sized chunks and stripes those requests across executors.
  const size_t kNumBigChunks = available_parallelism();
  const std::vector<ChunkRange> large_chunks =
      make_chunks(txs.size(), kNumBigChunks);

  x23::Vec<x23::Async<SchedulerValidationOutcome>> handles;
  handles.reserve(large_chunks.size());

  for (const ChunkRange &chunk : large_chunks) {
    x23::span<const ProposedTransaction> tx_chunk(txs.begin() + chunk.start,
                                                  txs.begin() + chunk.end);
    handles.push_back(
        multiplex_large_validation_chunk_across_executors(block_id, tx_chunk));
  }

  const std::vector<SchedulerValidationOutcome> results =
      co_await AsyncJoin::all(handles);
  co_return std::ranges::fold_left(
      results, SchedulerValidationOutcome::SchedulerValidationOK,
      combine_batch_outcomes);
}

x23::Async<SchedulerValidationOutcome>
MempoolCoordinatorRpc::multiplex_large_validation_chunk_across_executors(
    BlockID block_id, x23::span<const ProposedTransaction> txs)
{
  co_await default_coropoll().pool_.bg();

  const std::vector<ChunkRange> chunks =
      make_chunks_for_max_size(txs.size(), kChunkSize);

  x23::Vec<x23::Async<SchedulerValidationOutcome>> handles;
  handles.reserve(chunks.size());

  for (size_t i = 0; i < chunks.size(); i++) {
    const ChunkRange &chunk = chunks[i];
    x23::span<const ProposedTransaction> tx_chunk(txs.begin() + chunk.start,
                                                  txs.begin() + chunk.end);
    handles.push_back(
        validate_batch_chunk(block_id, tx_chunk,
                             /*executor_idx=*/i % exec_clients_.size()));
  }

  const std::vector<SchedulerValidationOutcome> results =
      co_await AsyncJoin::all(handles);
  co_return std::ranges::fold_left(
      results, SchedulerValidationOutcome::SchedulerValidationOK,
      combine_batch_outcomes);
}

x23::Async<ExecResult>
MempoolCoordinatorRpc::open_validation_block(
    BlockID block_id, BlockExecutionContext block_execution,
    size_t executor_idx)
{
  return one_client_per_executor()[executor_idx]
      .executorsched_open_validation_block(block_id, block_execution);
}

x23::Async<SchedulerValidationResult>
MempoolCoordinatorRpc::schedulercoord_validate_block(
    BlockID parent_id, SchedulerValidationInput input)
{
  IngestionInterval ingestion_interval("validate", false);
  // "Too late" is reserved for committed heights, so wait for the runtime as
  // proposal does rather than answer early.
  co_await startup_.wait_for(StartupPhase::kReady);

  ElapsedTimer timer;
  SchedulerValidationOutcome validation_outcome =
      SchedulerValidationOutcome::SchedulerValidationInvalid;
  size_t validation_tx_count = 0;
  x23::Defer record_validation_stats([&] {
    record_metric_cleanup([&] {
      record_validation_attempt(validation_outcome, timer.elapsed(),
                                validation_tx_count);
    });
  });
  // The open validation gate keeps commits, and so [last_committed_block_],
  // still from here on.
  co_await enter_validation_gate();
  // Release on every exit so a commit waiting for validators can advance.
  x23::Defer release_validation_gate(
      [this] { decrement_num_validations_in_progress(); });
  const BlockHeight committed_height =
      last_committed_block_.value.proposal_header.block_height;
  if (input.block_height <= committed_height) {
    // This block's height is committed: it is too late to validate it.
    validation_outcome =
        SchedulerValidationOutcome::SchedulerValidationTooLateToValidate;
    debug("schedulercoord_validate ret");
    co_return SchedulerValidationResult(
        SchedulerValidationOutcome::SchedulerValidationTooLateToValidate);
  }
  if (input.block_height < 1 || input.context.protocol != 0) {
    validation_outcome = SchedulerValidationOutcome::SchedulerValidationInvalid;
    debug("schedulercoord_validate ret");
    co_return SchedulerValidationResult(
        SchedulerValidationOutcome::SchedulerValidationInvalid);
  }
  const auto path = co_await pending_path(parent_id, last_committed_block_.id);
  const DbTip &parent =
      path.empty() ? last_committed_block_ : path.front()->db_tip;
  const auto &header = parent.value.proposal_header;
  if (parent.id != parent_id || header.block_height != input.block_height - 1) {
    validation_outcome =
        SchedulerValidationOutcome::SchedulerValidationUnknownParentBlock;
    co_return SchedulerValidationResult(validation_outcome);
  }
  if (input.network_hash != network_hash_) {
    validation_outcome = SchedulerValidationOutcome::SchedulerValidationInvalid;
    debug("schedulercoord_validate ret");
    co_return SchedulerValidationResult(
        SchedulerValidationOutcome::SchedulerValidationInvalid);
  }
  if (input.context.block_timepoint < header.block_timepoint) {
    validation_outcome = SchedulerValidationOutcome::SchedulerValidationInvalid;
    co_return SchedulerValidationResult(validation_outcome);
  }

  ValidationAuth auth{.parent = {.tip = last_committed_block_.id,
                                 .parent = parent_id,
                                 .tip_height = committed_height}};
  for (const auto *block : path)
    auth.checks.include(block->auth_writes);

  // TODO(jhumphri): Need to ensure that the node that proposed the block is
  // following the expected scheduling policy.
  x23::XdrVec<NondeterministicProposalData> tx_nominations;
  SignedTransactionHashBatch missing_signed_tx_hashes;
  PendingBlock cache{};
  cache.parent_id = parent_id;
  SchedulerValidationOutcome batch_outcome =
      SchedulerValidationOutcome::SchedulerValidationOK;
  SchedulerValidationResult result(
      SchedulerValidationOutcome::SchedulerValidationInvalid);
  SchedulerValidationOutcome dag_outcome =
      SchedulerValidationOutcome::SchedulerValidationInvalid;
  bool log_validation_return = true;
  BlockID validation_block_id{};
  std::atomic_bool validation_block_transferred{false};
  x23::Dag validation_dag("schedulercoord_validate", default_threadpool());

  x23::DagCleanup snapshot_cleanup = validation_dag.cleanup(
      "abandon validation snapshot", [&]() -> x23::Async<void> {
        if (validation_block_transferred.load(std::memory_order_acquire)) {
          co_return;
        }
        CHECK_EQ(co_await abandon_snapshot(validation_block_id),
                 DbSchedResult::DbSchedResultOK);
        co_return;
      });
  x23::DagCleanup event_cleanup = validation_dag.cleanup(
      "abandon validation event block", [&]() -> x23::Async<void> {
        if (validation_block_transferred.load(std::memory_order_acquire)) {
          co_return;
        }
        CHECK_EQ(co_await eventsched_abandon_block(validation_block_id),
                 RPCError::kRPCNone);
        co_return;
      });
  x23::Vec<x23::DagCleanup> executor_cleanups;
  executor_cleanups.reserve(one_client_per_executor().size());
  for (size_t i = 0; i < one_client_per_executor().size(); i++) {
    executor_cleanups.push_back(
        validation_dag.cleanup("finish executor", [&, i]() -> x23::Async<void> {
          co_await finish_block(validation_block_id,
                                /*executor_idx=*/i);
          co_return;
        }));
  }

  x23::CoroLock set_result_lock;
  auto set_result =
      [&](SchedulerValidationOutcome outcome) -> x23::Async<void> {
    x23::CoroGuard cg;
    co_await cg(set_result_lock);

    dag_outcome = outcome;
    result = SchedulerValidationResult(outcome);
    co_return;
  };

  x23::CoroLock cancel_with_result_lock;
  std::atomic<bool> cancel_with_result_set{false};
  auto cancel_with_result = [&](SchedulerValidationOutcome outcome,
                                const char *node) -> x23::Async<void> {
    x23::CoroGuard cg;
    co_await cg(cancel_with_result_lock);

    if (!cancel_with_result_set.load(std::memory_order_acquire)) {
      co_await set_result(outcome);
      cancel_with_result_set.store(true, std::memory_order_relaxed);
    }
    validation_dag.fail(x23::DagFailureKind::Cancelled, node);
    co_return;
  };

  auto decode_node = validation_dag.async<void>(
      "decode nomination batches", [&]() -> x23::Async<void> {
        // The coordinator RPC runs with [kBulkRpcMaxMessageSize], so a peer
        // can claim far more transactions than a block holds.  Each claimed
        // hash costs an allocation and a [find_signed_tx] lookup before
        // anything rejects it, and any that resolve go on to the executors.
        std::array<x23::Async<bool>, 2> decodes{
            parallel_batch_to_t(input.transactions.nondeterministic_data,
                                tx_nominations, kMaxBlockSize),
            parallel_batch_to_t(input.transactions.signed_hash,
                                cache.signed_tx_hashes, kMaxBlockSize)};
        const std::vector<bool> decoded = co_await AsyncJoin::all(decodes);
        if (!decoded[0] || !decoded[1]) {
          info("schedulercoord_validate rejected malformed nomination batch");
          log_validation_return = false;
          co_await cancel_with_result(
              SchedulerValidationOutcome::SchedulerValidationMalformed,
              "decode nomination batches");
          co_return;
        }

        if (cache.signed_tx_hashes.size() != tx_nominations.size()) {
          log_validation_return = false;
          co_await cancel_with_result(
              SchedulerValidationOutcome::SchedulerValidationMalformed,
              "decode nomination batches");
          co_return;
        }
        // Filled with each tx's [TransactionHash] as the mempool lookups
        // resolve [cache.signed_tx_hashes].
        cache.tx_hashes.resize(cache.signed_tx_hashes.size());

        cache.block_id = BlockIdGenerator::generate(BlockIdLane::kMempool);
        validation_block_id = cache.block_id;
        validation_tx_count = cache.signed_tx_hashes.size();
        co_return;
      });

  auto transfer_data_node =
      validation_dag.async<void>("wait transfer data",
                                 validation_dag.after(decode_node),
                                 [&]() -> x23::Async<void> {
                                   co_await wait_for_transfer_data(
                                       committed_height);
                                   co_return;
                                 });
  auto auth_data_node =
      validation_dag.async<void>("wait auth data",
                                 validation_dag.after(decode_node),
                                 [&]() -> x23::Async<void> {
                                   co_await wait_for_auth_data(
                                       committed_height);
                                   co_return;
                                 });

  auto create_snapshot_node = validation_dag.async<void>(
      "create validation snapshot",
      validation_dag.after(transfer_data_node, auth_data_node),
      [&]() -> x23::Async<void> {
        DbSchedResult snapshot_result = co_await create_snapshot(
            parent_id, validation_block_id,
            BlockExecutionMode::kBlockExecutionModeValidation);
        if (snapshot_result == DbSchedResult::DbSchedResultOK) {
          snapshot_cleanup.arm();
          co_return;
        }
        if (snapshot_result == DbSchedResult::DbSchedResultInvalidParentId) {
          co_await cancel_with_result(
              SchedulerValidationOutcome::SchedulerValidationUnknownParentBlock,
              "create validation snapshot");
          co_return;
        }
        CHECK_EQ(snapshot_result, DbSchedResult::DbSchedResultError);
        co_await cancel_with_result(
            SchedulerValidationOutcome::SchedulerValidationDbFailed,
            "create validation snapshot");
        co_return;
      });

  auto open_event_node = validation_dag.async<void>(
      "open event block", validation_dag.after(create_snapshot_node),
      [&]() -> x23::Async<void> {
        CHECK_EQ(co_await eventsched_open_block(validation_block_id),
                 RPCError::kRPCNone);
        event_cleanup.arm();
        co_return;
      });

  // The coordinator supplies the context from the proposal or genesis prior.
  const BlockExecutionContext validation_block_execution{
      .block_height = input.block_height,
      .block_timepoint = input.context.block_timepoint,
  };

  x23::Vec<x23::DagNode<void>> open_validation_block_nodes;
  open_validation_block_nodes.reserve(one_client_per_executor().size());
  for (size_t i = 0; i < one_client_per_executor().size(); i++) {
    open_validation_block_nodes.push_back(validation_dag.async<void>(
        "open executor validation block", validation_dag.after(open_event_node),
        [&, i]() -> x23::Async<void> {
          ExecResult result =
              co_await open_validation_block(validation_block_id,
                                             validation_block_execution,
                                             /*executor_idx=*/i);
          if (result != ExecResult::ExecResultOK) {
            co_await cancel_with_result(
                SchedulerValidationOutcome::SchedulerValidationExecutorFailed,
                "open executor validation block");
            co_return;
          }
          executor_cleanups[i].arm();
          co_return;
        }));
  }

  auto prepare_validate_node = validation_dag.async<void>(
      "prepare and validate chunks",
      merge_dag_deps(validation_dag.after(open_event_node),
                     dag_deps_from_nodes(open_validation_block_nodes)),
      [&]() -> x23::Async<void> {
        // [nomination] includes the signed tx hashes and the nondeterministic
        // proposal data. We use these signed tx hashes to look up the vetted
        // txs in the mempool. Assuming we find all of the txs, we then combine
        // them with the nondeterministic proposal data to form a
        // [ProposedTransaction], which is what the executors expect.
        const std::vector<ChunkRange> validation_chunks =
            make_chunks_for_max_size(cache.signed_tx_hashes.size(),
                                     kNumTxsPerNominationChunk);
        x23::Vec<x23::Async<PreparedAndValidatedChunk>> chunk_handles;
        chunk_handles.reserve(validation_chunks.size());

        for (const ChunkRange &chunk : validation_chunks) {
          x23::span<const SignedTransactionHash> signed_tx_hashes_span(
              cache.signed_tx_hashes.begin() + chunk.start,
              cache.signed_tx_hashes.begin() + chunk.end);
          x23::span<const NondeterministicProposalData> tx_nominations_span(
              tx_nominations.begin() + chunk.start,
              tx_nominations.begin() + chunk.end);
          x23::span<TransactionHash> tx_hashes_span(cache.tx_hashes.begin() +
                                                        chunk.start,
                                                    cache.tx_hashes.begin() +
                                                        chunk.end);
          chunk_handles.push_back(prepare_and_validate_chunk(
              validation_block_id, signed_tx_hashes_span, tx_nominations_span,
              tx_hashes_span, auth));
        }

        std::vector<PreparedAndValidatedChunk> chunk_results =
            co_await AsyncJoin::all(chunk_handles);
        for (PreparedAndValidatedChunk &chunk_result : chunk_results) {
          batch_outcome =
              combine_batch_outcomes(batch_outcome, chunk_result.outcome);
          missing_signed_tx_hashes += chunk_result.missing_signed_tx_hashes;
          cache.txs += chunk_result.txs;
        }
        co_return;
      });

  auto check_validation_node = validation_dag.async<void>(
      "check validation chunks", validation_dag.after(prepare_validate_node),
      [&]() -> x23::Async<void> {
        if (batch_outcome !=
            SchedulerValidationOutcome::SchedulerValidationOK) {
          co_await cancel_with_result(batch_outcome, "check validation chunks");
          co_return;
        }
        if (!missing_signed_tx_hashes.empty()) {
          dag_outcome =
              SchedulerValidationOutcome::SchedulerValidationMissingTxs;
          result = SchedulerValidationResult(
              SchedulerValidationOutcome::SchedulerValidationMissingTxs);
          result.missing_signed_tx_hashes() = missing_signed_tx_hashes;
          validation_dag.fail(x23::DagFailureKind::Cancelled,
                              "check validation chunks");
          co_return;
        }
        CHECK_EQ(cache.txs.size(), tx_nominations.size());
        co_return;
      });

  // The txset trie is keyed by [TransactionHash], which the mempool lookups
  // filled into [cache.tx_hashes], so it waits until every tx is found.
  //
  // A nomination is free to repeat a transaction: the batches still decode
  // and still have equal element counts, so nothing upstream rejects one.
  // [try_get_txset_hash()] reports the repeat rather than asserting on it.
  auto txset_hash_node = validation_dag.cpu<std::optional<SHA256Hash>>(
      "compute txset hash", validation_dag.after(check_validation_node),
      [&]() { return try_get_txset_hash(cache.tx_hashes); });

  x23::Vec<x23::DagNode<void>> finish_executor_nodes;
  finish_executor_nodes.reserve(one_client_per_executor().size());
  for (size_t i = 0; i < one_client_per_executor().size(); i++) {
    finish_executor_nodes.push_back(
        validation_dag.async<void>("finish executor",
                                   validation_dag.after(check_validation_node),
                                   [&, i]() -> x23::Async<void> {
                                     co_await finish_block(validation_block_id,
                                                           /*executor_idx=*/i);
                                     executor_cleanups[i].disarm();
                                     co_return;
                                   }));
  }
  auto close_snapshot_node = validation_dag.async<DbBlockResult>(
      "close validation snapshot", validation_dag.after(check_validation_node),
      [&] { return close_snapshot(cache); });
  auto proposal_txs_hash_node = validation_dag.cpu<ProposalTxsHash>(
      "compute proposal txs hash", validation_dag.after(check_validation_node),
      [&input] { return proposal_txs_compatibility_hash(input.transactions); });
  auto close_event_node = validation_dag.async<EventBlockResult>(
      "close event block", validation_dag.after(check_validation_node),
      [&]() -> x23::Async<EventBlockResult> {
        co_return co_await eventsched_close_block(validation_block_id,
                                                  input.block_height);
      });
  x23::DagDeps close_validation_deps =
      merge_dag_deps(validation_dag.after(close_snapshot_node, close_event_node,
                                          txset_hash_node),
                     dag_deps_from_nodes(finish_executor_nodes));

  auto check_closed_node = validation_dag.async<void>(
      "check closed validation block", std::move(close_validation_deps),
      [&]() -> x23::Async<void> {
        {
          EventBlockResult event_result = close_event_node.get();
          CHECK_EQ(event_result.error(), RPCError::kRPCNone);
          cache.db_tip.value.proposal_header.events_hash =
              event_result.roots().events_hash;
          cache.db_tip.value.proposal_header.outbound_hash =
              event_result.roots().outbound_hash;
        }
        {
          DbBlockResult db_result = close_snapshot_node.get();
          // A forged RCQ observation can pass executor validation and be
          // rejected only by hog_db at snapshot close, so an
          // invalid nominated block can reach this path.
          if (db_result.result() != DbSchedResult::DbSchedResultOK) {
            co_await cancel_with_result(
                SchedulerValidationOutcome::SchedulerValidationInvalid,
                "check closed validation block");
            co_return;
          }
          cache.db_tip.value.proposal_header.storage_hash =
              db_result.block().storage_hash;
          cache.db_tip.storage_long_hash = db_result.block().storage_long_hash;
          cache.db_tip.value.proposal_header.config_hash =
              compute_config_hash(db_result.block().config_hash_preimage);
        }

        // Two signings of the same body still duplicate a txset key.
        const auto &txset_hash = txset_hash_node.get();
        if (!txset_hash) {
          co_await cancel_with_result(
              SchedulerValidationOutcome::SchedulerValidationInvalid,
              "check closed validation block");
          co_return;
        }
        auto &header = cache.db_tip.value.proposal_header;
        header.txs_hash = *txset_hash;
        header.network_hash = network_hash_;
        header.block_height = input.block_height;
        header.proposer = input.context.proposer;
        header.block_timepoint = input.context.block_timepoint;
        co_return;
      });

  validation_dag.async<void>(
      "build validation result",
      validation_dag.after(check_closed_node, proposal_txs_hash_node),
      [&]() -> x23::Async<void> {
        ConsensusValue value{.protocol = 0,
                             .ext = {},
                             .prev_hash = sha256(parent.value),
                             .proposal_header =
                                 cache.db_tip.value.proposal_header,
                             .proposal_txs_hash = proposal_txs_hash_node.get(),
                             .upgrades = {}};
        cache.db_tip =
            DbTip{.id = validation_block_id,
                  .storage_long_hash = cache.db_tip.storage_long_hash,
                  .value = std::move(value),
                  .default_wallet = parent.default_wallet,
                  .network_config = parent.network_config};
        co_await set_result(SchedulerValidationOutcome::SchedulerValidationOK);
        result.block().header = cache.db_tip.value.proposal_header;
        result.block().block_id = cache.db_tip.id;
        result.block().signed_transactions = {};
        if (auto status = co_await t_to_parallel_batch(
                cache.txs, result.block().signed_transactions);
            !status) {
          error("failed to encode validation transactions: {}", status.error());
          co_await cancel_with_result(
              SchedulerValidationOutcome::SchedulerValidationInvalid,
              "build validation result");
          co_return;
        }

        const BlockID block_id = validation_block_id;
        {
          x23::CoroGuard cache_cg;
          co_await cache_cg(pending_blocks_lock_);
          const auto [_, inserted] =
              pending_blocks_.emplace(block_id, std::move(cache));
          CHECK(inserted);
          validation_block_transferred.store(true, std::memory_order_release);
        }
        snapshot_cleanup.disarm();
        event_cleanup.disarm();
        co_return;
      });

  co_await validation_dag.run();
  validation_outcome = dag_outcome;
  if (!validation_dag.ok() && validation_dag.failure().exception) {
    std::rethrow_exception(validation_dag.failure().exception);
  }
  if (const char *dot_dir = std::getenv("MEMPOOL_DAG_DOT_DIR");
      dot_dir != nullptr && *dot_dir != '\0') {
    static std::atomic<size_t> dot_counter{0};
    const size_t dot_idx = dot_counter.fetch_add(1, std::memory_order_relaxed);
    const std::filesystem::path dot_path =
        std::filesystem::path(dot_dir) /
        ("mempool_validate_" + std::to_string(dot_idx) + ".dot");
    std::ofstream graph_dot(dot_path, std::ios::out | std::ios::trunc);
    graph_dot << validation_dag.dot();
  }
  if (log_validation_return) {
    debug("schedulercoord_validate ret");
  }
  co_return result;
}

x23::Async<void>
MempoolCoordinatorRpc::release_validated_suffix()
{
  if (reserved_chain_.empty() || reserved_chain_.back()->proposed_here())
    co_return;
  x23::CoroGuard guard;
  co_await guard(scheduler_->global_lock_);
  while (!reserved_chain_.empty() && !reserved_chain_.back()->proposed_here()) {
    auto &peer = *reserved_chain_.back();
    scheduler_->restore_reservations(peer.tx_hashes);
    pending_auth_.release(peer.auth_writes);
    reserved_chain_.pop_back();
  }
}

x23::Async<void>
MempoolCoordinatorRpc::schedulercoord_discard_block(BlockID block_id)
{
  x23::CoroGuard nominated;
  co_await nominated(nominated_block_cache_lock_);
  co_await close_validation_gate();
  x23::Defer reopen([this]() noexcept { open_validation_gate(); });
  if (!pending_blocks_.contains(block_id))
    co_return;

  const auto subtree = pending_subtree(block_id);
  for (const auto id : std::views::reverse(subtree)) {
    auto &block = pending_blocks_.at(id);
    co_await abandon_block(block);
    if (!reserved_chain_.empty() && reserved_chain_.back() == &block) {
      x23::CoroGuard guard;
      co_await guard(scheduler_->global_lock_);
      scheduler_->restore_reservations(block.tx_hashes);
      if (block.ages_pending)
        scheduler_->abandon_pending_nomination(block.block_id);
      pending_auth_.release(block.auth_writes);
      reserved_chain_.pop_back();
    }
    pending_blocks_.erase(id);
  }
  co_await release_validated_suffix();
}

x23::Async<SchedulerCommitOutcome>
MempoolCoordinatorRpc::schedulercoord_commit_block(
    BlockID block_id, ConsensusValue expected_value)
{
  IngestionInterval ingestion_interval("commit", false);
  if (!ready()) {
    co_return SchedulerCommitOutcome::SchedulerCommitBlockNotFound;
  }
  if (expected_value.proposal_header.block_height <= 0) {
    co_return SchedulerCommitOutcome::SchedulerCommitInvalidConsensusValue;
  }
  MempoolMetrics::instance().commit_attempt_count.increment();

  const std::chrono::steady_clock::time_point commit_started_at =
      std::chrono::steady_clock::now();
  ElapsedTimer timer;
  auto emit_commit_stats = [&](CommitMetricsOutcome outcome,
                               size_t reenqueue_size,
                               size_t remove_from_scheduler_size) {
    const double elapsed = timer.elapsed();
    MempoolMetrics::instance().last_commit_duration_ms.record(
        mempool_duration_ms(elapsed));
    switch (outcome) {
    case CommitMetricsOutcome::kOk:
      // Only successful commits: concurrent and not-found attempts return at
      // once and would pile into the lowest buckets.
      MempoolMetrics::instance().commit_duration_seconds.record(elapsed);
      MempoolMetrics::instance().commit_success_count.increment();
      break;
    case CommitMetricsOutcome::kBlockNotFound:
      MempoolMetrics::instance().commit_block_not_found_count.increment();
      break;
    case CommitMetricsOutcome::kConcurrent:
      MempoolMetrics::instance().commit_concurrent_count.increment();
      break;
    }
    MempoolMetrics::instance().commit_reenqueued_tx_count.increment(
        reenqueue_size);
    MempoolMetrics::instance().commit_removed_tx_count.increment(
        remove_from_scheduler_size);
  };

  if (committing_.test_and_set()) {
    emit_commit_stats(CommitMetricsOutcome::kConcurrent,
                      /*reenqueue_size=*/0, /*remove_from_scheduler_size=*/0);
    co_return SchedulerCommitOutcome::SchedulerConcurrentCommit;
  }
  x23::Defer finish_commit([this]() noexcept { committing_.clear(); });

  x23::CoroGuard nominated_guard;
  co_await nominated_guard(nominated_block_cache_lock_);
  co_await close_validation_gate();
  x23::Defer reopen_validation_gate(
      [this]() noexcept { open_validation_gate(); });

  // The committed tip and its exact value identify a lost reply.
  if (block_id == last_committed_block_.id &&
      expected_value == last_committed_block_.value) {
    info("schedulercoord_commit_block ret: the tip, committed again");
    co_return SchedulerCommitOutcome::SchedulerCommitOK;
  }

  struct CommitPlan {
    const PendingBlock *committed_cache{nullptr};
    bool committed_head{false};
    x23::Vec<BlockID> abandon_block_ids;
  };

  CommitPlan commit_plan;
  SchedulerCommitOutcome commit_outcome =
      SchedulerCommitOutcome::SchedulerCommitBlockNotFound;
  bool invalid_consensus_value = false;
  size_t reenqueue_size = 0;
  size_t remove_from_scheduler_size = 0;

  const PendingBlock *head =
      reserved_chain_.empty() ? nullptr : reserved_chain_.front();
  auto winner = pending_blocks_.find(block_id);
  if (winner == pending_blocks_.end() ||
      winner->second.parent_id != last_committed_block_.id) {
    emit_commit_stats(CommitMetricsOutcome::kBlockNotFound,
                      /*reenqueue_size=*/0, /*remove_from_scheduler_size=*/0);
    co_return SchedulerCommitOutcome::SchedulerCommitBlockNotFound;
  }

  // A promoted proposal did not wait for its parent's committed callbacks
  // when it was built. Drain them before advancing the scheduler again.
  if (!head || !head->ages_pending) {
    co_await wait_for_auth_data(scheduler_->current_block());
    co_await wait_for_transfer_data(scheduler_->current_block());
  }

  InstrumentedCoroGuard commit_guard(
      MempoolMetrics::instance().block_commit_lock_wait_seconds,
      MempoolMetrics::instance().block_commit_lock_hold_seconds);
  x23::CoroGuard native_token_age_guard;
  x23::Dag commit_dag("schedulercoord_commit_block", default_threadpool());
  x23::DagCleanup fatal_commit_cleanup = commit_dag.cleanup(
      "fail internal commit error", [&]() -> x23::Async<void> {
        const x23::DagFailure failure = commit_dag.failure();
        panic("internal block {} commit failure in DAG node '{}': {}", block_id,
              failure.node, failure.message());
        co_return;
      });
  fatal_commit_cleanup.arm();

  auto lock_commit_node =
      commit_dag.async<void>("lock commit", [&]() -> x23::Async<void> {
        co_await commit_guard(commit_lock_);
      });

  // We use [scheduler_->pending_native_token_age_update_lock_] to synchronize
  // native-token age updates with [MempoolDbRpc], which calls
  // [scheduler_->process_transfers()]. We want to ensure that on a block
  // commit, we are able to apply the pending native-token ages in the scheduler
  // *before* the native-token transfer deltas are received from hog_db.
  // Otherwise, if the transfer deltas are applied first, it is possible that
  // they will transfer native tokens between accounts, and then when we apply
  // the pending native-token ages after, we may try to move native tokens
  // between scheduler groups for an account that no longer has any native
  // tokens.
  auto lock_native_token_age_node = commit_dag.async<void>(
      "lock pending native-token age update", [&]() -> x23::Async<void> {
        co_await native_token_age_guard(
            scheduler_->pending_native_token_age_update_lock_);
        co_return;
      });

  auto prepare_node = commit_dag.async<void>(
      "prepare commit plan", commit_dag.after(lock_commit_node),
      [&]() -> x23::Async<void> {
        commit_plan.committed_cache = &winner->second;
        commit_plan.committed_head = head == commit_plan.committed_cache;
        if (commit_plan.committed_cache->db_tip.value != expected_value) {
          debug("schedulercoord_commit_block ret");
          invalid_consensus_value = true;
          commit_outcome =
              SchedulerCommitOutcome::SchedulerCommitInvalidConsensusValue;
          co_return;
        }
        const auto subtree = pending_subtree(block_id);
        std::unordered_set<BlockID> keep(subtree.begin(), subtree.end());
        for (const auto &[id, _] : pending_blocks_) {
          if (!keep.contains(id))
            commit_plan.abandon_block_ids.push_back(id);
        }
        co_return;
      });

  auto commit_block_node = commit_dag.async<JointCommitResult>(
      "commit block",
      commit_dag.after(prepare_node, lock_native_token_age_node),
      [&]() -> x23::Async<JointCommitResult> {
        if (invalid_consensus_value) {
          co_return JointCommitResult{};
        }
        // Only the checked value and id outlive the nomination cache.
        co_return co_await commit_block(block_id, expected_value);
      });

  // The cache's compacted txs exclude failed nominations. Measure them
  // before handing the cache to the next producer.
  auto measure_block_node =
      commit_dag.cpu<size_t>("measure committed block",
                             commit_dag.after(prepare_node), [&]() -> size_t {
                               if (invalid_consensus_value) {
                                 return 0;
                               }
                               CHECK_PTR(commit_plan.committed_cache);
                               size_t tx_bytes = 0;
                               for (const SignedTransaction &tx :
                                    commit_plan.committed_cache->txs) {
                                 tx_bytes += x23::xdr_size(tx);
                               }
                               return tx_bytes;
                             });

  auto abandon_snapshots_node = commit_dag.async<void>(
      "abandon snapshots", commit_dag.after(prepare_node),
      [&]() -> x23::Async<void> {
        if (invalid_consensus_value) {
          co_return;
        }
        x23::Vec<x23::Async<DbSchedResult>> snapshot_handles;
        snapshot_handles.reserve(commit_plan.abandon_block_ids.size());
        for (const BlockID id : commit_plan.abandon_block_ids) {
          snapshot_handles.push_back(abandon_snapshot(id));
        }
        const std::vector<DbSchedResult> results =
            co_await AsyncJoin::all(snapshot_handles);
        for (const DbSchedResult result : results) {
          CHECK_EQ(result, DbSchedResult::DbSchedResultOK);
        }
        co_return;
      });

  auto abandon_events_node = commit_dag.async<void>(
      "abandon event blocks", commit_dag.after(commit_block_node),
      [&]() -> x23::Async<void> {
        if (invalid_consensus_value) {
          co_return;
        }
        x23::Vec<x23::Async<RPCError>> event_handles;
        event_handles.reserve(commit_plan.abandon_block_ids.size());
        for (const BlockID id : commit_plan.abandon_block_ids) {
          event_handles.push_back(eventsched_abandon_block(id));
        }
        const std::vector<RPCError> results =
            co_await AsyncJoin::all(event_handles);
        for (const RPCError result : results) {
          CHECK_EQ(result, RPCError::kRPCNone);
        }
        co_return;
      });

  // Scheduler updates only need the commit plan and native-token-age lock. Run
  // them in parallel with external commit/abandon RPCs so committed txs stop
  // occupying scheduler capacity while those RPCs finish.
  auto scheduler_update_node = commit_dag.async<void>(
      "update scheduler",
      commit_dag.after(prepare_node, lock_native_token_age_node),
      [&]() -> x23::Async<void> {
        if (invalid_consensus_value) {
          co_return;
        }

        // A validated sibling replaces the entire speculative suffix.
        // Return even failed attempts, except bodies included by the winner.
        CHECK_PTR(commit_plan.committed_cache);
        const auto *remove_from_scheduler =
            &commit_plan.committed_cache->tx_hashes;
        std::unordered_set<TransactionHash, SipHash24Hasher> return_to_runqueue;
        if (!commit_plan.committed_head && head) {
          for (const auto *block : reserved_chain_) {
            return_to_runqueue.insert(block->tx_hashes.begin(),
                                      block->tx_hashes.end());
          }
          for (const auto &hash : *remove_from_scheduler)
            return_to_runqueue.erase(hash);
          x23::CoroGuard guard;
          co_await guard(scheduler_->global_lock_);
          scheduler_->restore_reservations(return_to_runqueue);
        }
        reenqueue_size = return_to_runqueue.size();
        CHECK_PTR(remove_from_scheduler);
        remove_from_scheduler_size = remove_from_scheduler->size();
        if (commit_plan.committed_cache->proposed_here()) {
          // We committed the block we nominated.
          co_await scheduler_->record_committed_transaction_outcomes(
              x23::span<const TransactionHash>(head->result_tx_hashes),
              expected_value.proposal_header.block_height);
          CHECK_EQ(head->failed_tx_hashes.size(),
                   head->failed_tx_results.size());
          for (size_t i = 0; i < head->failed_tx_hashes.size(); i++) {
            const ExecResult result = head->failed_tx_results[i];
            scheduler_->record_transaction_outcome(
                /*tx_hash=*/head->failed_tx_hashes[i],
                /*status=*/transaction_status_for_exec(result),
                /*height=*/expected_value.proposal_header.block_height,
                /*error_source=*/
                SchedulerTransactionErrorSource::
                    SchedulerTransactionErrorExecutor,
                /*error_code=*/static_cast<int32_t>(result));
          }
        }
        else {
          // We committed a block we validated.
          co_await scheduler_->record_committed_transaction_outcomes(
              x23::span<const TransactionHash>(*remove_from_scheduler),
              expected_value.proposal_header.block_height);
        }
        co_await scheduler_->remove_from_scheduler(
            x23::span<const TransactionHash>(*remove_from_scheduler));
        if (head && head->ages_pending) {
          x23::CoroGuard guard;
          co_await guard(scheduler_->global_lock_);
          if (commit_plan.committed_head) {
            scheduler_->commit_pending_nomination(block_id);
          }
          else {
            scheduler_->abandon_pending_nomination(head->block_id);
          }
        }
        if (!commit_plan.committed_head || !head->ages_pending) {
          // [apply_committed_block_native_token_ages] acquires
          // [scheduler_->global_lock_] for us, so we do not need to do it here.
          co_await scheduler_->apply_committed_block_native_token_ages(
              commit_plan.committed_cache->txs,
              commit_plan.committed_cache->db_tip.value.proposal_header
                  .block_height);
        }
        co_return;
      });

  auto advance_node = commit_dag.async<size_t>(
      "advance scheduler for next proposal",
      commit_dag.after(scheduler_update_node, measure_block_node),
      [&]() -> x23::Async<size_t> {
        if (invalid_consensus_value) {
          co_return 0;
        }
        CHECK_PTR(commit_plan.committed_cache);
        const size_t tx_count = commit_plan.committed_cache->txs.size();
        last_committed_block_ = commit_plan.committed_cache->db_tip;
        commit_plan.committed_cache = nullptr;
        if (commit_plan.committed_head) {
          pending_auth_.release(head->auth_writes);
          reserved_chain_.pop_front();
        }
        else {
          pending_auth_.changed_accounts.clear();
          reserved_chain_.clear();
        }
        for (const auto id : commit_plan.abandon_block_ids)
          pending_blocks_.erase(id);
        pending_blocks_.erase(block_id);
        co_await scheduler_->increment_current_block();

        // Both successor paths wait for this height's auth and transfers.
        // Let both callbacks run during DB sync and event commit.
        native_token_age_guard.reset();
        commit_guard.reset();
        reopen_validation_gate.release();
        open_validation_gate();
        nominated_guard.reset();
        co_return tx_count;
      });

  commit_dag.async<void>(
      "finalize commit",
      commit_dag.after(advance_node, abandon_snapshots_node,
                       abandon_events_node, commit_block_node),
      [&]() -> x23::Async<void> {
        if (invalid_consensus_value) {
          co_return;
        }
        const JointCommitResult &joint_commit = commit_block_node.get();
        CHECK_EQ(joint_commit.db.result(), DbSchedResult::DbSchedResultOK);
        CHECK_EQ(joint_commit.event_commit, RPCError::kRPCNone);
        co_await Health::instance().set_current_block_height(
            last_committed_block_.value.proposal_header.block_height);
        MempoolMetrics::instance().current_block_height.record(
            last_committed_block_.value.proposal_header.block_height);
        MempoolMetrics::instance().scheduler_pending_tx_count.record(
            scheduler_->size());
        MempoolMetrics::instance().scheduler_tx_cache_size.record(
            scheduler_->tx_cache_size());
        Registration::registration().publish_event_canonical_tip(
            EventCanonicalTip{.block_id = last_committed_block_.id,
                              .consensus_value = last_committed_block_.value});
        emit_commit_stats(CommitMetricsOutcome::kOk, reenqueue_size,
                          remove_from_scheduler_size);
        debug("schedulercoord_commit_block ret");
        MempoolMetrics::instance().block_transactions.record(
            static_cast<double>(advance_node.get()));
        MempoolMetrics::instance().block_transaction_bytes.record(
            static_cast<double>(measure_block_node.get()));
        // The commit reservation lasts through publication.
        MempoolMetrics::instance().last_commit_interval_ms.record(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                commit_started_at - last_commit_)
                .count());
        // Skip the first commit after start and the genesis ceremony (height
        // 1): neither is a round.
        if (last_commit_started_) {
          MempoolMetrics::instance().commit_interval_seconds.record(
              std::chrono::duration<double>(commit_started_at - last_commit_)
                  .count());
          MempoolMetrics::instance().block_period_seconds.record(
              std::chrono::duration<double>(commit_started_at -
                                            *last_commit_started_)
                  .count());
        }
        if (expected_value.proposal_header.block_height > 1) {
          last_commit_started_ = commit_started_at;
        }
        last_commit_ = std::chrono::steady_clock::now();
        // Last, so [schedcoord_get_tip()] reports the new tip only once the
        // scheduler, health, and event tip all reflect it.
        publish_tip();
        commit_outcome = SchedulerCommitOutcome::SchedulerCommitOK;
        fatal_commit_cleanup.disarm();
        co_return;
      });

  co_await commit_dag.run();
  if (!commit_dag.ok() && commit_dag.failure().exception) {
    // An internal failure should have triggered [fatal_commit_cleanup]. We have
    // this extra CHECK here just in case there is a bug in our logic above.
    CHECK(false);
  }
  if (const char *dot_dir = std::getenv("MEMPOOL_DAG_DOT_DIR");
      dot_dir != nullptr && *dot_dir != '\0') {
    static std::atomic<size_t> dot_counter{0};
    const size_t dot_idx = dot_counter.fetch_add(1, std::memory_order_relaxed);
    const std::filesystem::path dot_path =
        std::filesystem::path(dot_dir) /
        ("mempool_commit_" + std::to_string(dot_idx) + ".dot");
    std::ofstream graph_dot(dot_path, std::ios::out | std::ios::trunc);
    graph_dot << commit_dag.dot();
  }

  co_return commit_outcome;
}

// TODO(jhumphri): After a commit, I think I need to check that
// [auth_data_changed] was called before any subsequent calls to nominate() or
// validate(). Also be sure to make sure this works with the genesis block.
// I do not need to check this in add_txs--this is all kept in sync by the
// [auth_data_changed] callback.
x23::Async<void>
MempoolCoordinatorRpc::auth_data_changed(
    BlockHeight height, ChunkedVector<KeyChangeBatch> key_changes)
{
  // Count this callback among the coordinator's pending coroutines so that
  // ~MempoolCoordinatorRpc waits for it to finish before the member
  // destructors tear down the state it touches -- in particular
  // [auth_data_height_], which we broadcast on at the end of this function.
  //
  // This callback is invoked from the [MempoolAuthRpc] handler, whose RPC
  // stream lifetime does not reliably cover this coroutine's tail: the tail
  // (the [auth_data_height_] broadcast) runs on a thread-pool worker after the
  // handler has already been resumed/failed, so draining [mempool_auth_server_]
  // during a failed construction is not enough on its own -- the broadcast can
  // still race the coordinator's destructor. Increment synchronously, before
  // the first co_await, so the count is raised while the auth server's drain is
  // still holding the handler; decrement via a scope guard so the count is
  // released even if this coroutine's frame is destroyed early (cancellation).
  pending_detached_coroutines_.fetch_add(1, std::memory_order_acquire);
  x23::Defer release_pending([this] {
    pending_detached_coroutines_.fetch_sub(1, std::memory_order_release);
  });

  CHECK(startup_.reached(StartupPhase::kInitialized));
  // The auth server forwards heights concurrently, so a height can arrive
  // while an earlier height's callback is still re-verifying. Wait for the
  // earlier height to be applied first. Once [disconnect_auth_callback] stops
  // admission, that height may never be admitted, so give up instead of
  // keeping the drain waiting on us. The flag is read while the awaiter holds
  // [auth_data_height_]'s waiter lock, so the disconnect's broadcast either
  // finds us waiting or happens before we read the flag.
  BlockHeight current_height;
  while ((current_height = auth_data_height_.load()) < height - 1) {
    if (auth_data_wait_test_hook_) {
      auth_data_wait_test_hook_(height);
    }
    auto awaiter = auth_data_height_.wait(current_height);
    if (auth_callback_disconnecting_.load(std::memory_order_acquire)) {
      co_return;
    }
    co_await awaiter;
  }
  if (height <= current_height) {
    // An auth server that subscribes after the database has committed its
    // current tip sends an empty synchronization callback for that tip.  A
    // restarted mempool may already have initialized its watermark from the
    // same database tip, so this notification is intentionally idempotent.
    warn("Ignoring stale auth-data update for height {} at current height {}",
         height, current_height);
    co_return;
  }

  // The producer waits for the auth watermark before scheduling.
  InstrumentedCoroGuard cg(
      MempoolMetrics::instance().auth_changed_commit_lock_wait_seconds,
      MempoolMetrics::instance().auth_changed_commit_lock_hold_seconds);
  co_await cg(commit_lock_);

  std::erase_if(submission_auth_,
                [](const std::weak_ptr<SubmissionAuth> &entry) {
                  return entry.expired();
                });
  for (const std::weak_ptr<SubmissionAuth> &entry : submission_auth_) {
    if (std::shared_ptr<SubmissionAuth> pending = entry.lock()) {
      for (const KeyChange &change : key_changes) {
        if (pending->accounts.contains(change.address)) {
          pending->dirty.insert(change.address);
        }
      }
    }
  }

  TransactionHashBatch tx_hashes;
  SignedTransactionHashBatch signed_hashes;
  SignedTransactionBatch txs;
  for (const KeyChange &change : key_changes) {
    scheduler_->invalidate_account_auth(change.address, tx_hashes,
                                        signed_hashes, txs);
  }
  AuthErrorCodeBatch auth_ret =
      co_await verify_in_auth_rpcs(scheduler_->current_block(), txs);
  CHECK_EQ(auth_ret.size(), tx_hashes.size());
  x23::Vec<TransactionHash> to_remove;
  for (size_t i = 0; i < auth_ret.size(); i++) {
    const AuthErrorCode &code = auth_ret[i];
    if (code != AuthErrorCode::kAuthSuccess) {
      to_remove.push_back(tx_hashes[i]);
    }
    else {
      scheduler_->confirm_committed_auth(txs[i].tx.invocation.invoked_address,
                                         signed_hashes[i]);
    }
  }
  co_await scheduler_->remove_from_scheduler(to_remove);
  auth_data_height_.store(height);
  auth_data_height_.broadcast(&default_threadpool());
}

} // namespace hogd
