#pragma once

#include <atomic>
#include <chrono>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "auth_card.hh"
#include "auth_rpc.hh"
#include "coord_sched.hh"
#include "db_sched.hh"
#include "event_rpc.hh"
#include "exec_result.hh"
#include "genesis.hh"
#include "hogd/base/chunked_vector.h"
#include "hogd/base/coropoll.h"
#include "hogd/base/log.h"
#include "hogd/base/network_hash.h"
#include "hogd/base/rpc_message_size.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h" // IWYU pragma: keep
#include "hogd/container/merkle/merkle_trie.h"
#include "hogd/container/synchronized_map.h"
#include "hogd/crypto/crypto.h"
#include "hogd/genesis/genesis_constants.h"
#include "hogd/hog_mempool/age_store.h"
#include "hogd/hog_mempool/config_hash.h"
#include "hogd/hog_mempool/registration.h"
#include "hogd/hog_mempool/rpc_from_auth.h"
#include "hogd/hog_mempool/rpc_from_db.h"
#include "hogd/hog_mempool/rpc_from_event.h"
#include "hogd/hog_mempool/rpc_from_exec.h"
#include "hogd/hog_mempool/shared.h"
#include "hogd/loadgen/ingestion_diagnostics.h"
#include "hogd/metrics/health.h"
#include "hogd/metrics/metrics.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "hogd/version.h"
#include "hogd/xdr/protocol_token.h"
#include "parallel.hh"
#include "proposal.hh"
#include "rpc_types.hh"
#include "sched_coord.hh"
#include "sched_gateway.hh"
#include "scheduler.h"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/corosync.h"
#include "x23/dag.h"
#include "x23/mvar.h"
#include "x23/vec.h"
#include "x23/x23.h"

namespace hogd {

// The mempool accepts transactions from the coordinator along with block
// nomination and validation requests.
class MempoolCoordinatorRpc {
public:
  using rpc_service = SchedulerCoord1;

  // The maximum number of txs in a block.
  static constexpr size_t kMaxBlockSize = 1'000'000;
  static constexpr size_t kDefaultMempoolTxSizeLimit = 5'000'000;

  static constexpr size_t kNumSchedulerIterations = 25;
  static_assert(kMaxBlockSize % kNumSchedulerIterations == 0);
  static constexpr size_t kNumTxsPerNominationChunk =
      kMaxBlockSize / kNumSchedulerIterations;

  static constexpr size_t kChunkSize = 40;
  static constexpr size_t kNumClientsPerExecutor = 10;

  MempoolCoordinatorRpc(MempoolDbRpc *db_rpc, MempoolAuthRpc *auth_rpc,
                        NetworkHash network_hash, size_t mempool_tx_size_limit,
                        size_t num_exec_shards = 1,
                        AgeStoreConfig age_store = {})
    : db_rpc_(db_rpc), auth_rpc_(auth_rpc),
      network_hash_(std::move(network_hash)),
      mempool_tx_size_limit_(static_cast<ssize_t>(mempool_tx_size_limit)),
      num_exec_shards_(num_exec_shards), age_store_config_(std::move(age_store))
  {
    Health::instance().set_status(Health::Status::kStarting)();
  }

  ~MempoolCoordinatorRpc()
  {
    disconnect_auth_callback()();
    // Wait for coroutines that outlive their initiating RPC handler and still
    // touch our members -- the detached vetted-notify send and the
    // [auth_data_changed] callback (whose [auth_data_height_] broadcast tail
    // runs on a thread-pool worker) -- before member destructors tear that
    // state down.
    while (pending_detached_coroutines_.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }

  // Close and drain the callback before the coordinator or its borrowed auth
  // RPC is destroyed. This is normally called by our destructor; the devnode's
  // failed-construction path calls it earlier because it closes the auth server
  // before member destruction reaches the coordinator.
  x23::Async<void> disconnect_auth_callback()
  {
    if (auth_rpc_ != nullptr) {
      auth_callback_disconnecting_.store(true, std::memory_order_release);
      auth_data_height_.broadcast(&default_threadpool());
      co_await auth_rpc_->unregister_callback();
      auth_rpc_ = nullptr;
    }
  }

  // Disable copy and move.
  MempoolCoordinatorRpc(const MempoolCoordinatorRpc &) = delete;
  MempoolCoordinatorRpc &operator=(const MempoolCoordinatorRpc &) = delete;
  MempoolCoordinatorRpc(MempoolCoordinatorRpc &&) = delete;
  MempoolCoordinatorRpc &operator=(MempoolCoordinatorRpc &&) = delete;

  std::shared_ptr<Scheduler> scheduler() { return scheduler_; }

  x23::Async<void> finish_runtime_init()
  {
    if (ready()) {
      co_return;
    }
    // Both waits suspend rather than block a pool worker; see [Registration].
    co_await startup_.wait_for(StartupPhase::kInitialized);
    std::ignore = co_await MempoolEventRpc::wait_for_registration();
    event_sched_client_ = std::make_unique<event_sched_client_t>(
        co_await MempoolEventRpc::get_client());
    exec_clients_ =
        co_await MempoolExecutorRpc::get_clients(num_exec_shards_,
                                                 kNumClientsPerExecutor);
    startup_.enter(StartupPhase::kReady);
  }

  static x23::Async<coord_sched_client_t> get_client()
  {
    CoordCard card;
    CHECK(Registration::registration().coordinator_registered(&card));

    auto ret = co_await create_client<CoordScheduler1>(
        server_address_to_sockaddr(card.address_for_sched),
        /*retry=*/false,
        /*max_message_size=*/kBulkRpcMaxMessageSize);
    if (!ret) {
      panic("rpc_from_coord get_client connect failed: {}",
            ret.error().error_code().message());
    }
    co_return std::move(*ret);
  }

  static void schedulercoord_null() {}

  x23::Async<CoordinatorRegistrationOutcome>
  schedulercoord_intro_coord(CoordCard card)
  {
    info("got {}, expected {}", protocol_text(card.protocol),
         protocol_text(version::kHogdProtocol()));
    if (card.protocol != version::kHogdProtocol()) {
      co_return CoordinatorRegistrationOutcome::
          CoordinatorRegistrationInvalidProtocol;
    }

    // Only one coordinator is allowed to register with the mempool. A duplicate
    // waits out the first intro, and takes over if that one fails.
    while (!startup_.try_begin_initializing()) {
      if (co_await startup_.wait_while_initializing() >=
          StartupPhase::kInitialized) {
        co_return CoordinatorRegistrationOutcome::
            CoordinatorRegistrationAlreadyRegistered;
      }
    }

    Registration::registration().register_coordinator(card);
    x23::Defer allow_retry(
        [this] { startup_.enter(StartupPhase::kUninitialized); });
    co_await finish_init();
    allow_retry.release();
    CHECK(startup_.reached(StartupPhase::kInitialized));

    co_return CoordinatorRegistrationOutcome::CoordinatorRegistrationOK;
  }

  // Submit an unvetted tx.
  x23::Async<void>
  schedulercoord_submit_unvetted(ParallelSignedTransactionBatch batch);

  // Gateway-facing admission helper. This is deliberately not part of the
  // coordinator RPC service; MempoolGatewayRpc exposes it as SchedGateway1.
  x23::Async<SchedGatewaySubmitBatchResult>
  submit_unvetted_with_outcomes(ParallelSignedTransactionBatch batch);

  // Submit a vetted tx.
  x23::Async<void>
  schedulercoord_submit_vetted(ValidatorID validator_id,
                               ParallelSignedTransactionBatch batch);

  x23::Async<SchedulerProposalResult>
  schedulercoord_propose_block(BlockID parent_id, ProposalContext context);

  x23::Async<SchedulerValidationResult>
  schedulercoord_validate_block(BlockID parent_id,
                                SchedulerValidationInput input);

  x23::Async<void> schedulercoord_discard_block(BlockID block_id);

  x23::Async<SchedulerCommitOutcome>
  schedulercoord_commit_block(BlockID block_id, ConsensusValue value);

  // Returns the db tip of the last committed block.
  x23::Async<SchedulerGetTipResult> schedcoord_get_tip()
  {
    // Without an intro in progress there is no tip to wait for.
    if (co_await startup_.wait_while_initializing() <
        StartupPhase::kInitialized) {
      co_return SchedulerGetTipResult(
          SchedulerGetTipOutcome::SchedulerGetTipNoGenesisBlock);
    }

    const std::shared_ptr<const DbTip> tip = get_published_tip();
    CHECK_PTR(tip.get());
    if (tip->value.proposal_header.block_height == -1) {
      co_return SchedulerGetTipResult(
          SchedulerGetTipOutcome::SchedulerGetTipNoGenesisBlock);
    }

    SchedulerGetTipResult ret(SchedulerGetTipOutcome::SchedulerGetTipOK);
    ret.db_tip() = *tip;
    co_return ret;
  }

  // It is an error to shut down the mempool while there are transactions that
  // are still running.
  void schedulercoord_shutdown() const
  {
    if (!ready()) {
      return;
    }

    // TODO(jhumphri): Implement.
  }

  x23::Async<DbSchedResult> schedcoord_load_genesis_configuration(
      GenesisConfiguration genesis_configuration)
  {
    // No database client or scheduler to load genesis into yet.
    if (!startup_.reached(StartupPhase::kInitialized)) {
      co_return DbSchedResult::DbSchedResultError;
    }

    DbSchedResult ret;
    {
      x23::CoroGuard commit_cg;
      co_await commit_cg(commit_lock_);

      if (last_committed_block_.value.proposal_header.block_height != -1 ||
          genesis_configuration.network_hash != network_hash_) {
        co_return DbSchedResult::DbSchedResultError;
      }
      CHECK_EQ(auth_data_height(), -1);
      CHECK_EQ(scheduler_->transfer_finished_.load(), -1);

      // Arrives over the wire, and compute_config_hash CHECKs it -- refuse a
      // malformed one rather than abort on it.
      if (!config_hashable(genesis_configuration.network_config)) {
        co_return DbSchedResult::DbSchedResultError;
      }

      ConsensusValue genesis_value{};
      genesis_value.proposal_header.block_height = 0;
      genesis_value.proposal_header.network_hash = network_hash_;
      genesis_value.proposal_header.config_hash =
          compute_config_hash(genesis_configuration);
      ret = co_await db_sched_client_->dbsched_load_genesis_configuration(
          genesis_configuration, genesis_value);
      if (ret != DbSchedResult::DbSchedResultOK) {
        co_return ret;
      }

      DbTipResult db_res = co_await db_sched_client_->dbsched_get_tip();
      CHECK_EQ(db_res.result(), DbSchedResult::DbSchedResultOK);
      last_committed_block_ = db_res.db_tip();
      CHECK_EQ(last_committed_block_.value.proposal_header.block_height, 0);
      CHECK_EQ(last_committed_block_.id, 0UL);
      Registration::registration().publish_event_canonical_tip(
          EventCanonicalTip{.block_id = last_committed_block_.id,
                            .consensus_value = last_committed_block_.value});
      scheduler_->set_current_block(0);
      DbBalancePage root{};
      root.balances.push_back({.address = kGenesisRootContractAddress});
      scheduler_->restore_balances(root);
      if (scheduler_->persistent_ages()) {
        co_await wait_for_transfer_data(0);
        co_await scheduler_->checkpoint_ages(last_committed_block_.value);
      }
      co_await Health::instance().set_current_block_height(0);
      MempoolMetrics::instance().current_block_height.record(0);
      MempoolMetrics::instance().scheduler_pending_tx_count.record(
          scheduler_->size());
      MempoolMetrics::instance().scheduler_tx_cache_size.record(
          scheduler_->tx_cache_size());
      scheduler_->transfer_finished_.store(0);
      publish_tip();
    }

    // The database's height-0 notification reaches us through the auth server,
    // whose callback also takes commit_lock_.  Release that lock explicitly
    // before waiting, and do not acknowledge the genesis load until the
    // downstream auth state is ready for the first block.
    co_await wait_for_auth_data(/*expected_height=*/0);
    co_return ret;
  }

  // Looks up in-flight txs by their exact signed encoding, for repair: a body
  // cached under a different signing is not found.
  x23::XdrVec<x23::XdrSharedPtr<SignedTransaction>>
  schedcoord_lookup_transactions(
      const SignedTransactionHashBatch &signed_tx_hashes)
  {
    x23::XdrVec<x23::XdrSharedPtr<SignedTransaction>> ret;
    if (!ready()) {
      ret.resize(signed_tx_hashes.size());
      return ret;
    }
    ret.reserve(signed_tx_hashes.size());
    for (const SignedTransactionHash &signed_tx_hash : signed_tx_hashes) {
      // [find_signed_tx] hands back a reference into the scheduler's tx
      // store, and the reply holds that reference until x23 has serialized
      // the response, so the tx cannot be freed by another thread in between.
      // That is what the copy through [x23::Ptr]'s value constructor used to
      // buy, and it was paying for it with a deep copy of the whole
      // transaction -- including its unbounded [Calldata] -- for every hash
      // resolved.
      //
      // [XdrSharedPtr] serializes to the same bytes [x23::Ptr] does, so this
      // is an ownership change, not a wire change.
      ret.push_back(x23::XdrSharedPtr<SignedTransaction>(
          scheduler_->find_signed_tx(signed_tx_hash)));
    }

    return ret;
  }

  // Looks up in-flight txs by [TransactionHash], returning whichever signing
  // of each body is cached. Serves the gateway's [schedgateway_lookup_tx].
  x23::XdrVec<x23::XdrSharedPtr<SignedTransaction>>
  lookup_transactions_by_body(const TransactionHashBatch &tx_hashes)
  {
    x23::XdrVec<x23::XdrSharedPtr<SignedTransaction>> ret;
    if (!ready()) {
      ret.resize(tx_hashes.size());
      return ret;
    }
    ret.reserve(tx_hashes.size());
    for (const TransactionHash &tx_hash : tx_hashes) {
      // As in [schedcoord_lookup_transactions()], the reply shares the
      // scheduler's copy of each tx rather than copying it.
      ret.push_back(
          x23::XdrSharedPtr<SignedTransaction>(scheduler_->find_tx(tx_hash)));
    }

    return ret;
  }

  SchedulerTransactionOutcomeBatch
  schedcoord_lookup_transaction_outcomes(const TransactionHashBatch &tx_hashes)
  {
    SchedulerTransactionOutcomeBatch ret;
    ret.reserve(tx_hashes.size());
    if (!ready()) {
      ret.resize(
          tx_hashes.size(),
          SchedulerTransactionOutcome{
              .status =
                  SchedulerTransactionStatus::SchedulerTransactionNotFound,
              .error_source = SchedulerTransactionErrorSource::
                  SchedulerTransactionErrorNone,
              .error_code = 0,
              .height = 0,
          });
      return ret;
    }
    for (const TransactionHash &tx_hash : tx_hashes) {
      ret.push_back(scheduler_->lookup_transaction_outcome(tx_hash));
    }
    return ret;
  }

  // Hashes a txset this node built itself. Fatal if [hashes] repeats a
  // transaction hash.
  static SHA256Hash get_txset_hash(const x23::XdrVec<TransactionHash> &hashes);

  // Hashes a txset that came off the wire. Returns nullopt if [hashes] repeats
  // a transaction hash, which no well-formed nomination does.
  static std::optional<SHA256Hash>
  try_get_txset_hash(const x23::XdrVec<TransactionHash> &hashes);

  bool ready() const { return startup_.reached(StartupPhase::kReady); }

  BlockHeight auth_data_height() { return auth_data_height_.load(); }

  x23::Async<void> auth_data_changed(BlockHeight height,
                                     ChunkedVector<KeyChangeBatch> key_changes);

  x23::Async<void> wait_for_block_commit(BlockHeight expected_height)
  {
    int64_t current_height;
    // [last_committed_block_] is not an [x23::CoroFutex], so we cannot [wait()]
    // on it until a certain height is reached. However, [auth_data_height_] is
    // a safe substitute for this, plus [verify_submission()], which calls this
    // function, needs to wait for the latest auth data to arrive anyway.
    while ((current_height = auth_data_height_.load()) <
           static_cast<int64_t>(expected_height)) {
      co_await auth_data_height_.wait(current_height);
    }
    co_return;
  }

  // Auth data reaching exactly [expected_height] is an invariant, so landing
  // past it is a bug, not a satisfied wait. Nomination and validation wait for
  // the parent of the block they build or check, and commit takes
  // [nominated_block_cache_lock_] and closes the validation gate before the DB
  // commits the next height, so that height's auth data cannot arrive while
  // they wait.
  x23::Async<void> wait_for_auth_data(BlockHeight expected_height)
  {
    int64_t current_height;
    while ((current_height = auth_data_height_.load()) !=
           static_cast<int64_t>(expected_height)) {
      CHECK_EQ(current_height + 1, expected_height);
      co_await auth_data_height_.wait(current_height);
    }
    co_return;
  }

  x23::Async<void> wait_for_transfer_data(BlockHeight expected_height)
  {
    int64_t current_height;
    while ((current_height = scheduler_->transfer_finished_.load()) !=
           static_cast<int64_t>(expected_height)) {
      CHECK_EQ(current_height + 1, expected_height);
      co_await scheduler_->transfer_finished_.wait(current_height);
    }
    co_return;
  }

  void set_propose_batch_result_test_hook(
      std::function<void(ExecProposeBatchResult &)> hook)
  {
    propose_batch_result_test_hook_ = std::move(hook);
  }

  // Runs immediately before/after the submission auth RPC, with commit
  // unlocked.
  void set_submission_auth_test_hook(
      std::function<x23::Async<void>(BlockHeight,
                                     const SignedTransactionBatch &, bool)>
          hook)
  {
    submission_auth_test_hook_ = std::move(hook);
  }

  // Runs when an [auth_data_changed] callback for a height is about to wait
  // for an earlier height.
  void set_auth_data_wait_test_hook(std::function<void(BlockHeight)> hook)
  {
    auth_data_wait_test_hook_ = std::move(hook);
  }

private:
  friend class MempoolValidationExecutorResultTest;

  // Callers hold [commit_lock_] or run before init, so the copy is stable.
  void publish_tip()
  {
    published_tip_.exchange(
        std::make_shared<const DbTip>(last_committed_block_));
  }

  std::shared_ptr<const DbTip> get_published_tip()
  {
    return *published_tip_.take();
  }

  struct SubmissionAuth {
    std::unordered_map<ContractAddress, x23::Vec<size_t>, SipHash24Hasher>
        accounts;
    std::unordered_set<ContractAddress, SipHash24Hasher> dirty;
  };

  // Verifies [txs] at [height] with auth in kAuthRpcTxs-transaction RPCs,
  // all in flight at once and dealt round robin over [auth_clients_].
  x23::Async<AuthErrorCodeBatch>
  verify_in_auth_rpcs(BlockHeight height, const SignedTransactionBatch &txs);

  // Returns with [commit_guard] held, so results stay valid through admission.
  x23::Async<AuthErrorCodeBatch>
  verify_submission(const SignedTransactionBatch &txs,
                    InstrumentedCoroGuard &commit_guard);

  x23::Async<SchedGatewaySubmitBatchResult>
  submit_unvetted(ParallelSignedTransactionBatch batch);

  // clang-tidy complains that an exception may be thrown in the function
  // [operator=].
  // NOLINTNEXTLINE(bugprone-exception-escape)
  struct PendingBlock {
    DbTip db_tip;
    BlockID block_id;
    // Handed to every executor opening the block: from the coordinator's
    // ProposalContext when proposing, from the proposal's header when
    // validating.
    BlockExecutionContext block_execution;
    x23::XdrVec<SignedTransaction> txs;
    // The block's txs by [TransactionHash], which keys the mempool's runqueue
    // and the txset trie behind [ProposalHeader::txs_hash].
    x23::XdrVec<TransactionHash> tx_hashes;
    // The same txs by [SignedTransactionHash], aligned with [tx_hashes]: the
    // exact encodings named in [ProposalTxs::signed_hash].
    SignedTransactionHashBatch signed_tx_hashes;

    x23::XdrVec<TransactionHash> result_tx_hashes;
    SignedTransactionHashBatch result_signed_tx_hashes;
    x23::XdrVec<NondeterministicProposalData> result_tx_nominations;
    SchedulerProposalResult proposal_result{
        SchedulerProposalOutcome::SchedulerProposalError};

    void clear_nomination()
    {
      block_id = 0;
      proposal_result.outcome(SchedulerProposalOutcome::SchedulerProposalError);
    }

    // Move the finished reply out, keeping everything but the batch payloads,
    // so the usual case does not copy a block-sized reply.
    SchedulerProposalResult take_proposal_reply();

    // The reply [take_proposal_reply] returned, byte for byte, with the
    // payloads encoded again from the transactions kept for the commit.
    SchedulerProposalResult rebuild_proposal_reply() const;

    x23::Vec<ExecResult> statuses =
        x23::Vec<ExecResult>(kMaxBlockSize, ExecResult::ExecResultSystemError);
    x23::Vec<x23::XdrVec<NondeterministicProposalData>>
        transaction_nomination_chunks;
    x23::XdrVec<TransactionHash> failed_tx_hashes;
    x23::XdrVec<ExecResult> failed_tx_results;
  };
  struct JointCommitResult {
    DbBlockResult db;
    RPCError event_commit = RPCError::kRPCUnrecoverable;
  };

  struct NominationTelemetry {
    // A retry answered from the cached nomination; not a new nomination.
    bool retry = false;
    bool succeeded = false;
    double duration = 0.0;
    size_t scheduled_tx_count = 0;
    size_t nominated_tx_count = 0;
    size_t failed_tx_count = 0;
  };

  struct PreparedValidationChunk {
    x23::Vec<ProposedTransaction> proposed_txs;
    SignedTransactionHashBatch missing_signed_tx_hashes;
  };

  struct PreparedAndValidatedChunk {
    x23::XdrVec<SignedTransaction> txs;
    SignedTransactionHashBatch missing_signed_tx_hashes;
    SchedulerValidationOutcome outcome =
        SchedulerValidationOutcome::SchedulerValidationOK;
  };

  // Ordered. A failed intro goes from [kInitializing] to [kUninitialized].
  enum class StartupPhase {
    kUninitialized, // no intro in progress
    kInitializing,  // an intro is recovering the tip
    kInitialized,   // the tip, clients and [scheduler_] are set
    kReady,         // the event and executor clients are set too
  };

  // Observing a phase also observes the members set before it was entered.
  class Startup {
  public:
    bool reached(StartupPhase phase) const
    {
      return phase_.load(std::memory_order_acquire) >= phase;
    }

    // Whether the caller now owns initialization.
    bool try_begin_initializing()
    {
      StartupPhase expected = StartupPhase::kUninitialized;
      return phase_.compare_exchange_strong(expected,
                                            StartupPhase::kInitializing,
                                            std::memory_order_acq_rel);
    }

    void enter(StartupPhase phase)
    {
      phase_.store(phase, std::memory_order_release);
      changed_.broadcast(&default_threadpool());
    }

    x23::Async<StartupPhase> wait_for(StartupPhase phase)
    {
      return wait_until([phase](StartupPhase now) { return now >= phase; });
    }

    // Returns the phase that initialization ended in, or the current one if it
    // is not in progress.
    x23::Async<StartupPhase> wait_while_initializing()
    {
      return wait_until(
          [](StartupPhase now) { return now != StartupPhase::kInitializing; });
    }

  private:
    template<typename Done> x23::Async<StartupPhase> wait_until(Done done)
    {
      StartupPhase phase;
      while (!done(phase = phase_.load(std::memory_order_acquire))) {
        auto awaiter = changed_.wait();
        // [awaiter] holds the lock that [broadcast()] takes, so a change is
        // either seen here or wakes us.
        if (phase_.load(std::memory_order_acquire) == phase) {
          co_await awaiter;
        }
      }
      co_return phase;
    }

    std::atomic<StartupPhase> phase_ = StartupPhase::kUninitialized;
    x23::CoroFutex<> changed_;
  };

  x23::Async<void> finish_init()
  {
    coord_client_ =
        std::make_unique<coord_sched_client_t>(co_await get_client());
    // TODO(jhumphri): I think I just need to create a client for one of the
    // shards? Will the account information that the scheduler needs be
    // distributed across shards?
    db_sched_client_ = std::make_shared<db_sched_client_t>(
        std::move((co_await MempoolDbRpc::get_clients())[0]));
    {
      DbTipResult db_res = co_await db_sched_client_->dbsched_get_tip();
      if (db_res.result() == DbSchedResult::DbSchedResultOK) {
        const DbTip &recovered_tip = db_res.db_tip();
        CHECK_GE(recovered_tip.value.proposal_header.block_height, 0);
        // The recovered tip is the identity of the chain behind hog_db. No
        // registration card carries a network hash, so this is the only place
        // a shard holding another network's state can be caught before its tip
        // is published, seeds the scheduler, and reaches every executor. The
        // failure surfaces to the coordinator as a rejected intro.
        if (recovered_tip.value.proposal_header.network_hash != network_hash_) {
          X23_THROW_OR_ABORT(std::runtime_error(std::format(
              "recovered chain network hash {} does not match requested "
              "network hash {}",
              format_network_hash(
                  recovered_tip.value.proposal_header.network_hash),
              format_network_hash(network_hash_))));
        }
        last_committed_block_ = recovered_tip;
        auth_data_height_.store(
            last_committed_block_.value.proposal_header.block_height);
      }
      else {
        // [dbsched_get_tip()] returned an error because no blocks have been
        // committed yet (including the genesis block).
        ConsensusValue value{};
        value.proposal_header.block_height = -1;
        last_committed_block_ = DbTip{.id = std::numeric_limits<BlockID>::max(),
                                      .storage_long_hash = {},
                                      .value = std::move(value)};
        auth_data_height_.store(-1);
      }
      publish_tip();
    }
    info("finish_init(), system starting with db tip: height = {}, id = {}, "
         "block_hash = {}, events_hash = {}, db_hash = {}",
         last_committed_block_.value.proposal_header.block_height,
         last_committed_block_.id,
         show_byte_array(last_committed_block_.value.proposal_header.txs_hash),
         show_byte_array(
             last_committed_block_.value.proposal_header.events_hash),
         show_byte_array(last_committed_block_.storage_long_hash));

    const BlockHeight height =
        last_committed_block_.value.proposal_header.block_height;
    std::unique_ptr<SchedulerAgeStore> store;
    if (!age_store_config_.path.empty()) {
      co_await default_coropoll().pool_.bg();
      auto opened = SchedulerAgeStore::open(age_store_config_,
                                            last_committed_block_.value);
      if (!opened) {
        X23_THROW_OR_ABORT(std::runtime_error(opened.error()));
      }
      store = std::move(*opened);
      info("scheduler age RAMDB '{}' at height {}: {}", age_store_config_.path,
           height, store->recovered_tip() ? "recovered" : "initializing");
    }
    const bool recovered = store && store->recovered_tip();
    auto scheduler = std::make_shared<Scheduler>(height, std::move(store));
    if (height >= 0 && !recovered) {
      uint64_t remaining = 0;
      do {
        auto result =
            co_await db_sched_client_->dbsched_get_balance_page(height,
                                                                remaining);
        if (result.result() != DbSchedResult::DbSchedResultOK) {
          X23_THROW_OR_ABORT(std::runtime_error(
              std::format("balance recovery failed at height {}: {}", height,
                          std::to_underlying(result.result()))));
        }
        const auto &page = result.page();
        CHECK(remaining == 0 || page.remaining == remaining - 1);
        scheduler->restore_balances(page);
        remaining = page.remaining;
      } while (remaining != 0);
      co_await scheduler->checkpoint_ages(last_committed_block_.value);
    }
    scheduler_ = std::move(scheduler);
    Registration::registration().publish_event_canonical_tip(
        EventCanonicalTip{.block_id = last_committed_block_.id,
                          .consensus_value = last_committed_block_.value});

    co_await Health::instance().set_current_block_height(
        last_committed_block_.value.proposal_header.block_height);
    MempoolMetrics::instance().current_block_height.record(
        last_committed_block_.value.proposal_header.block_height);
    MempoolMetrics::instance().scheduler_pending_tx_count.record(
        scheduler_->size());
    MempoolMetrics::instance().scheduler_tx_cache_size.record(
        scheduler_->tx_cache_size());
    scheduler_->transfer_finished_.store(
        last_committed_block_.value.proposal_header.block_height);
    for (size_t i = 0; i < kAuthConnections; i++) {
      auth_clients_.push_back(std::make_unique<auth_sched_client_t>(
          co_await MempoolAuthRpc::get_client()));
    }
    co_await db_rpc_->register_scheduler(scheduler_);
    co_await auth_rpc_->register_callback(
        [this](BlockHeight height, ChunkedVector<KeyChangeBatch> key_changes) {
          return auth_data_changed(height, std::move(key_changes));
        },
        [this] { startup_.enter(StartupPhase::kInitialized); });
  }

  x23::Async<DbSchedResult> create_snapshot(BlockID prev_block_id,
                                            BlockID block_id,
                                            BlockExecutionMode mode);
  x23::Async<RPCError> eventsched_open_block(BlockID block_id);
  x23::Async<DbSchedResult> abandon_snapshot(BlockID block_id);
  x23::Async<RPCError> eventsched_commit_block(BlockID block_id,
                                               const ConsensusValue &value);
  x23::Async<RPCError> eventsched_abandon_block(BlockID block_id);
  x23::Async<DbBlockResult> close_snapshot(BlockID block_id);
  x23::Async<EventBlockResult> eventsched_close_block(BlockID block_id,
                                                      BlockHeight block_height);
  x23::Async<DbBlockResult> commit_snapshot(BlockID block_id,
                                            ConsensusValue value);
  x23::Async<void> finish_block(BlockID block_id, size_t executor_idx);
  x23::Vec<x23::DagNode<void>>
  add_finish_all_executors_nodes(x23::Dag &dag, const PendingBlock &cache,
                                 const x23::DagDeps &deps,
                                 const x23::Vec<x23::DagCleanup> &cleanups);

  x23::Async<void> propose_batch(
      BlockID block_id, x23::span<const SignedTransaction> txs,
      x23::XdrVec<NondeterministicProposalData> &transaction_nominations,
      x23::span<ExecResult> ret_chunk, size_t executor_idx);

  x23::Async<void> multiplex_large_chunk_across_executors(
      BlockID block_id, x23::span<const SignedTransaction> txs,
      x23::Vec<x23::XdrVec<NondeterministicProposalData>> &nomination_chunks,
      x23::span<ExecResult> ret);

  x23::Async<void> propose_batch_in_chunks(
      BlockID block_id, x23::span<SignedTransaction> txs,
      x23::XdrVec<NondeterministicProposalData> &transaction_nominations,
      x23::span<ExecResult> ret);

  x23::Async<ExecResult>
  open_proposal_block(BlockID block_id, BlockExecutionContext block_execution,
                      size_t executor_idx);

  struct InitializeBlockNodes {
    x23::DagNode<DbSchedResult> create_snapshot;
    x23::DagNode<RPCError> open_event;
    x23::Vec<x23::DagNode<ExecResult>> open_proposal_blocks;
    x23::DagNode<bool> initialized;
  };
  struct ScheduleNodes {
    x23::DagNode<void> start_nomination;
    x23::DagCleanup nomination_cleanup;
    x23::Vec<x23::DagNode<void>> schedule_chunks;
    x23::Vec<x23::DagNode<void>> propose_chunks;
    x23::Vec<x23::DagNode<void>> txset_insert_chunks;
    x23::Vec<x23::DagNode<void>> serialize_chunks;
    std::shared_ptr<MerkleTriePrefix> txset_trie;
    x23::DagNode<void> summarize;
    x23::DagNode<void> resize_txs;
  };
  struct FinishNominationNodes {
    x23::Vec<x23::DagNode<void>> finish_executors;
    x23::DagNode<DbBlockResult> close_snapshot;
    x23::DagNode<ProposalTxsHash> proposal_txs_hash;
    x23::DagNode<EventBlockResult> close_event;
    x23::DagNode<SHA256Hash> txset_hash;
    x23::DagNode<void> build_header;
  };

  InitializeBlockNodes add_initialize_block_nodes(
      x23::Dag &dag, const PendingBlock &cache, const x23::DagDeps &deps,
      const x23::DagCleanup &snapshot_cleanup,
      const x23::DagCleanup &event_cleanup,
      const x23::Vec<x23::DagCleanup> &executor_cleanups);
  ScheduleNodes add_schedule_nodes(x23::Dag &dag, PendingBlock &cache,
                                   x23::DagDeps scheduling_deps,
                                   const x23::DagDeps &proposal_deps);
  FinishNominationNodes add_finish_nominating_block_nodes(
      x23::Dag &dag, const DbTip &db_tip, const ProposalContext &context,
      PendingBlock &cache, const x23::DagDeps &proposal_deps,
      const x23::DagDeps &proposal_txs_deps,
      const x23::Vec<x23::DagCleanup> &executor_cleanups,
      const std::shared_ptr<MerkleTriePrefix> &txset_trie,
      const x23::DagDeps &txset_hash_deps);
  x23::Async<void> abandon_block(const PendingBlock &cache);
  x23::Async<JointCommitResult> commit_block(const PendingBlock &cache);

  // Returns [SchedulerValidationOK], [SchedulerValidationInvalid], or
  // [SchedulerValidationExecutorFailed] when an executor could not run a tx.
  x23::Async<SchedulerValidationOutcome>
  validate_batch_chunk(BlockID block_id,
                       x23::span<const ProposedTransaction> txs,
                       size_t executor_idx);

  // Looks up each of [signed_tx_hashes] in the mempool by its exact signed
  // encoding and, for each tx found, writes its [TransactionHash] to the same
  // index of [tx_hashes].
  x23::Async<PreparedValidationChunk> prepare_validation_chunk(
      x23::span<const SignedTransactionHash> signed_tx_hashes,
      x23::span<const NondeterministicProposalData> tx_nominations,
      x23::span<TransactionHash> tx_hashes);

  x23::Async<PreparedAndValidatedChunk> prepare_and_validate_chunk(
      BlockID block_id, x23::span<const SignedTransactionHash> signed_tx_hashes,
      x23::span<const NondeterministicProposalData> tx_nominations,
      x23::span<TransactionHash> tx_hashes);

  x23::Async<SchedulerValidationOutcome>
  multiplex_large_validation_chunk_across_executors(
      BlockID block_id, x23::span<const ProposedTransaction> txs);

  x23::Async<SchedulerValidationOutcome>
  validate_batch(BlockID block_id, const x23::Vec<ProposedTransaction> &txs);

  x23::Async<ExecResult>
  open_validation_block(BlockID block_id, BlockExecutionContext block_execution,
                        size_t executor_idx);

  static void record_submitted_vetted(size_t count);
  static void record_submitted_unvetted(size_t count);
  static void record_nomination_attempt(const NominationTelemetry &telemetry);
  static void record_validation_attempt(SchedulerValidationOutcome outcome,
                                        double duration, size_t tx_count);

  bool increment_num_validations_in_progress()
  {
    bool admitted = false;
    num_validations_in_progress_.rmw([&admitted](int64_t &count) {
      if (count == -1) {
        return;
      }
      ++count;
      admitted = true;
    });
    if (admitted) {
      MempoolMetrics::instance().validation_in_progress_count.record(
          num_validations_in_progress_.load());
    }
    return admitted;
  }

  x23::Async<void> wait_for_validation_gate_open()
  {
    while (true) {
      int64_t current_validations = num_validations_in_progress_.load();
      CHECK_GE(current_validations, -1L);
      if (current_validations != -1) {
        co_return;
      }
      co_await num_validations_in_progress_.wait(current_validations);
    }
  }

  void decrement_num_validations_in_progress()
  {
    num_validations_in_progress_.rmw([](int64_t &count) {
      CHECK_GT(count, 0L);
      --count;
    });
    MempoolMetrics::instance().validation_in_progress_count.record(
        num_validations_in_progress_.load());
    num_validations_in_progress_.broadcast(&default_threadpool());
  }

  x23::Async<bool> close_validation_gate()
  {
    while (true) {
      int64_t current_validations = num_validations_in_progress_.load();
      CHECK_GE(current_validations, -1L);
      if (current_validations == -1) {
        // This is a concurrent call to [close_validation_gate()].
        co_return false;
      }

      bool closed = false;
      num_validations_in_progress_.rmw([&closed](int64_t &count) {
        if (count == 0) {
          count = -1;
          closed = true;
        }
      });
      if (closed) {
        MempoolMetrics::instance().validation_in_progress_count.record(0);
        co_return true;
      }
      co_await num_validations_in_progress_.wait(current_validations);
    }
  }

  void open_validation_gate()
  {
    num_validations_in_progress_.rmw([](int64_t &count) {
      CHECK_EQ(count, -1L);
      count = 0;
    });
    MempoolMetrics::instance().validation_in_progress_count.record(0);
    num_validations_in_progress_.broadcast(&default_threadpool());
  }

  // The first client to each executor, for the per-block calls (open,
  // finish): the executor keeps one state per block, whichever connection a
  // call came on, so each executor gets each of those once.
  x23::span<exec_sched_client_t> one_client_per_executor()
  {
    return x23::span<exec_sched_client_t>(exec_clients_)
        .first(exec_clients_.size() / kNumClientsPerExecutor);
  }

  MempoolDbRpc *db_rpc_;
  MempoolAuthRpc *auth_rpc_;
  const NetworkHash network_hash_;
  const ssize_t mempool_tx_size_limit_;
  const size_t num_exec_shards_;
  const AgeStoreConfig age_store_config_;

  std::unique_ptr<coord_sched_client_t> coord_client_;
  std::shared_ptr<db_sched_client_t> db_sched_client_;
  // [kNumClientsPerExecutor] connections to each of n executors; client [i]
  // reaches executor [i % n]. Batches spread over all of them.
  x23::Vec<exec_sched_client_t> exec_clients_;
  std::unique_ptr<event_sched_client_t> event_sched_client_;
  std::function<void(ExecProposeBatchResult &)> propose_batch_result_test_hook_;
  std::function<x23::Async<void>(BlockHeight, const SignedTransactionBatch &,
                                 bool)>
      submission_auth_test_hook_;
  std::function<void(BlockHeight)> auth_data_wait_test_hook_;
  // Batches go to auth as many small calls, so its reads, decodes and
  // verifies overlap. Matches AuthServer::kMinTxsPerVerifyChunk, so auth
  // verifies each call as one chunk on the calling coroutine.
  static constexpr size_t kAuthRpcTxs = 256;
  // Connections to auth, so that calls are read and answered in parallel.
  static constexpr size_t kAuthConnections = 16;
  std::vector<std::unique_ptr<auth_sched_client_t>> auth_clients_;

  std::shared_ptr<Scheduler> scheduler_;

  // Ensures only one block is nominated at a time.
  x23::CoroLock nominated_block_cache_lock_;
  // Protects accesses to [validated_block_cache_]. If multiple blocks are
  // validated concurrently, [validated_block_cache_] could be accessed in
  // parallel without this lock.
  x23::CoroLock validated_block_cache_lock_;
  // Serializes commits, auth-data updates, and final submission admission.
  x23::CoroLock commit_lock_;
  // Protected by [commit_lock_]. Weak pointers also handle failed or canceled
  // authentication without requiring asynchronous cleanup.
  std::vector<std::weak_ptr<SubmissionAuth>> submission_auth_;
  // [num_validations_in_progress_] is a gate: values > 0 are active
  // validations, 0 means validation is open, and -1 means commit has closed
  // validation admission.
  x23::CoroFutex<int64_t> num_validations_in_progress_{0};
  PendingBlock nominated_block_cache_ = {};
  std::unordered_map<BlockID, PendingBlock> validated_block_cache_;
  DbTip last_committed_block_{};
  // Snapshot of [last_committed_block_] for [schedcoord_get_tip()], published
  // once each tip is fully applied. Null until [finish_init()].
  x23::MVar<std::shared_ptr<const DbTip>> published_tip_;
  x23::CoroFutex<int64_t> auth_data_height_{-1};
  // Set by [disconnect_auth_callback] to release [auth_data_changed] callbacks
  // waiting on [auth_data_height_] for an earlier height.
  std::atomic<bool> auth_callback_disconnecting_ = false;

  std::atomic<ssize_t> pending_detached_coroutines_ = 0;

  Startup startup_;

  std::chrono::steady_clock::time_point last_commit_ =
      std::chrono::steady_clock::now();
  // Start of the last successful commit; empty until the first one.
  std::optional<std::chrono::steady_clock::time_point> last_commit_started_;
};
static_assert(is_SchedulerCoord1<MempoolCoordinatorRpc *, x23::MaybeAsync>);

} // namespace hogd
