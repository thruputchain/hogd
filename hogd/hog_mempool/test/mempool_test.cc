#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <future>
#include <gtest/gtest.h>
#include <initializer_list>
#include <latch>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "address_auth.hh"
#include "auth_card.hh"
#include "auth_claim.hh"
#include "auth_rpc.hh"
#include "built_contracts/contract_loader.h"
#include "built_contracts/deploy_and_transfer.h"
#include "built_contracts/fibonacci.h"
#include "consensus.hh"
#include "contract.hh"
#include "db_sched.hh"
#include "exec_result.hh"
#include "exec_sched.hh"
#include "genesis.hh"
#include "header.hh"
#include "hogd/base/chunked_vector.h"
#include "hogd/base/coropoll.h"
#include "hogd/base/daemon_process_test.h"
#include "hogd/base/log.h"
#include "hogd/base/network_hash.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/string.h"
#include "hogd/base/test.h"
#include "hogd/base/test_support/parallel_batch.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/crypto/crypto.h"
#include "hogd/crypto/domain_separators.h"
#include "hogd/devnode/block_driver.h"
#include "hogd/genesis/genesis_block.h"
#include "hogd/genesis/genesis_configuration.h"
#include "hogd/genesis/genesis_constants.h"
#include "hogd/genesis/genesis_test_util.h"
#include "hogd/hog_db/rpc_context.h"
#include "hogd/hog_db/rpc_from_sched.h"
#include "hogd/hog_db/status.h"
#include "hogd/hog_exec/common/limits.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/runtime/contract_trait_client.h"
#include "hogd/hog_mempool/config_hash.h"
#include "hogd/hog_mempool/registration.h"
#include "hogd/hog_mempool/rpc_from_auth.h"
#include "hogd/hog_mempool/rpc_from_coord.h"
#include "hogd/hog_mempool/rpc_from_db.h"
#include "hogd/hog_mempool/rpc_from_event.h"
#include "hogd/hog_mempool/rpc_from_gateway.h"
#include "hogd/hog_mempool/scheduler.h"
#include "hogd/hog_mempool/shared.h"
#include "hogd/hog_mempool/test/infra.h"
#include "hogd/hog_mempool/test/scheduler_checks.h"
#include "hogd/hog_mempool/test/txs.h"
#include "hogd/http/http.h"
#include "hogd/http/http_test.h"
#include "hogd/init.h"
#include "hogd/metrics/health.h"
#include "hogd/metrics/operator_rpc.h"
#include "hogd/metrics/shared.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "hogd/version.h"
#include "hogd/xdr/protocol_token.h"
#include "integration.hh"
#include "operator.hh"
#include "parallel.hh"
#include "proposal.hh"
#include "proposal_hash.h"
#include "rpc_types.hh"
#include "sched_coord.hh"
#include "sched_db.hh"
#include "sched_event.hh"
#include "sched_gateway.hh"
#include "transaction.hh"
#include "types.hh"
#include "validator.hh"
#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/corosync.h"
#include "x23/rpc_common.h" // NOLINT(misc-include-cleaner)
#include "x23/serialize.h"
#include "x23/tests/death_test.h"
#include "x23/vec.h"
#include "x23/x23.h"

namespace hogd {

namespace {

constexpr size_t kNumTxs = 100;

using deploy_and_transfer_client_t =
    ContractTraitClient<deploy_and_transfer::DeployAndTransfer>;

SHA256Hash
make_test_nonce(uint64_t value)
{
  return sha256(value);
}

std::tuple<int64_t, uint64_t>
make_amount(int128_t amount)
{
  return std::make_tuple(amount >> 64, amount & 0xffffffffffffffffULL);
}

ValidatorID
make_validator_id(uint8_t value)
{
  ValidatorID validator_id{};
  validator_id.fill(value);
  return validator_id;
}

SchedulerProposalResult
propose_block(MempoolTestInfra &server, const DbTip &parent,
              ProposalContext context = {})
{
  context.protocol = 0;
  return server.mempool_coord_rpc().schedulercoord_propose_block(
      parent.id, std::move(context))();
}

ConsensusValue
consensus_value(const DbTip &parent, const Proposal &proposal)
{
  return ConsensusValue{.protocol = 0,
                        .ext = {},
                        .prev_hash = sha256(parent.value),
                        .proposal_header = proposal.header,
                        .proposal_txs_hash = proposal_txs_compatibility_hash(
                            proposal.transactions),
                        .upgrades = {}};
}

// Like a coordinator validating a peer's proposal, compare the returned
// header before binding the candidate to the proposed value.
SchedulerValidationResult
validate_block(MempoolCoordinatorRpc &rpc, BlockID parent, Proposal proposal)
{
  const auto &header = proposal.header;
  SchedulerValidationInput input{
      .network_hash = header.network_hash,
      .block_height = header.block_height,
      .context = {.protocol = 0,
                  .proposer = header.proposer,
                  .block_timepoint = header.block_timepoint},
      .transactions = std::move(proposal.transactions),
  };
  auto result = rpc.schedulercoord_validate_block(parent, std::move(input))();
  if (result.outcome() == SchedulerValidationOutcome::SchedulerValidationOK &&
      result.block().header != header) {
    rpc.schedulercoord_discard_block(result.block().block_id)();
    return SchedulerValidationResult(
        SchedulerValidationOutcome::SchedulerValidationInvalid);
  }
  return result;
}

SchedulerCommitOutcome
commit_block(MempoolTestInfra &server, const DbTip &parent,
             const SchedulerProposedBlock &proposed)
{
  return server.mempool_coord_rpc().schedulercoord_commit_block(
      proposed.block_id, consensus_value(parent, proposed.proposal))();
}

SchedulerCommitOutcome
commit_block(MempoolTestInfra &server, BlockID block_id, const DbTip &parent,
             const Proposal &proposal)
{
  return server.mempool_coord_rpc().schedulercoord_commit_block(
      block_id, consensus_value(parent, proposal))();
}

// The run of one empty chunk a block that changed no auth data arrives as.
KeyChangeChunk
empty_height(BlockHeight height)
{
  return KeyChangeChunk{.height = height,
                        .chunk_index = 0,
                        .chunk_count = 1,
                        .changes = {}};
}

} // namespace

TEST(Mempool, ProposalTxsCompatibilityHashGoldenVector)
{
  ProposalTxs txs{};
  txs.signed_hash.segment_tokens = {1, 2};
  txs.signed_hash.segment_bytes = {4, 8};
  txs.signed_hash.xdr = {0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3};
  txs.nondeterministic_data.segment_tokens = {1};
  txs.nondeterministic_data.segment_bytes = {4};
  txs.nondeterministic_data.xdr = {0xde, 0xad, 0xbe, 0xef};

  // Shared with chuckd's TestHashProposalTxsFastCompatibilityVector and the
  // coordinator's proposal_txs_hash_golden_vector.
  const ProposalTxsHash expected = {
      0x55, 0x6a, 0xf4, 0x47, 0x8a, 0x82, 0xe4, 0x99, 0x1f, 0x0e, 0x59,
      0x42, 0xaf, 0xce, 0x8b, 0x66, 0xe6, 0x83, 0x4c, 0xb4, 0xec, 0xf8,
      0x82, 0x65, 0xd8, 0xac, 0xa7, 0x48, 0x5d, 0x2d, 0x3e, 0xa3,
  };
  EXPECT_EQ(proposal_txs_compatibility_hash(txs), expected);
  EXPECT_NE(sha256(txs), expected);
}

// Shared with chuckd's TestHashParallelBatchVectors and the coordinator's
// hash_parallel_batch_golden_vectors. The last two have multi-byte counts.
TEST(Mempool, ParallelBatchHashGoldenVectors)
{
  const SHA256Hash expected_empty = {
      0xe9, 0xd1, 0xec, 0xea, 0x10, 0x86, 0x05, 0xd0, 0x61, 0xcb, 0x8d,
      0xaf, 0xb3, 0x96, 0x2b, 0x43, 0xc9, 0xf9, 0x66, 0xd0, 0xe0, 0xb5,
      0x6b, 0xb7, 0x6a, 0x4f, 0xb9, 0x0b, 0xb0, 0x02, 0xbf, 0x0d,
  };
  EXPECT_EQ(hash_parallel_batch_compatibility(ParallelBatch{}), expected_empty);

  ParallelBatch multibyte{};
  multibyte.segment_tokens = {63, 300, 70000};
  multibyte.segment_bytes = {1, 2, 3};
  multibyte.xdr = {1, 2, 3, 4, 5, 6};
  const SHA256Hash expected_multibyte = {
      0x51, 0xe3, 0x89, 0x59, 0x81, 0x61, 0x4d, 0x63, 0x5e, 0x2c, 0xed,
      0xc6, 0x9a, 0xae, 0x85, 0xc4, 0xe1, 0x49, 0x06, 0x3d, 0x2b, 0x05,
      0xb8, 0x95, 0x7c, 0xb2, 0x51, 0x00, 0x84, 0xe8, 0x68, 0x90,
  };
  EXPECT_EQ(hash_parallel_batch_compatibility(multibyte), expected_multibyte);

  ParallelBatch many_segments{};
  for (uint32_t i = 0; i < 64; ++i) {
    many_segments.segment_tokens.push_back(i);
    many_segments.segment_bytes.push_back(1);
  }
  many_segments.segment_bytes[0] = 300;
  many_segments.segment_bytes[1] = 70000;
  for (uint32_t j = 0; j < 70362; ++j)
    many_segments.xdr.push_back(static_cast<uint8_t>(j % 251));
  const SHA256Hash expected_many_segments = {
      0x9f, 0xd6, 0xa1, 0x93, 0x8f, 0x57, 0x79, 0x4d, 0x14, 0x75, 0x83,
      0x68, 0xf5, 0xa6, 0xe7, 0xbf, 0xcc, 0x82, 0x90, 0x05, 0x22, 0x31,
      0x89, 0x1d, 0x20, 0xba, 0x9e, 0xc6, 0x90, 0xf3, 0x7a, 0x6d,
  };
  EXPECT_EQ(hash_parallel_batch_compatibility(many_segments),
            expected_many_segments);
}

// The token counts are part of the preimage, though no segment hash reads them.
TEST(Mempool, ParallelBatchHashBindsSegmentTokens)
{
  ParallelBatch batch{};
  batch.segment_tokens = {2, 2};
  batch.segment_bytes = {8, 8};
  batch.xdr = {0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 4};
  ParallelBatch recounted = batch;
  recounted.segment_tokens = {1, 3};

  EXPECT_NE(hash_parallel_batch_compatibility(batch),
            hash_parallel_batch_compatibility(recounted));
}

// Swapping two segments reverses the transaction order and changes the hash.
TEST(Mempool, ProposalTxsCompatibilityHashBindsTransactionOrder)
{
  const SignedTransactionHash first_hash = sha256(uint64_t{1});
  const SignedTransactionHash second_hash = sha256(uint64_t{2});
  const ParallelBatch first_segment =
      t_to_parallel_batch(SignedTransactionHashBatch{first_hash})();
  const ParallelBatch second_segment =
      t_to_parallel_batch(SignedTransactionHashBatch{second_hash})();

  ProposalTxs first_order{};
  first_order.signed_hash.segment_tokens = {1, 1};
  first_order.signed_hash.segment_bytes = {first_segment.segment_bytes[0],
                                           second_segment.segment_bytes[0]};
  first_order.signed_hash.xdr = first_segment.xdr;
  first_order.signed_hash.xdr += second_segment.xdr;
  first_order.nondeterministic_data =
      t_to_parallel_batch(x23::XdrVec<NondeterministicProposalData>{
          NondeterministicProposalData{}, NondeterministicProposalData{}})();

  ProposalTxs swapped_order = first_order;
  swapped_order.signed_hash.xdr = second_segment.xdr;
  swapped_order.signed_hash.xdr += first_segment.xdr;

  SignedTransactionHashBatch decoded_first_order;
  ASSERT_TRUE(parallel_batch_to_t(first_order.signed_hash, decoded_first_order,
                                  kNoBatchSizeLimit)());
  SignedTransactionHashBatch decoded_swapped_order;
  ASSERT_TRUE(parallel_batch_to_t(swapped_order.signed_hash,
                                  decoded_swapped_order, kNoBatchSizeLimit)());
  EXPECT_EQ(decoded_first_order,
            (SignedTransactionHashBatch{first_hash, second_hash}));
  EXPECT_EQ(decoded_swapped_order,
            (SignedTransactionHashBatch{second_hash, first_hash}));

  EXPECT_NE(proposal_txs_compatibility_hash(first_order),
            proposal_txs_compatibility_hash(swapped_order));
}

// Combined by XOR, the two batch hashes kept the commitment when batches of
// the same shape traded places.
TEST(Mempool, ProposalTxsCompatibilityHashBindsBatchPositions)
{
  const ParallelBatch first =
      t_to_parallel_batch(SignedTransactionHashBatch{sha256(uint64_t{1})})();
  const ParallelBatch second =
      t_to_parallel_batch(SignedTransactionHashBatch{sha256(uint64_t{2})})();

  ProposalTxs txs{};
  txs.signed_hash = first;
  txs.nondeterministic_data = second;
  ProposalTxs swapped{};
  swapped.signed_hash = second;
  swapped.nondeterministic_data = first;

  EXPECT_NE(proposal_txs_compatibility_hash(txs),
            proposal_txs_compatibility_hash(swapped));
}

TEST(Mempool, LookupBeforeReadyPreservesRequestCardinality)
{
  MempoolCoordinatorRpc coordinator(/*db_rpc=*/nullptr, /*auth_rpc=*/nullptr,
                                    NetworkHash{}, /*mempool_tx_size_limit=*/0);
  SignedTransactionHashBatch signed_hashes;
  signed_hashes.resize(2);

  auto result = coordinator.schedcoord_lookup_transactions(signed_hashes);

  ASSERT_EQ(result.size(), signed_hashes.size());
  EXPECT_FALSE(result[0]);
  EXPECT_FALSE(result[1]);

  TransactionHashBatch hashes;
  hashes.resize(2);

  result = coordinator.lookup_transactions_by_body(hashes);

  ASSERT_EQ(result.size(), hashes.size());
  EXPECT_FALSE(result[0]);
  EXPECT_FALSE(result[1]);
}

// Early callers get an ordinary answer over the wire.
TEST(Mempool, TipAndGenesisRpcsBeforeIntroAreRecoverable)
{
  RpcServer<MempoolCoordinatorRpc> server(/*db_rpc=*/nullptr,
                                          /*auth_rpc=*/nullptr, NetworkHash{},
                                          /*mempool_tx_size_limit=*/0);
  const uint16_t port = server.start_server(x23::HostPort{"127.0.0.1", 0});
  auto client = create_client<SchedulerCoord1>("127.0.0.1", port)().value();

  EXPECT_EQ(client.schedcoord_get_tip()().outcome(),
            SchedulerGetTipOutcome::SchedulerGetTipNoGenesisBlock);
  EXPECT_EQ(client.schedcoord_load_genesis_configuration(
                GenesisConfiguration{})(),
            DbSchedResult::DbSchedResultError);

  // The server is still up and still answering on the same connection.
  client.schedulercoord_null()();
  EXPECT_EQ(client.schedcoord_get_tip()().outcome(),
            SchedulerGetTipOutcome::SchedulerGetTipNoGenesisBlock);
}

TEST(Mempool, SubmitUnvettedWithOutcomesBeforeReadyPreservesCardinality)
{
  MempoolCoordinatorRpc coordinator(/*db_rpc=*/nullptr, /*auth_rpc=*/nullptr,
                                    NetworkHash{}, /*mempool_tx_size_limit=*/0);
  MempoolGatewayRpc gateway(&coordinator);
  SignedTransactionBatch txs;
  txs.resize(2);

  const SchedGatewaySubmitOutcomeBatch outcomes =
      gateway.schedgateway_submit_tx_batch(t_to_parallel_batch(txs)())()
          .outcomes();

  ASSERT_EQ(outcomes.size(), txs.size());
  EXPECT_EQ(outcomes[0],
            SchedGatewaySubmitOutcome::SchedGatewaySubmitRetryable);
  EXPECT_EQ(outcomes[1],
            SchedGatewaySubmitOutcome::SchedGatewaySubmitRetryable);
}

TEST(Mempool, SubmitUnvettedWithOutcomesRejectsMalformedBatch)
{
  MempoolCoordinatorRpc coordinator(/*db_rpc=*/nullptr, /*auth_rpc=*/nullptr,
                                    NetworkHash{}, /*mempool_tx_size_limit=*/0);
  MempoolGatewayRpc gateway(&coordinator);
  SignedTransactionBatch txs;
  txs.resize(1);
  ParallelSignedTransactionBatch batch = t_to_parallel_batch(txs)();
  ASSERT_EQ(batch.segment_tokens.size(), 1UL);
  batch.segment_tokens[0]++;

  EXPECT_EQ(gateway.schedgateway_submit_tx_batch(std::move(batch))().outcome(),
            SchedGatewaySubmitBatchOutcome::SchedGatewaySubmitBatchMalformed);
}

TEST(Mempool, RejectsUnfundedPubkeyAccountAfterAuthentication)
{
  auto [raw_public_key, raw_secret_key] = ed25519_keygen();
  PublicKey public_key(CryptographicScheme::Ed25519);
  public_key.ed25519() = raw_public_key;
  SecretKey secret_key(CryptographicScheme::Ed25519);
  secret_key.ed25519() = raw_secret_key;
  PubkeyAccountPreimage preimage =
      make_pubkey_account_preimage(public_key, /*nonce=*/42);
  const std::optional<ContractAddress> address = pubkey_auth_address(preimage);
  if (!address.has_value()) {
    ADD_FAILURE() << "failed to derive pubkey auth address";
    return;
  }

  fib_client_t fib_client(*address);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);
  AuthClaim claim(AuthClaimType::kPubkeySignature);
  claim.pubkey_preimage() = preimage;
  txs[0].tx.auth_claim = std::move(claim);
  txs[0].pubkey_claim_key = public_key;
  txs[0].signatures.push_back(make_signature(secret_key, txs[0].tx,
                                             /*public_key_id=*/0,
                                             MempoolTestInfra::kNetworkHash));

  MempoolTestInfra server;
  MempoolGatewayRpc gateway(&server.mempool_coord_rpc());
  const ssize_t auth_failures_before =
      MempoolMetrics::instance().auth_failed_tx_count.value();

  const SchedGatewaySubmitOutcomeBatch outcomes =
      gateway
          .schedgateway_submit_tx_batch(t_to_parallel_batch(std::move(txs))())()
          .outcomes();

  ASSERT_EQ(outcomes.size(), 1UL);
  EXPECT_EQ(outcomes[0], SchedGatewaySubmitOutcome::SchedGatewaySubmitUnfunded);
  EXPECT_EQ(MempoolMetrics::instance().auth_failed_tx_count.value(),
            auth_failures_before);
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
}

TEST(Mempool, EventStartupTimesOutWithoutCanonicalTip)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });

  X23_ASSERT_DEATH(MempoolEventRpc::wait_for_registration_for(
                       std::chrono::milliseconds(20)),
                   "event startup timed out waiting for canonical tip");
}

TEST(Mempool, EventStartupTimesOutWithoutActivation)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });
  ConsensusValue value{};
  value.proposal_header.block_height = 7;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 70, .consensus_value = value});

  X23_ASSERT_DEATH(MempoolEventRpc::wait_for_registration_for(
                       std::chrono::milliseconds(20)),
                   "event startup timed out waiting for activation");
}

TEST(Mempool, EventPreparedCardIsUnavailableBeforeActivation)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });
  ConsensusValue value{};
  value.proposal_header.block_height = 7;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 70, .consensus_value = value});

  EventCard card{.protocol = version::kHogdProtocol(),
                 .address_for_exec = "127.0.0.1:1",
                 .address_for_sched = "127.0.0.1:2"};
  auto prepared = MempoolEventRpc::schedevent_prepare_event(card);
  ASSERT_EQ(prepared.outcome(), EventPrepareOutcome::EventPrepareOK);
  EXPECT_FALSE(registration.event_registered(nullptr));
}

TEST(Mempool, EventSameCardPrepareRetryPreservesPendingSnapshot)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });
  ConsensusValue value{};
  value.proposal_header.block_height = 7;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 70, .consensus_value = value});
  EventCard card{.protocol = version::kHogdProtocol(),
                 .address_for_exec = "127.0.0.1:1",
                 .address_for_sched = "127.0.0.1:2"};

  auto first = MempoolEventRpc::schedevent_prepare_event(card);
  ASSERT_EQ(first.outcome(), EventPrepareOutcome::EventPrepareOK);
  auto idempotent = MempoolEventRpc::schedevent_prepare_event(card);
  ASSERT_EQ(idempotent.outcome(), EventPrepareOutcome::EventPrepareOK);
  EXPECT_EQ(idempotent.snapshot().token, first.snapshot().token);
  EXPECT_EQ(idempotent.snapshot().tip, first.snapshot().tip);

  ConsensusValue changed_value = value;
  changed_value.proposal_header.block_height = 8;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 80, .consensus_value = changed_value});
  auto lost_reply_retry = MempoolEventRpc::schedevent_prepare_event(card);
  ASSERT_EQ(lost_reply_retry.outcome(), EventPrepareOutcome::EventPrepareOK);
  EXPECT_EQ(lost_reply_retry.snapshot().token, first.snapshot().token);
  EXPECT_EQ(lost_reply_retry.snapshot().tip, first.snapshot().tip);
  auto activation =
      MempoolEventRpc::schedevent_activate_event(lost_reply_retry.snapshot());
  ASSERT_EQ(activation.outcome(), EventActivationOutcome::EventActivationRetry);
  EXPECT_EQ(activation.current_tip().block_id, 80);

  auto refreshed = MempoolEventRpc::schedevent_prepare_event(card);
  ASSERT_EQ(refreshed.outcome(), EventPrepareOutcome::EventPrepareOK);
  EXPECT_GT(refreshed.snapshot().token, first.snapshot().token);
  EXPECT_EQ(refreshed.snapshot().tip.block_id, 80);
  EXPECT_EQ(refreshed.snapshot().tip.consensus_value, changed_value);
  EXPECT_EQ(
      MempoolEventRpc::schedevent_activate_event(first.snapshot()).outcome(),
      EventActivationOutcome::EventActivationError);
  EXPECT_EQ(MempoolEventRpc::schedevent_activate_event(refreshed.snapshot())
                .outcome(),
            EventActivationOutcome::EventActivationOK);
}

TEST(Mempool, DifferentEventCardDoesNotReplacePendingRegistration)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });
  ConsensusValue value{};
  value.proposal_header.block_height = 7;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 70, .consensus_value = value});
  EventCard first{.protocol = version::kHogdProtocol(),
                  .address_for_exec = "127.0.0.1:1",
                  .address_for_sched = "127.0.0.1:2"};
  EventCard contender{.protocol = version::kHogdProtocol(),
                      .address_for_exec = "127.0.0.1:3",
                      .address_for_sched = "127.0.0.1:4"};

  auto prepared = MempoolEventRpc::schedevent_prepare_event(first);
  ASSERT_EQ(prepared.outcome(), EventPrepareOutcome::EventPrepareOK);
  EXPECT_EQ(MempoolEventRpc::schedevent_prepare_event(contender).outcome(),
            EventPrepareOutcome::EventPrepareError);
  EXPECT_EQ(
      MempoolEventRpc::schedevent_activate_event(prepared.snapshot()).outcome(),
      EventActivationOutcome::EventActivationOK);
  EventCard registered;
  ASSERT_TRUE(registration.event_registered(&registered));
  EXPECT_EQ(registered, first);
}

TEST(Mempool, EventActivationRetryAfterLostSuccessReplyIsIdempotent)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });
  ConsensusValue value{};
  value.proposal_header.block_height = 7;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 70, .consensus_value = value});
  EventCard card{.protocol = version::kHogdProtocol(),
                 .address_for_exec = "127.0.0.1:1",
                 .address_for_sched = "127.0.0.1:2"};
  auto first = MempoolEventRpc::schedevent_prepare_event(card);
  auto retry = MempoolEventRpc::schedevent_prepare_event(card);
  ASSERT_EQ(first.outcome(), EventPrepareOutcome::EventPrepareOK);
  ASSERT_EQ(retry.outcome(), EventPrepareOutcome::EventPrepareOK);

  EXPECT_EQ(
      MempoolEventRpc::schedevent_activate_event(retry.snapshot()).outcome(),
      EventActivationOutcome::EventActivationOK);
  EXPECT_EQ(
      MempoolEventRpc::schedevent_activate_event(first.snapshot()).outcome(),
      EventActivationOutcome::EventActivationOK);
  EventCard registered;
  ASSERT_TRUE(registration.event_registered(&registered));
  EXPECT_EQ(registered, card);
}

TEST(Mempool, EventPrepareUsesTypedPreGenesisAndInvalidTipOutcomes)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });
  EventCard card{.protocol = version::kHogdProtocol(),
                 .address_for_exec = "127.0.0.1:1",
                 .address_for_sched = "127.0.0.1:2"};

  EXPECT_EQ(MempoolEventRpc::schedevent_prepare_event(card).outcome(),
            EventPrepareOutcome::EventPrepareNotReady);
  ConsensusValue pregenesis{};
  pregenesis.proposal_header.block_height = -1;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = std::numeric_limits<BlockID>::max(),
                        .consensus_value = pregenesis});
  for (size_t retry = 0; retry < 3; ++retry) {
    EXPECT_EQ(MempoolEventRpc::schedevent_prepare_event(card).outcome(),
              EventPrepareOutcome::EventPrepareNotReady);
    EXPECT_FALSE(registration.event_registered(nullptr));
  }

  ConsensusValue invalid = pregenesis;
  invalid.proposal_header.block_height = -2;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 0, .consensus_value = invalid});
  EXPECT_EQ(MempoolEventRpc::schedevent_prepare_event(card).outcome(),
            EventPrepareOutcome::EventPrepareError);
  EXPECT_FALSE(registration.event_registered(nullptr));
}

TEST(Mempool, EventPrepareRejectsMismatchedProtocol)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });
  ConsensusValue value{};
  value.proposal_header.block_height = 7;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 70, .consensus_value = value});
  EventCard card{.protocol = protocol_from_text("hogp/not-this-binary"),
                 .address_for_exec = "127.0.0.1:1",
                 .address_for_sched = "127.0.0.1:2"};
  EXPECT_EQ(MempoolEventRpc::schedevent_prepare_event(card).outcome(),
            EventPrepareOutcome::EventPrepareError);
  EXPECT_FALSE(registration.event_registered(nullptr));
}

TEST(Mempool, ActivatedEventRejectsDifferentCardAndAcceptsSameSnapshot)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });
  ConsensusValue value{};
  value.proposal_header.block_height = 7;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 70, .consensus_value = value});

  EventCard first{.protocol = version::kHogdProtocol(),
                  .address_for_exec = "127.0.0.1:1",
                  .address_for_sched = "127.0.0.1:2"};
  auto first_prepared = MempoolEventRpc::schedevent_prepare_event(first);
  ASSERT_EQ(first_prepared.outcome(), EventPrepareOutcome::EventPrepareOK);
  ASSERT_EQ(MempoolEventRpc::schedevent_activate_event(
                first_prepared.snapshot())
                .outcome(),
            EventActivationOutcome::EventActivationOK);
  ASSERT_TRUE(registration.event_registered(nullptr));

  EventCard replacement{.protocol = version::kHogdProtocol(),
                        .address_for_exec = "127.0.0.1:3",
                        .address_for_sched = "127.0.0.1:4"};
  auto replacement_prepared =
      MempoolEventRpc::schedevent_prepare_event(replacement);
  EXPECT_EQ(replacement_prepared.outcome(),
            EventPrepareOutcome::EventPrepareError);
  EXPECT_EQ(MempoolEventRpc::schedevent_activate_event(
                first_prepared.snapshot())
                .outcome(),
            EventActivationOutcome::EventActivationOK);
  EventCard registered;
  ASSERT_TRUE(registration.event_registered(&registered));
  EXPECT_EQ(registered, first);
}

TEST(Mempool, RegisteredEventSameCardRepreparesAtAdvancedCanonicalTip)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });
  ConsensusValue first_value{};
  first_value.proposal_header.block_height = 7;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 70, .consensus_value = first_value});
  EventCard card{.protocol = version::kHogdProtocol(),
                 .address_for_exec = "127.0.0.1:1",
                 .address_for_sched = "127.0.0.1:2"};
  auto first = MempoolEventRpc::schedevent_prepare_event(card);
  ASSERT_EQ(first.outcome(), EventPrepareOutcome::EventPrepareOK);
  ASSERT_EQ(
      MempoolEventRpc::schedevent_activate_event(first.snapshot()).outcome(),
      EventActivationOutcome::EventActivationOK);

  ConsensusValue next_value = first_value;
  next_value.proposal_header.block_height = 8;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 80, .consensus_value = next_value});
  auto refreshed = MempoolEventRpc::schedevent_prepare_event(card);

  ASSERT_EQ(refreshed.outcome(), EventPrepareOutcome::EventPrepareOK);
  EXPECT_GT(refreshed.snapshot().token, first.snapshot().token);
  EXPECT_EQ(refreshed.snapshot().tip.block_id, 80);
  EXPECT_EQ(MempoolEventRpc::schedevent_activate_event(refreshed.snapshot())
                .outcome(),
            EventActivationOutcome::EventActivationOK);
}

TEST(Mempool, EventActivationRejectsChangedCanonicalTip)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });
  ConsensusValue first_value{};
  first_value.proposal_header.block_height = 7;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 70, .consensus_value = first_value});
  EventCard card{.protocol = version::kHogdProtocol(),
                 .address_for_exec = "127.0.0.1:1",
                 .address_for_sched = "127.0.0.1:2"};
  auto prepared = MempoolEventRpc::schedevent_prepare_event(card);
  ASSERT_EQ(prepared.outcome(), EventPrepareOutcome::EventPrepareOK);

  ConsensusValue changed_value = first_value;
  changed_value.proposal_header.block_height = 8;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 80, .consensus_value = changed_value});
  auto activated =
      MempoolEventRpc::schedevent_activate_event(prepared.snapshot());
  ASSERT_EQ(activated.outcome(), EventActivationOutcome::EventActivationRetry);
  EXPECT_EQ(activated.current_tip().block_id, 80);
  EXPECT_FALSE(registration.event_registered(nullptr));
}

TEST(Mempool, EventActivationRejectsModifiedPreparedSnapshot)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });
  ConsensusValue value{};
  value.proposal_header.block_height = 7;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 70, .consensus_value = value});
  EventCard card{.protocol = version::kHogdProtocol(),
                 .address_for_exec = "127.0.0.1:1",
                 .address_for_sched = "127.0.0.1:2"};
  auto prepared = MempoolEventRpc::schedevent_prepare_event(card);
  ASSERT_EQ(prepared.outcome(), EventPrepareOutcome::EventPrepareOK);

  EventRegistrationSnapshot modified = prepared.snapshot();
  modified.tip.block_id = 71;
  auto activated = MempoolEventRpc::schedevent_activate_event(modified);
  EXPECT_EQ(activated.outcome(), EventActivationOutcome::EventActivationError);
  EXPECT_FALSE(registration.event_registered(nullptr));
}

TEST(Mempool, ExactTipActivationPublishesPreparedCard)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });
  ConsensusValue value{};
  value.proposal_header.block_height = 7;
  registration.publish_event_canonical_tip(
      EventCanonicalTip{.block_id = 70, .consensus_value = value});
  EventCard card{.protocol = version::kHogdProtocol(),
                 .address_for_exec = "127.0.0.1:1",
                 .address_for_sched = "127.0.0.1:2"};
  auto prepared = MempoolEventRpc::schedevent_prepare_event(card);
  ASSERT_EQ(prepared.outcome(), EventPrepareOutcome::EventPrepareOK);
  auto activated =
      MempoolEventRpc::schedevent_activate_event(prepared.snapshot());
  ASSERT_EQ(activated.outcome(), EventActivationOutcome::EventActivationOK);
  EventCard registered;
  ASSERT_TRUE(registration.event_registered(&registered));
  EXPECT_EQ(registered, card);
}

TEST(Mempool, ShutdownBeforeReadyIsNoop)
{
  MempoolCoordinatorRpc coordinator(/*db_rpc=*/nullptr, /*auth_rpc=*/nullptr,
                                    NetworkHash{}, /*mempool_tx_size_limit=*/0);

  coordinator.schedulercoord_shutdown();
}

// An auth server subscribes to the db before it registers, so it needs the
// shards and the network hash without registering; registering is what lets
// the mempool start serving the coordinator (issue #1927).
TEST(MempoolAuthRpc, GetAuthInfoDoesNotRegisterAuth)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });
  const ShardCard shard{.protocol = version::kHogdProtocol(),
                        .address_for_auth = "127.0.0.1:3"};
  registration.register_shard(shard);
  NetworkHash network_hash{};
  network_hash[0] = 7;
  registration.set_network_hash(network_hash);

  IntroAuthResult auth_info =
      MempoolAuthRpc::mempoolauth_get_auth_info(version::kHogdProtocol());
  ASSERT_EQ(auth_info.outcome(), IntroAuthOutcome::kSuccess);
  ASSERT_EQ(auth_info.success().shards.size(), 1U);
  EXPECT_EQ(auth_info.success().shards[0], shard);
  EXPECT_EQ(auth_info.success().network_hash, network_hash);
  EXPECT_FALSE(registration.auth_registered(/*card=*/nullptr));

  IntroAuthResult wrong_protocol =
      MempoolAuthRpc::mempoolauth_get_auth_info(ProtocolCommit{});
  EXPECT_EQ(wrong_protocol.outcome(), IntroAuthOutcome::kFailure);
}

// Only one auth server is supported. The mempool builds its auth client from
// the first registered card and never rebuilds it, so a second registration
// must fail rather than replace the card (issue #2816).
TEST(MempoolAuthRpc, SecondIntroAuthFails)
{
  Registration &registration = Registration::registration();
  registration.clear();
  x23::Defer cleanup([&registration] { registration.clear(); });

  const AuthCard first{.protocol = version::kHogdProtocol(),
                       .upid = {},
                       .address_for_db = "127.0.0.1:1",
                       .address_for_mempool = "127.0.0.1:2"};
  IntroAuthResult first_intro = MempoolAuthRpc::mempoolauth_intro_auth(first);
  ASSERT_EQ(first_intro.outcome(), IntroAuthOutcome::kSuccess);

  const AuthCard second{.protocol = version::kHogdProtocol(),
                        .upid = {},
                        .address_for_db = "127.0.0.1:3",
                        .address_for_mempool = "127.0.0.1:4"};
  IntroAuthResult second_intro = MempoolAuthRpc::mempoolauth_intro_auth(second);
  EXPECT_EQ(second_intro.outcome(), IntroAuthOutcome::kFailure);

  AuthCard registered;
  ASSERT_TRUE(registration.auth_registered(&registered));
  EXPECT_EQ(registered, first);
}

TEST(MempoolAuthRpc, AuthCallbackBlocksUntilRegistration)
{
  MempoolAuthRpc auth_rpc;
  constexpr BlockHeight kDbTip = 4;
  std::vector<BlockHeight> callback_height;
  std::latch update_finished(1);

  // We run [auth_rpc.mempoolauth_auth_data_changed_chunk()] in a separate
  // thread as it blocks until a callback is registered.
  [](MempoolAuthRpc &auth_rpc, std::latch &update_finished) -> x23::Detached {
    co_await default_threadpool().bg();
    co_await auth_rpc.mempoolauth_auth_data_changed_chunk(empty_height(kDbTip));
    update_finished.count_down();
  }(auth_rpc, update_finished);
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  EXPECT_TRUE(callback_height.empty());

  auth_rpc.register_callback(
      [&callback_height](BlockHeight height,
                         ChunkedVector<KeyChangeBatch> /*key_changes*/)
          -> x23::Async<void> {
        callback_height.push_back(height);
        co_return;
      },
      [] {})();

  update_finished.wait();
  auth_rpc.mempoolauth_auth_data_changed_chunk(empty_height(kDbTip + 1))();
  EXPECT_EQ(callback_height.size(), 2);
  EXPECT_EQ(callback_height[0], kDbTip);
  EXPECT_EQ(callback_height[1], kDbTip + 1);
}

TEST(MempoolAuthRpc, StartupUpdatesDoNotCoalesce)
{
  MempoolAuthRpc auth_rpc;
  constexpr BlockHeight kDbTip = 4;
  std::unordered_set<BlockHeight> callback_height;
  x23::CoroLock callback_height_lock;
  std::latch updates_finished(2);

  // We run [auth_rpc.mempoolauth_auth_data_changed_chunk()] in separate threads
  // as they block until a callback is registered.
  [](MempoolAuthRpc &auth_rpc, std::latch &updates_finished) -> x23::Detached {
    co_await default_threadpool().bg();
    co_await auth_rpc.mempoolauth_auth_data_changed_chunk(empty_height(kDbTip));
    updates_finished.count_down();
  }(auth_rpc, updates_finished);
  [](MempoolAuthRpc &auth_rpc, std::latch &updates_finished) -> x23::Detached {
    co_await default_threadpool().bg();
    co_await auth_rpc.mempoolauth_auth_data_changed_chunk(
        empty_height(kDbTip + 1));
    updates_finished.count_down();
  }(auth_rpc, updates_finished);
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  EXPECT_TRUE(callback_height.empty());

  auth_rpc.register_callback(
      [&callback_height, &callback_height_lock](
          BlockHeight height,
          ChunkedVector<KeyChangeBatch> /*key_changes*/) -> x23::Async<void> {
        x23::CoroGuard cg;
        co_await cg(callback_height_lock);

        EXPECT_TRUE(callback_height.insert(height).second);
        co_return;
      },
      [] {})();

  updates_finished.wait();
  EXPECT_EQ(callback_height.size(), 2);
  EXPECT_TRUE(callback_height.contains(kDbTip));
  EXPECT_TRUE(callback_height.contains(kDbTip + 1));
}

TEST(MempoolAuthRpc, UnregisterDrainsAdmittedCallbacks)
{
  MempoolAuthRpc auth_rpc;
  constexpr BlockHeight kDbTip = 4;
  std::latch callback_started(1);
  std::latch allow_callback_finish(1);
  std::latch unregister_started(1);
  std::atomic<size_t> callback_count = 0;

  auth_rpc.register_callback(
      [&](BlockHeight, ChunkedVector<KeyChangeBatch>) -> x23::Async<void> {
        callback_count.fetch_add(1, std::memory_order_relaxed);
        callback_started.count_down();
        allow_callback_finish.wait();
        co_return;
      },
      [] {})();

  std::thread callback_thread([&] {
    auth_rpc.mempoolauth_auth_data_changed_chunk(empty_height(kDbTip + 1))();
  });
  callback_started.wait();

  std::promise<void> unregister_result;
  std::future<void> unregistered = unregister_result.get_future();
  std::thread unregister_thread([&] {
    unregister_started.count_down();
    auth_rpc.unregister_callback()();
    unregister_result.set_value();
  });
  unregister_started.wait();
  EXPECT_EQ(unregistered.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);

  allow_callback_finish.count_down();
  callback_thread.join();
  EXPECT_EQ(unregistered.wait_for(std::chrono::seconds(1)),
            std::future_status::ready);
  unregister_thread.join();
}

#ifdef __cpp_exceptions
TEST(MempoolAuthRpc, UnregisterDrainsThrowingCallback)
{
  MempoolAuthRpc auth_rpc;
  auth_rpc.register_callback(
      [](BlockHeight, ChunkedVector<KeyChangeBatch>) -> x23::Async<void> {
        co_await default_threadpool().bg();
        throw std::runtime_error("reauthentication failed");
      },
      [] {})();

  EXPECT_THROW(auth_rpc.mempoolauth_auth_data_changed_chunk(empty_height(5))(),
               std::runtime_error);

  std::promise<void> unregister_result;
  std::future<void> unregistered = unregister_result.get_future();
  std::thread unregister_thread([&] {
    auth_rpc.unregister_callback()();
    unregister_result.set_value();
  });
  // On failure, returning with [unregister_thread] still joinable aborts the
  // test instead of hanging in join().
  ASSERT_EQ(unregistered.wait_for(std::chrono::seconds(10)),
            std::future_status::ready);
  unregister_thread.join();
}
#endif // __cpp_exceptions

// The auth server forwards consecutive heights concurrently, so a height can
// reach the coordinator before the previous one has been applied. It waits
// for that height instead of failing the mempool.
TEST(Mempool, AuthDataCallbackWaitsForEarlierHeight)
{
  MempoolTestInfra server;
  MempoolCoordinatorRpc &coord = server.mempool_coord_rpc();
  // The fixture commits genesis and the ceremony; wait for the height-1
  // callback before injecting later heights.
  coord.wait_for_block_commit(/*expected_height=*/1)();
  const BlockHeight tip = coord.auth_data_height();
  std::atomic<bool> later_waiting = false;
  std::promise<void> waiting_result;
  std::future<void> waiting = waiting_result.get_future();
  coord.set_auth_data_wait_test_hook([&](BlockHeight height) {
    if (height == tip + 2 && !later_waiting.exchange(true)) {
      waiting_result.set_value();
    }
  });

  std::promise<void> later_result;
  std::future<void> later_applied = later_result.get_future();
  std::thread later_thread([&] {
    coord.auth_data_changed(tip + 2, KeyChangeBatch{})();
    later_result.set_value();
  });
  // On failure, returning with [later_thread] still joinable aborts the test
  // instead of hanging in join().
  ASSERT_EQ(waiting.wait_for(std::chrono::seconds(10)),
            std::future_status::ready);
  EXPECT_EQ(later_applied.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);
  EXPECT_EQ(coord.auth_data_height(), tip);

  coord.auth_data_changed(tip + 1, KeyChangeBatch{})();
  ASSERT_EQ(later_applied.wait_for(std::chrono::seconds(10)),
            std::future_status::ready);
  later_thread.join();
  EXPECT_EQ(coord.auth_data_height(), tip + 2);
  coord.set_auth_data_wait_test_hook({});
}

// Once the auth callback is disconnected, the earlier height a waiting callback
// needs may never be admitted, so the waiting callback gives up rather than
// keep the coordinator from draining.
TEST(Mempool, DisconnectReleasesAuthDataCallbackWaitingForEarlierHeight)
{
  MempoolTestInfra server;
  MempoolCoordinatorRpc &coord = server.mempool_coord_rpc();
  coord.wait_for_block_commit(/*expected_height=*/1)();
  const BlockHeight tip = coord.auth_data_height();
  std::atomic<bool> later_waiting = false;
  std::promise<void> waiting_result;
  std::future<void> waiting = waiting_result.get_future();
  coord.set_auth_data_wait_test_hook([&](BlockHeight height) {
    if (height == tip + 2 && !later_waiting.exchange(true)) {
      waiting_result.set_value();
    }
  });

  std::promise<void> later_result;
  std::future<void> later_returned = later_result.get_future();
  std::thread later_thread([&] {
    coord.auth_data_changed(tip + 2, KeyChangeBatch{})();
    later_result.set_value();
  });
  // On failure, returning with [later_thread] still joinable aborts the test
  // instead of hanging in join().
  ASSERT_EQ(waiting.wait_for(std::chrono::seconds(10)),
            std::future_status::ready);
  EXPECT_EQ(later_returned.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);

  coord.disconnect_auth_callback()();
  ASSERT_EQ(later_returned.wait_for(std::chrono::seconds(10)),
            std::future_status::ready);
  later_thread.join();
  EXPECT_EQ(coord.auth_data_height(), tip);
  coord.set_auth_data_wait_test_hook({});
}

// TODO(jhumphri): Update this test once we implement authentication and
// vetting.
TEST(Mempool, SubmitUnvetted)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);
}

// This submits duplicate txs at the same block height, which tests that the
// mempool scheduler can detect and discard duplicate txs. This does *not* test
// that hog_db detects duplicate uniquifiers.
TEST(Mempool, SubmitUnvettedDuplicateRejectedByMempool)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0], txs[0]})())();
  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);
}

// This submits duplicate txs each at a *different* block height, which tests
// that hog_db can detect and discard duplicate txs. This does *not* test that
// the mempool scheduler detects duplicate txs.
TEST(Mempool, SubmitUnvettedDuplicateRejectedByHogDb)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  constexpr size_t kNumBlocks = 5;
  for (size_t i = 0; i < kNumBlocks; i++) {
    // Change the hash while reusing the uniquifier so that hog_db rejects the
    // replay and the previous successful commit does not override the failure
    // outcome of this new (duplicate) tx.
    txs[0].tx.invocation.gas_limit--;
    server.mempool_coord_rpc().schedulercoord_submit_unvetted(
        t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
    EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);

    SchedulerGetTipResult get_tip =
        server.mempool_coord_rpc().schedcoord_get_tip()();
    ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    DbTip db_tip = get_tip.db_tip();
    EXPECT_EQ(db_tip.value.proposal_header.block_height, i + 1);

    auto res_nominate = propose_block(server, db_tip);
    ASSERT_EQ(res_nominate.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);

    const Proposal &proposal = res_nominate.proposed_block().proposal;
    EXPECT_EQ(proposal.header.block_height, i + 2);

    SignedTransactionBatch parsed_txs;
    EXPECT_TRUE(parallel_batch_to_t(res_nominate.proposed_block().txs,
                                    parsed_txs, kNoBatchSizeLimit)());

    SignedTransactionHashBatch signed_tx_hashes;
    EXPECT_TRUE(parallel_batch_to_t(proposal.transactions.signed_hash,
                                    signed_tx_hashes, kNoBatchSizeLimit)());

    x23::XdrVec<NondeterministicProposalData> tx_nondeterministic_data;
    EXPECT_TRUE(parallel_batch_to_t(proposal.transactions.nondeterministic_data,
                                    tx_nondeterministic_data,
                                    kNoBatchSizeLimit)());

    if (i == 0) {
      // The tx should be included in the nominated block on the first iteration
      // as the tx has never been executed before.
      EXPECT_EQ(parsed_txs.size(), 1UL);
      EXPECT_EQ(parsed_txs[0], txs[0]);

      EXPECT_EQ(signed_tx_hashes.size(), 1UL);
      EXPECT_EQ(signed_tx_hashes[0], sha256(parsed_txs[0]));

      EXPECT_EQ(tx_nondeterministic_data.size(), 1UL);
    }
    else {
      // The tx should not be included in the nominated block on all iterations
      // after the first because it is a duplicate tx. Thus, hog_db should
      // reject the tx's uniquifier as a duplicate, so hog_exec should fail the
      // tx with error code [ExecResultTxNonDeterministicError]. The mempool
      // should then discard the tx and not include it in the nominated block.
      EXPECT_TRUE(parsed_txs.empty());
      EXPECT_TRUE(signed_tx_hashes.empty());
      EXPECT_TRUE(tx_nondeterministic_data.empty());
    }

    auto res_commit =
        commit_block(server, db_tip, res_nominate.proposed_block());
    ASSERT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);
    const SchedulerTransactionOutcome outcome =
        server.mempool_coord_rpc().schedcoord_lookup_transaction_outcomes(
            {sha256(txs[0].tx)})[0];
    EXPECT_EQ(outcome.status,
              i == 0 ? SchedulerTransactionStatus::SchedulerTransactionSucceeded
                     : SchedulerTransactionStatus::SchedulerTransactionRetry);
    EXPECT_EQ(outcome.height, proposal.header.block_height);
  }

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(get_tip.db_tip().value.proposal_header.block_height,
            kNumBlocks + 1);
}

TEST(Mempool, SubmitUnvettedMempoolMaxCapacityLimit)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);

  size_t mempool_tx_size_limit = 1'000;
  SignedTransactionBatch txs =
      generate_unsigned_txs(fib_client, mempool_tx_size_limit + 1);

  MempoolTestInfra server(/*skip_genesis_block=*/false, mempool_tx_size_limit);

  ParallelSignedTransactionBatch batch =
      t_to_parallel_batch(SignedTransactionBatch{txs})();
  MempoolGatewayRpc gateway(&server.mempool_coord_rpc());
  const SchedGatewaySubmitOutcomeBatch outcomes =
      gateway.schedgateway_submit_tx_batch(std::move(batch))().outcomes();
  ASSERT_EQ(outcomes.size(), txs.size());
  for (size_t i = 0; i < mempool_tx_size_limit; i++) {
    EXPECT_EQ(outcomes[i],
              SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  }
  EXPECT_EQ(outcomes.back(),
            SchedGatewaySubmitOutcome::SchedGatewaySubmitRetryable);
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(),
            mempool_tx_size_limit);

  // The legacy endpoint preserves its saturated fast path: it must reject
  // before attempting to decode even a malformed batch.
  ParallelSignedTransactionBatch malformed =
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})();
  ASSERT_EQ(malformed.segment_tokens.size(), 1UL);
  malformed.segment_tokens[0]++;
  const ssize_t malformed_before =
      MempoolMetrics::instance().rejected_malformed_unvetted_rpc_count.value();
  const ssize_t capacity_before =
      MempoolMetrics::instance().rejected_capacity_rpc_count.value();
  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      std::move(malformed))();
  EXPECT_EQ(
      MempoolMetrics::instance().rejected_malformed_unvetted_rpc_count.value(),
      malformed_before);
  EXPECT_EQ(MempoolMetrics::instance().rejected_capacity_rpc_count.value(),
            capacity_before + 1);

  // A valid duplicate is zero-growth and remains idempotently admitted even
  // when no capacity slots remain.
  const SchedGatewaySubmitOutcomeBatch duplicate =
      gateway
          .schedgateway_submit_tx_batch(
              t_to_parallel_batch(SignedTransactionBatch{txs[0]})())()
          .outcomes();
  ASSERT_EQ(duplicate.size(), 1UL);
  EXPECT_EQ(duplicate[0],
            SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(),
            mempool_tx_size_limit);
}

TEST(Mempool, SubmitUnvettedCapacityCountsOnlyDistinctNewBodies)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 3);
  MempoolTestInfra server(/*skip_genesis_block=*/false,
                          /*mempool_tx_size_limit=*/2);
  MempoolGatewayRpc gateway(&server.mempool_coord_rpc());

  const SchedGatewaySubmitOutcomeBatch first =
      gateway
          .schedgateway_submit_tx_batch(
              t_to_parallel_batch(SignedTransactionBatch{txs[0]})())()
          .outcomes();
  ASSERT_EQ(first.size(), 1UL);
  EXPECT_EQ(first[0], SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);

  const SchedGatewaySubmitOutcomeBatch outcomes =
      gateway
          .schedgateway_submit_tx_batch(t_to_parallel_batch(
              SignedTransactionBatch{txs[0], txs[1], txs[2]})())()
          .outcomes();
  ASSERT_EQ(outcomes.size(), 3UL);
  EXPECT_EQ(outcomes[0], SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  EXPECT_EQ(outcomes[1], SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  EXPECT_EQ(outcomes[2],
            SchedGatewaySubmitOutcome::SchedGatewaySubmitRetryable);
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 2UL);
}

TEST(Mempool, SubmitUnvettedCapacityCountsSameRequestDuplicateOnce)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);
  MempoolTestInfra server(/*skip_genesis_block=*/false,
                          /*mempool_tx_size_limit=*/1);
  MempoolGatewayRpc gateway(&server.mempool_coord_rpc());

  const SchedGatewaySubmitOutcomeBatch outcomes =
      gateway
          .schedgateway_submit_tx_batch(
              t_to_parallel_batch(SignedTransactionBatch{txs[0], txs[0]})())()
          .outcomes();
  ASSERT_EQ(outcomes.size(), 2UL);
  EXPECT_EQ(outcomes[0], SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  EXPECT_EQ(outcomes[1], SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);
}

// A nominated tx leaves the runqueue but stays cached until its block commits,
// so it no longer counts toward the capacity check's [Scheduler::size()].
// Resubmitting it once the runqueue is full must still find it pending: the
// duplicate is admitted without being requeued or consuming a slot, while a
// new tx is retryable.
TEST(Mempool, SubmitUnvettedCapacityAdmitsNominatedDuplicate)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 3);
  MempoolTestInfra server(/*skip_genesis_block=*/false,
                          /*mempool_tx_size_limit=*/1);
  std::shared_ptr<Scheduler> scheduler = server.mempool_coord_rpc().scheduler();
  MempoolGatewayRpc gateway(&server.mempool_coord_rpc());

  // Nominate txs[0]: scheduling takes it off the runqueue but keeps it cached.
  SchedGatewaySubmitOutcomeBatch outcomes =
      gateway
          .schedgateway_submit_tx_batch(
              t_to_parallel_batch(SignedTransactionBatch{txs[0]})())()
          .outcomes();
  ASSERT_EQ(outcomes.size(), 1UL);
  EXPECT_EQ(outcomes[0], SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  const DbTip db_tip = get_tip.db_tip();
  auto res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_EQ(scheduler->size(), 0UL);
  EXPECT_EQ(scheduler->tx_cache_size(), 1UL);

  // Fill the runqueue slot that the nomination freed.
  outcomes = gateway
                 .schedgateway_submit_tx_batch(
                     t_to_parallel_batch(SignedTransactionBatch{txs[1]})())()
                 .outcomes();
  ASSERT_EQ(outcomes.size(), 1UL);
  EXPECT_EQ(outcomes[0], SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  EXPECT_EQ(scheduler->size(), 1UL);

  // No slots remain. The nominated duplicate is still pending, so it is
  // admitted without being requeued; the new tx is retryable.
  outcomes = gateway
                 .schedgateway_submit_tx_batch(t_to_parallel_batch(
                     SignedTransactionBatch{txs[0], txs[2]})())()
                 .outcomes();
  ASSERT_EQ(outcomes.size(), 2UL);
  EXPECT_EQ(outcomes[0], SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  EXPECT_EQ(outcomes[1],
            SchedGatewaySubmitOutcome::SchedGatewaySubmitRetryable);
  EXPECT_EQ(scheduler->size(), 1UL);
  EXPECT_EQ(scheduler->tx_cache_size(), 2UL);
  EXPECT_NE(scheduler->find_tx(sha256(txs[0].tx)), nullptr);
  EXPECT_EQ(scheduler->find_tx(sha256(txs[2].tx)), nullptr);

  // Commit cleanup removes the nominated tx from the cache once and leaves
  // txs[1] queued.
  auto res_commit = commit_block(server, db_tip, res_nominate.proposed_block());
  ASSERT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);
  const SchedulerTransactionOutcome outcome =
      server.mempool_coord_rpc().schedcoord_lookup_transaction_outcomes(
          {sha256(txs[0].tx)})[0];
  EXPECT_EQ(outcome.status,
            SchedulerTransactionStatus::SchedulerTransactionSucceeded);
  EXPECT_EQ(outcome.height, db_tip.value.proposal_header.block_height + 1);
  EXPECT_EQ(scheduler->size(), 1UL);
  EXPECT_EQ(scheduler->tx_cache_size(), 1UL);
  EXPECT_EQ(scheduler->find_tx(sha256(txs[0].tx)), nullptr);
}

TEST(Mempool, SubmitVetted)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);
}

// This submits duplicate txs at the same block height, which tests that the
// mempool scheduler can detect and discard duplicate txs. This does *not* test
// that hog_db detects duplicate uniquifiers.
TEST(Mempool, SubmitVettedDuplicateRejectedByMempool)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id,
      t_to_parallel_batch(SignedTransactionBatch{txs[0], txs[0]})())();
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);
}

// This submits duplicate txs each at a *different* block height, which tests
// that hog_db can detect and discard duplicate txs. This does *not* test that
// the mempool scheduler detects duplicate txs.
TEST(Mempool, SubmitVettedDuplicateRejectedByHogDb)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;
  ValidatorID validator_id{};

  constexpr size_t kNumBlocks = 5;
  for (size_t i = 0; i < kNumBlocks; i++) {
    // We submit each duplicate tx at a different block height so that hog_db is
    // forced to reject duplicate uniquifiers rather than the mempool scheduler
    // identifying duplicate txs.
    server.mempool_coord_rpc().schedulercoord_submit_vetted(
        validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
    EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);

    SchedulerGetTipResult get_tip =
        server.mempool_coord_rpc().schedcoord_get_tip()();
    ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    DbTip db_tip = get_tip.db_tip();
    EXPECT_EQ(db_tip.value.proposal_header.block_height, i + 1);

    auto res_nominate = propose_block(server, db_tip);
    ASSERT_EQ(res_nominate.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);

    const Proposal &proposal = res_nominate.proposed_block().proposal;
    EXPECT_EQ(proposal.header.block_height, i + 2);

    SignedTransactionBatch parsed_txs;
    EXPECT_TRUE(parallel_batch_to_t(res_nominate.proposed_block().txs,
                                    parsed_txs, kNoBatchSizeLimit)());

    SignedTransactionHashBatch signed_tx_hashes;
    EXPECT_TRUE(parallel_batch_to_t(proposal.transactions.signed_hash,
                                    signed_tx_hashes, kNoBatchSizeLimit)());

    x23::XdrVec<NondeterministicProposalData> tx_nondeterministic_data;
    EXPECT_TRUE(parallel_batch_to_t(proposal.transactions.nondeterministic_data,
                                    tx_nondeterministic_data,
                                    kNoBatchSizeLimit)());

    if (i == 0) {
      // The tx should be included in the nominated block on the first iteration
      // as the tx has never been executed before.
      EXPECT_EQ(parsed_txs.size(), 1UL);
      EXPECT_EQ(parsed_txs[0], txs[0]);

      EXPECT_EQ(signed_tx_hashes.size(), 1UL);
      EXPECT_EQ(signed_tx_hashes[0], sha256(parsed_txs[0]));

      EXPECT_EQ(tx_nondeterministic_data.size(), 1UL);
    }
    else {
      // The tx should not be included in the nominated block on all iterations
      // after the first because it is a duplicate tx. Thus, hog_db should
      // reject the tx's uniquifier as a duplicate, so hog_exec should fail the
      // tx with error code [ExecResultTxNonDeterministicError]. The mempool
      // should then discard the tx and not include it in the nominated block.
      EXPECT_TRUE(parsed_txs.empty());
      EXPECT_TRUE(signed_tx_hashes.empty());
      EXPECT_TRUE(tx_nondeterministic_data.empty());
    }

    auto res_commit =
        commit_block(server, db_tip, res_nominate.proposed_block());
    ASSERT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);
  }

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(get_tip.db_tip().value.proposal_header.block_height,
            kNumBlocks + 1);
}

TEST(Mempool, SubmitUnvettedMalformedBatchDoesNotCrash)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);

  MempoolTestInfra server;

  ParallelSignedTransactionBatch batch =
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})();

  ASSERT_EQ(batch.segment_tokens.size(), 1UL);
  batch.segment_tokens[0]++;

  server.mempool_coord_rpc().schedulercoord_submit_unvetted(batch)();
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
}

TEST(Mempool, SubmitVettedMalformedBatchDoesNotCrash)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);

  MempoolTestInfra server;

  ParallelSignedTransactionBatch batch =
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})();

  ASSERT_EQ(batch.segment_tokens.size(), 1UL);
  batch.segment_tokens[0]++;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(validator_id,
                                                          batch)();
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
}

TEST(Mempool, LookupBorrowsTheScheduledTransactionInsteadOfCopyingIt)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);

  const SignedTransactionHash present = sha256(txs[0]);
  const SignedTransactionHash absent = sha256(txs[1]);
  ASSERT_NE(present, absent);

  // A repeated hash and a miss, so both the sharing and the absent-slot paths
  // are covered and the reply is checked to stay positional.
  SignedTransactionHashBatch hashes;
  hashes.push_back(present);
  hashes.push_back(absent);
  hashes.push_back(present);

  auto result =
      server.mempool_coord_rpc().schedcoord_lookup_transactions(hashes);

  ASSERT_EQ(result.size(), hashes.size());
  EXPECT_FALSE(result[1]);
  ASSERT_TRUE(result[0]);
  ASSERT_TRUE(result[2]);
  EXPECT_EQ(*result[0], txs[0]);
  EXPECT_EQ(*result[2], txs[0]);

  // Both slots point at the transaction the scheduler holds rather than at
  // copies of it.  This is the regression guard: reintroducing the deep copy
  // makes these addresses differ.
  const SignedTransaction *scheduled =
      server.mempool_coord_rpc().scheduler()->find_signed_tx(present).get();
  ASSERT_NE(scheduled, nullptr);
  EXPECT_EQ(result[0].get(), scheduled);
  EXPECT_EQ(result[2].get(), scheduled);
}

TEST(Mempool, Propose)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  auto res = propose_block(server, db_tip);
  EXPECT_EQ(res.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);

  {
    SignedTransactionBatch parsed_txs;
    EXPECT_TRUE(parallel_batch_to_t(res.proposed_block().txs, parsed_txs,
                                    kNoBatchSizeLimit)());
    EXPECT_EQ(parsed_txs.size(), 1UL);
    EXPECT_EQ(parsed_txs[0], txs[0]);

    SignedTransactionHashBatch signed_tx_hashes;
    EXPECT_TRUE(parallel_batch_to_t(
        res.proposed_block().proposal.transactions.signed_hash,
        signed_tx_hashes, kNoBatchSizeLimit)());
    EXPECT_EQ(signed_tx_hashes.size(), 1UL);
    EXPECT_EQ(signed_tx_hashes[0], sha256(parsed_txs[0]));
  }
}

TEST(Mempool, ReproposeReturnsPendingBlock)
{
  MempoolTestInfra server;
  auto &coord = server.mempool_coord_rpc();
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  // Enough transactions that the reply's batches have several segments.
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);
  coord.schedulercoord_submit_vetted({}, t_to_parallel_batch(txs)())();
  const DbTip parent = coord.schedcoord_get_tip()().db_tip();
  ProposalContext context{.block_timepoint =
                              parent.value.proposal_header.block_timepoint + 1};
  const auto first = propose_block(server, parent, context);
  ASSERT_EQ(first.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  ASSERT_GT(first.proposed_block().txs.segment_tokens.size(), 1UL);

  // The next event open must still be pending after all of the retries.
  server.event_aggregator().fail_next_open_block();
  EXPECT_EQ(propose_block(server, parent, context), first);
  // Only the identical request is replayed: a new timepoint is rejected.
  ProposalContext later = context;
  ++later.block_timepoint;
  EXPECT_EQ(coord.schedulercoord_propose_block(parent.id, later)().outcome(),
            SchedulerProposalOutcome::SchedulerProposalError);
  EXPECT_EQ(coord.schedulercoord_propose_block(0, context)().outcome(),
            SchedulerProposalOutcome::SchedulerProposalError);
  context.protocol = 1;
  EXPECT_EQ(coord.schedulercoord_propose_block(parent.id, context)().outcome(),
            SchedulerProposalOutcome::SchedulerProposalError);
  context.protocol = 0;
  // Peers fetch missing block data from the header's proposer, so a retry
  // naming another proposer must not get this block.
  ProposalContext other_proposer = context;
  other_proposer.proposer[0] ^= 1;
  ASSERT_NE(other_proposer.proposer, context.proposer);
  EXPECT_EQ(
      coord.schedulercoord_propose_block(parent.id, other_proposer)().outcome(),
      SchedulerProposalOutcome::SchedulerProposalError);
  const auto retry = propose_block(server, parent, context);
  ASSERT_EQ(retry, first);
  ASSERT_EQ(commit_block(server, parent, retry.proposed_block()),
            SchedulerCommitOutcome::SchedulerCommitOK);

  const DbTip next_parent = coord.schedcoord_get_tip()().db_tip();
  ASSERT_EQ(next_parent.id, first.proposed_block().block_id);
  EXPECT_EQ(propose_block(server, next_parent, context).outcome(),
            SchedulerProposalOutcome::SchedulerProposalError);
  const auto fresh = propose_block(server, next_parent, context);
  ASSERT_EQ(fresh.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_NE(fresh.proposed_block().block_id, first.proposed_block().block_id);
  EXPECT_EQ(fresh.proposed_block().proposal.header.block_timepoint,
            context.block_timepoint);
  EXPECT_TRUE(fresh.proposed_block().txs.xdr.empty());
}

TEST(Mempool, NominateBatch)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(validator_id,
                                                          t_to_parallel_batch(
                                                              txs)())();

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  auto res = propose_block(server, db_tip);
  EXPECT_EQ(res.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);

  {
    SignedTransactionBatch parsed_txs;
    EXPECT_TRUE(parallel_batch_to_t(res.proposed_block().txs, parsed_txs,
                                    kNoBatchSizeLimit)());
    EXPECT_EQ(parsed_txs.size(), txs.size());
    std::set<SignedTransaction> parsed_txs_set(parsed_txs.begin(),
                                               parsed_txs.end());
    std::set<SignedTransaction> txs_set(txs.begin(), txs.end());
    EXPECT_EQ(parsed_txs_set, txs_set);

    SignedTransactionHashBatch signed_tx_hashes;
    EXPECT_TRUE(parallel_batch_to_t(
        res.proposed_block().proposal.transactions.signed_hash,
        signed_tx_hashes, kNoBatchSizeLimit)());
    EXPECT_EQ(signed_tx_hashes.size(), txs.size());
    std::set<SignedTransactionHash> parsed_signed_tx_hashes_set(
        signed_tx_hashes.begin(), signed_tx_hashes.end());
    std::set<SignedTransactionHash> signed_tx_hashes_set;
    for (const SignedTransaction &tx : txs) {
      EXPECT_TRUE(signed_tx_hashes_set.insert(sha256(tx)).second);
    }
    EXPECT_EQ(parsed_signed_tx_hashes_set, signed_tx_hashes_set);
  }
}

#ifdef __cpp_exceptions
TEST(Mempool, ProposalExceptionRollsBackPendingNomination)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);
  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(validator_id,
                                                          t_to_parallel_batch(
                                                              txs)())();
  const DbTip db_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()().db_tip();

  server.mempool_coord_rpc().set_propose_batch_result_test_hook(
      [](ExecProposeBatchResult &) {
        throw std::runtime_error("injected proposal failure");
      });
  EXPECT_THROW(propose_block(server, db_tip), std::runtime_error);
  server.mempool_coord_rpc().set_propose_batch_result_test_hook({});

  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), txs.size());
  const SchedulerProposalResult retry = propose_block(server, db_tip);
  ASSERT_EQ(retry.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  SignedTransactionBatch proposed_txs;
  ASSERT_TRUE(parallel_batch_to_t(retry.proposed_block().txs, proposed_txs,
                                  kNoBatchSizeLimit)());
  EXPECT_EQ(proposed_txs, txs);
}
#endif // __cpp_exceptions

TEST(Mempool, ProposalRecoversAfterInitializeBlockFailure)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);
  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(validator_id,
                                                          t_to_parallel_batch(
                                                              txs)())();
  const DbTip db_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()().db_tip();

  server.event_aggregator().fail_next_open_block();
  const SchedulerProposalResult failed = propose_block(server, db_tip);
  EXPECT_EQ(failed.outcome(), SchedulerProposalOutcome::SchedulerProposalError);

  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), txs.size());
  const SchedulerProposalResult retry = propose_block(server, db_tip);
  ASSERT_EQ(retry.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  SignedTransactionBatch proposed_txs;
  ASSERT_TRUE(parallel_batch_to_t(retry.proposed_block().txs, proposed_txs,
                                  kNoBatchSizeLimit)());
  EXPECT_EQ(proposed_txs, txs);
}

TEST(Mempool, NominateEmpty)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);

  MempoolTestInfra server;

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  auto res = propose_block(server, db_tip);
  EXPECT_EQ(res.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);

  {
    SignedTransactionBatch parsed_txs;
    EXPECT_TRUE(parallel_batch_to_t(res.proposed_block().txs, parsed_txs,
                                    kNoBatchSizeLimit)());
    EXPECT_TRUE(parsed_txs.empty());
  }
}

TEST(Mempool, NominateTxWithError)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  constexpr size_t kNumBlocks = 2;
  for (size_t i = 0; i < kNumBlocks; i++) {
    // We submit each duplicate tx at a different block height so that hog_db is
    // forced to reject duplicate uniquifiers rather than the mempool scheduler
    // identifying duplicate txs. This is necessary to cause the tx to fail with
    // [ExecResultTxNonDeterministicError].
    server.mempool_coord_rpc().schedulercoord_submit_unvetted(
        t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
    EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);

    SchedulerGetTipResult get_tip =
        server.mempool_coord_rpc().schedcoord_get_tip()();
    ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    DbTip db_tip = get_tip.db_tip();
    EXPECT_EQ(db_tip.value.proposal_header.block_height, i + 1);

    auto res_nominate = propose_block(server, db_tip);
    ASSERT_EQ(res_nominate.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);

    const Proposal &proposal = res_nominate.proposed_block().proposal;
    EXPECT_EQ(proposal.header.block_height, i + 2);

    SignedTransactionBatch parsed_txs;
    EXPECT_TRUE(parallel_batch_to_t(res_nominate.proposed_block().txs,
                                    parsed_txs, kNoBatchSizeLimit)());

    SignedTransactionHashBatch signed_tx_hashes;
    EXPECT_TRUE(parallel_batch_to_t(proposal.transactions.signed_hash,
                                    signed_tx_hashes, kNoBatchSizeLimit)());

    x23::XdrVec<NondeterministicProposalData> tx_nondeterministic_data;
    EXPECT_TRUE(parallel_batch_to_t(proposal.transactions.nondeterministic_data,
                                    tx_nondeterministic_data,
                                    kNoBatchSizeLimit)());

    if (i == 0) {
      // The tx should be included in the nominated block on the first iteration
      // as the tx has never been executed before.
      EXPECT_EQ(parsed_txs.size(), 1UL);
      EXPECT_EQ(parsed_txs[0], txs[0]);

      EXPECT_EQ(signed_tx_hashes.size(), 1UL);
      EXPECT_EQ(signed_tx_hashes[0], sha256(parsed_txs[0]));

      EXPECT_EQ(tx_nondeterministic_data.size(), 1UL);
    }
    else {
      // The tx should not be included in the nominated block on all iterations
      // after the first because it is a duplicate tx. Thus, hog_db should
      // reject the tx's uniquifier as a duplicate, so hog_exec should fail the
      // tx with error code [ExecResultTxNonDeterministicError]. The mempool
      // should then discard the tx and not include it in the nominated block.
      EXPECT_TRUE(parsed_txs.empty());
      EXPECT_TRUE(signed_tx_hashes.empty());
      EXPECT_TRUE(tx_nondeterministic_data.empty());
    }

    auto res_commit =
        commit_block(server, db_tip, res_nominate.proposed_block());
    ASSERT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);
  }

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(get_tip.db_tip().value.proposal_header.block_height,
            kNumBlocks + 1);
}

// Resubmission must not requeue a nominated tx from an excluded account:
//   1. Submit an affordable tx (txs[0]) and one whose gas_limit exceeds the
//      account's balance (txs[1]).
//   2. Nominate: txs[0] is included in the block; txs[1] is over budget, so the
//      account is removed from [ready_accounts_] while the nomination is
//      pending.
//   3. The client resubmits txs[0]. It remains cached for the nomination and
//      stays off the runqueue.
//   4. Commit the nominated block and remove txs[0] from the cache.
TEST(Mempool, CommitOfExcludedAccountTxSucceeds)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 2);
  txs[0].tx.uniquifier.block_expiry_height = 10; // affordable, scheduled first
  txs[1].tx.uniquifier.block_expiry_height = 11;
  // Over budget: 20x the default tx gas is 2x the account's funded balance.
  txs[1].tx.invocation.gas_limit = txs[0].tx.invocation.gas_limit * 20;

  MempoolTestInfra server;

  // 1. Submit both txs through the coordinator's honest ingress.
  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0], txs[1]})())();
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 2UL);

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();

  // 2. Nominate: txs[0] is included; txs[1] excludes the account from the
  // block.
  auto res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_TRUE(cache_matches_runqueue(*server.mempool_coord_rpc().scheduler(),
                                     /*nominated=*/1));

  // 3. Submit txs[0] (the affordable tx) again.
  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
  EXPECT_TRUE(cache_matches_runqueue(*server.mempool_coord_rpc().scheduler(),
                                     /*nominated=*/1));

  // 4. Commit the nominated block. [remove_from_scheduler()] removes txs[0]
  // from the cache.
  auto res_commit = commit_block(server, db_tip, res_nominate.proposed_block());
  ASSERT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);
  server.mempool_coord_rpc().wait_for_block_commit(
      db_tip.value.proposal_header.block_height + 1)();
  EXPECT_TRUE(cache_matches_runqueue(*server.mempool_coord_rpc().scheduler(),
                                     /*nominated=*/0));
  const SchedulerTransactionOutcome outcome =
      server.mempool_coord_rpc().schedcoord_lookup_transaction_outcomes(
          {sha256(txs[0].tx)})[0];
  EXPECT_EQ(outcome.status,
            SchedulerTransactionStatus::SchedulerTransactionSucceeded);
  EXPECT_EQ(outcome.height, db_tip.value.proposal_header.block_height + 1);
}

// [CommitOfExcludedAccountTxSucceeds] through the validated-block commit path,
// which removes committed txs before abandoning the pending nomination.
TEST(Mempool, ValidatedCommitOfExcludedAccountTxSucceeds)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 3);
  txs[0].tx.uniquifier.block_expiry_height = 10; // affordable, scheduled first
  txs[1].tx.uniquifier.block_expiry_height = 11;
  // Over budget: 20x the default tx gas is 2x the account's funded balance.
  txs[1].tx.invocation.gas_limit = txs[0].tx.invocation.gas_limit * 20;
  txs[2].tx.uniquifier.block_expiry_height = 12; // submitted after commit

  MempoolTestInfra server;
  std::shared_ptr<Scheduler> scheduler = server.mempool_coord_rpc().scheduler();

  // txs[1] excludes the account from the nomination below.
  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0], txs[1]})())();
  EXPECT_EQ(scheduler->size(), 2UL);

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();

  auto res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  const Proposal proposal = res_nominate.proposed_block().proposal;
  EXPECT_TRUE(cache_matches_runqueue(*scheduler, /*nominated=*/1));

  // The resubmitted tx remains cached for the nomination, off the runqueue.
  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  EXPECT_EQ(scheduler->size(), 0UL);
  EXPECT_NE(scheduler->find_tx(sha256(txs[0].tx)), nullptr);
  EXPECT_TRUE(cache_matches_runqueue(*scheduler, /*nominated=*/1));

  // Commit the validated block, not the nominated one.
  auto res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  ASSERT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationOK);
  ASSERT_NE(res_validate.block().block_id,
            res_nominate.proposed_block().block_id);
  EXPECT_TRUE(cache_matches_runqueue(*scheduler, /*nominated=*/1));
  auto res_commit =
      commit_block(server, res_validate.block().block_id, db_tip, proposal);
  ASSERT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);
  server.mempool_coord_rpc().wait_for_block_commit(
      db_tip.value.proposal_header.block_height + 1)();
  EXPECT_TRUE(cache_matches_runqueue(*scheduler, /*nominated=*/0));
  const SchedulerTransactionOutcome outcome =
      server.mempool_coord_rpc().schedcoord_lookup_transaction_outcomes(
          {sha256(txs[0].tx)})[0];
  EXPECT_EQ(outcome.status,
            SchedulerTransactionStatus::SchedulerTransactionSucceeded);
  EXPECT_EQ(outcome.height, db_tip.value.proposal_header.block_height + 1);
  EXPECT_EQ(scheduler->size(), 0UL);
  EXPECT_EQ(scheduler->find_tx(sha256(txs[0].tx)), nullptr);

  // The account is schedulable again once the nomination is abandoned.
  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[2]})())();
  EXPECT_EQ(scheduler->size(), 1UL);
  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  db_tip = get_tip.db_tip();
  res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  SignedTransactionHashBatch nominated_hashes;
  ASSERT_TRUE(parallel_batch_to_t(
      res_nominate.proposed_block().proposal.transactions.signed_hash,
      nominated_hashes, kNoBatchSizeLimit)());
  ASSERT_EQ(nominated_hashes.size(), 1UL);
  EXPECT_EQ(nominated_hashes[0], sha256(txs[2]));
}

TEST(Mempool, BlockHeightsIncrement)
{
  MempoolTestInfra server;

  constexpr size_t kNumBlocks = 5;
  for (size_t i = 0; i < kNumBlocks; i++) {
    SchedulerGetTipResult get_tip =
        server.mempool_coord_rpc().schedcoord_get_tip()();
    ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    DbTip db_tip = get_tip.db_tip();
    EXPECT_EQ(db_tip.value.proposal_header.block_height, i + 1);

    auto res_nominate = propose_block(server, db_tip);
    ASSERT_EQ(res_nominate.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);

    const Proposal &proposal = res_nominate.proposed_block().proposal;
    EXPECT_EQ(proposal.header.block_height, i + 2);

    auto res_commit =
        commit_block(server, db_tip, res_nominate.proposed_block());
    ASSERT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);
  }

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(get_tip.db_tip().value.proposal_header.block_height,
            kNumBlocks + 1);
}

TEST(Mempool, NominateCommit)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  auto res_nominate = propose_block(server, db_tip);
  EXPECT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  {
    SignedTransactionBatch parsed_txs;
    EXPECT_TRUE(parallel_batch_to_t(res_nominate.proposed_block().txs,
                                    parsed_txs, kNoBatchSizeLimit)());
    EXPECT_EQ(parsed_txs.size(), 1UL);
    EXPECT_EQ(parsed_txs[0], txs[0]);

    SignedTransactionHashBatch signed_tx_hashes;
    EXPECT_TRUE(parallel_batch_to_t(
        res_nominate.proposed_block().proposal.transactions.signed_hash,
        signed_tx_hashes, kNoBatchSizeLimit)());
    EXPECT_EQ(signed_tx_hashes.size(), 1UL);
    EXPECT_EQ(signed_tx_hashes[0], sha256(parsed_txs[0]));
  }

  auto res_commit =
      commit_block(server, get_tip.db_tip(), res_nominate.proposed_block());
  EXPECT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);
}

TEST(Mempool, CommitRecordsLatencyHistograms)
{
  // The fixture clears the metrics registry, then commits the genesis
  // ceremony through the ordinary commit path. Counts are absolute from there.
  MempoolTestInfra server;
  MempoolCoordinatorRpc &rpc = server.mempool_coord_rpc();
  MempoolMetrics &metrics = MempoolMetrics::instance();

  // Every series exists before traffic, so rate() and alerts see 0, not
  // absence. These names are what dashboards and alert rules query.
  {
    const std::string dump = Metrics::instance().dump_to_prometheus_string();
    for (const char *name :
         {"submit_unvetted_duration_seconds", "nomination_duration_seconds",
          "commit_interval_seconds", "block_period_seconds"}) {
      EXPECT_NE(dump.find(std::format("mempool_{}_count 0\n", name)),
                std::string::npos)
          << name;
    }
    // Genesis submits, validates and commits before the first consensus round.
    EXPECT_NE(dump.find("mempool_submit_vetted_duration_seconds_count 1\n"),
              std::string::npos);
    EXPECT_NE(dump.find("mempool_validation_duration_seconds_count 1\n"),
              std::string::npos);
    EXPECT_NE(dump.find("mempool_commit_duration_seconds_count 1\n"),
              std::string::npos);
    // Its scheduler removal pass has already run, so only check presence.
    EXPECT_NE(dump.find("mempool_scheduler_remove_duration_seconds_count "),
              std::string::npos);
  }

  auto nominate_and_commit = [&] {
    const SchedulerGetTipResult tip = rpc.schedcoord_get_tip()();
    ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    const SchedulerProposalResult nomination =
        propose_block(server, tip.db_tip());
    ASSERT_EQ(nomination.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);
    ASSERT_EQ(commit_block(server, tip.db_tip(), nomination.proposed_block()),
              SchedulerCommitOutcome::SchedulerCommitOK);
  };

  // The first ordinary commit has no previous round to measure against.
  const std::chrono::steady_clock::time_point rounds_started_at =
      std::chrono::steady_clock::now();
  nominate_and_commit();
  EXPECT_EQ(metrics.nomination_duration_seconds.count(), 1UL);
  EXPECT_EQ(metrics.commit_duration_seconds.count(), 2UL);
  EXPECT_EQ(metrics.commit_interval_seconds.count(), 0UL);
  EXPECT_EQ(metrics.block_period_seconds.count(), 0UL);

  nominate_and_commit();
  EXPECT_EQ(metrics.commit_duration_seconds.count(), 3UL);
  EXPECT_EQ(metrics.commit_interval_seconds.count(), 1UL);
  EXPECT_EQ(metrics.block_period_seconds.count(), 1UL);
  {
    // Both round histograms hold exactly the round just driven, so each sum
    // is that one sample. Bound it by the wall clock measured around the two
    // commits rather than by a fixed bucket: a round takes milliseconds here
    // but seconds under a sanitizer on a loaded host, and neither can outlast
    // the test. A milliseconds-for-seconds unit bug records ~1000x the
    // elapsed time and fails this.
    const double elapsed_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                      rounds_started_at)
            .count();
    EXPECT_GT(metrics.block_period_seconds.sum(), 0.0);
    EXPECT_LE(metrics.block_period_seconds.sum(), elapsed_seconds);
    EXPECT_GT(metrics.commit_interval_seconds.sum(), 0.0);
    EXPECT_LE(metrics.commit_interval_seconds.sum(), elapsed_seconds);

    // Which bucket the round lands in is a property of the host, but the
    // sample must still be scraped out as a bucket series.
    const std::string dump = Metrics::instance().dump_to_prometheus_string();
    EXPECT_NE(dump.find("mempool_block_period_seconds_bucket{le=\"+Inf\"} 1\n"),
              std::string::npos);
    EXPECT_NE(dump.find(
                  "mempool_commit_interval_seconds_bucket{le=\"+Inf\"} 1\n"),
              std::string::npos);
  }

  // A failed commit returns at once and must not skew the duration quantiles.
  ConsensusValue value{};
  value.proposal_header.block_height = 100;
  EXPECT_EQ(rpc.schedulercoord_commit_block(/*block_id=*/99,
                                            std::move(value))(),
            SchedulerCommitOutcome::SchedulerCommitBlockNotFound);
  EXPECT_EQ(metrics.commit_duration_seconds.count(), 3UL);
  EXPECT_EQ(metrics.block_period_seconds.count(), 1UL);
}

// Block size histograms see exactly the committed transactions, whichever
// cache the committed block came from, and never a nomination failure.
TEST(Mempool, CommitRecordsBlockSizeHistograms)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  // The fixture clears the metrics registry, then commits the genesis
  // ceremony through the ordinary commit path.
  MempoolTestInfra server;
  MempoolCoordinatorRpc &rpc = server.mempool_coord_rpc();
  MempoolMetrics &metrics = MempoolMetrics::instance();
  ASSERT_EQ(metrics.block_transactions.count(), 1UL);
  ASSERT_EQ(metrics.block_transaction_bytes.count(), 1UL);

  // Dashboards and alerts query these names and edges; 2 MiB and 4 MiB bracket
  // the firehose record cap.
  {
    const std::string dump = Metrics::instance().dump_to_prometheus_string();
    const char *const bytes_help =
        "# HELP mempool_block_transaction_bytes XDR size in bytes of the "
        "signed transactions in each successfully committed block. "
        "Transaction bytes only, not the block's firehose record";
    for (const char *series :
         {"mempool_block_transactions_bucket{le=\"1\"} ",
          "mempool_block_transactions_bucket{le=\"1000000\"} ",
          "mempool_block_transaction_bytes_bucket{le=\"1024\"} ",
          "mempool_block_transaction_bytes_bucket{le=\"2097152\"} ",
          "mempool_block_transaction_bytes_bucket{le=\"4194304\"} ",
          "mempool_block_transaction_bytes_bucket{le=\"536870912\"} ",
          bytes_help}) {
      EXPECT_NE(dump.find(series), std::string::npos) << series;
    }
  }

  double tx_count_sum = metrics.block_transactions.sum();
  double tx_bytes_sum = metrics.block_transaction_bytes.sum();
  auto expect_recorded = [&](size_t samples, size_t tx_count, size_t tx_bytes) {
    tx_count_sum += static_cast<double>(tx_count);
    tx_bytes_sum += static_cast<double>(tx_bytes);
    EXPECT_EQ(metrics.block_transactions.count(), samples);
    EXPECT_EQ(metrics.block_transaction_bytes.count(), samples);
    EXPECT_EQ(metrics.block_transactions.sum(), tx_count_sum);
    EXPECT_EQ(metrics.block_transaction_bytes.sum(), tx_bytes_sum);
  };

  ValidatorID validator_id{};
  // Commit a block we validated, abandoning our own nomination of it.
  {
    rpc.schedulercoord_submit_vetted(validator_id,
                                     t_to_parallel_batch(
                                         SignedTransactionBatch{txs[0]})())();
    const SchedulerGetTipResult tip = rpc.schedcoord_get_tip()();
    ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    const SchedulerProposalResult nomination =
        propose_block(server, tip.db_tip());
    ASSERT_EQ(nomination.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);
    const Proposal proposal = nomination.proposed_block().proposal;
    const SchedulerValidationResult validation =
        validate_block(rpc, tip.db_tip().id, proposal);
    ASSERT_EQ(validation.outcome(),
              SchedulerValidationResult::SchedulerValidationOK);
    ASSERT_EQ(commit_block(server, validation.block().block_id, tip.db_tip(),
                           proposal),
              SchedulerCommitOutcome::SchedulerCommitOK);
    expect_recorded(2, 1, x23::xdr_size(txs[0]));
  }

  // Commit blocks we nominated. Resubmitting the committed tx at the next
  // height makes it fail nomination: it stays in the cache's [tx_hashes] but
  // is not in the block, so that block records zero.
  for (size_t i = 0; i < 2; ++i) {
    const ssize_t failed_before = metrics.nomination_failed_tx_count.value();
    rpc.schedulercoord_submit_unvetted(
        t_to_parallel_batch(SignedTransactionBatch{txs[1]})())();
    ASSERT_EQ(rpc.scheduler()->size(), 1UL);
    const SchedulerGetTipResult tip = rpc.schedcoord_get_tip()();
    ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    const SchedulerProposalResult nomination =
        propose_block(server, tip.db_tip());
    ASSERT_EQ(nomination.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);
    ASSERT_EQ(commit_block(server, tip.db_tip(), nomination.proposed_block()),
              SchedulerCommitOutcome::SchedulerCommitOK);
    if (i == 0) {
      EXPECT_EQ(metrics.nomination_failed_tx_count.value(), failed_before);
      expect_recorded(3, 1, x23::xdr_size(txs[1]));
    }
    else {
      EXPECT_EQ(metrics.nomination_failed_tx_count.value(), failed_before + 1);
      expect_recorded(4, 0, 0);
    }
  }

  // Nomination compacts a block's txs in place, moving each success over
  // earlier failures. An account's txs are scheduled in [TxKey] order, by
  // tx hash at equal expiry, so pick fresh txs hashing either side of the
  // committed txs[1]: the block is then fresh, failing, fresh.
  std::optional<size_t> before;
  std::optional<size_t> after;
  for (size_t i = 2; i < txs.size() && !(before && after); ++i) {
    std::optional<size_t> &slot =
        sha256(txs[i].tx) < sha256(txs[1].tx) ? before : after;
    if (!slot) {
      slot = i;
    }
  }
  // An explicit early return, not ASSERT_TRUE, so clang-tidy's
  // unchecked-optional-access analysis sees both as engaged below.
  if (!before || !after) {
    FAIL() << "no fresh txs hash on both sides of txs[1]";
  }
  {
    const SignedTransaction &first = txs[*before];
    const SignedTransaction &last = txs[*after];

    const ssize_t failed_before = metrics.nomination_failed_tx_count.value();
    rpc.schedulercoord_submit_unvetted(
        t_to_parallel_batch(SignedTransactionBatch{first, txs[1], last})())();
    ASSERT_EQ(rpc.scheduler()->size(), 3UL);
    const SchedulerGetTipResult tip = rpc.schedcoord_get_tip()();
    ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    const SchedulerProposalResult nomination =
        propose_block(server, tip.db_tip());
    ASSERT_EQ(nomination.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);
    SignedTransactionBatch nominated;
    ASSERT_TRUE(parallel_batch_to_t(nomination.proposed_block().txs, nominated,
                                    kNoBatchSizeLimit)());
    EXPECT_EQ(nominated, (SignedTransactionBatch{first, last}));
    ASSERT_EQ(commit_block(server, tip.db_tip(), nomination.proposed_block()),
              SchedulerCommitOutcome::SchedulerCommitOK);
    EXPECT_EQ(metrics.nomination_failed_tx_count.value(), failed_before + 1);
    expect_recorded(5, 2, x23::xdr_size(first) + x23::xdr_size(last));
  }

  // A failed commit records nothing.
  ConsensusValue value{};
  value.proposal_header.block_height = 100;
  EXPECT_EQ(rpc.schedulercoord_commit_block(/*block_id=*/99,
                                            std::move(value))(),
            SchedulerCommitOutcome::SchedulerCommitBlockNotFound);
  expect_recorded(5, 0, 0);

  // Nor does a commit of a known block with the wrong consensus value; the
  // retry with the right one records the block once.
  {
    // Any fresh tx not used above; one of txs[2..4] always is.
    size_t unused = 2;
    while (unused == *before || unused == *after) {
      ++unused;
    }
    const SignedTransaction &tx = txs[unused];
    rpc.schedulercoord_submit_unvetted(
        t_to_parallel_batch(SignedTransactionBatch{tx})())();
    const SchedulerGetTipResult tip = rpc.schedcoord_get_tip()();
    ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    const SchedulerProposalResult nomination =
        propose_block(server, tip.db_tip());
    ASSERT_EQ(nomination.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);
    const SchedulerProposedBlock &proposed = nomination.proposed_block();
    ConsensusValue wrong = consensus_value(tip.db_tip(), proposed.proposal);
    wrong.prev_hash[0] ^= 0xff;
    EXPECT_EQ(rpc.schedulercoord_commit_block(proposed.block_id,
                                              std::move(wrong))(),
              SchedulerCommitOutcome::SchedulerCommitInvalidConsensusValue);
    expect_recorded(5, 0, 0);
    ASSERT_EQ(commit_block(server, tip.db_tip(), proposed),
              SchedulerCommitOutcome::SchedulerCommitOK);
    expect_recorded(6, 1, x23::xdr_size(tx));
  }
}

namespace {

constexpr ContractAddress kDeployAndTransferAddress = make_account_address(7);

// A transaction that has the deploy_and_transfer contract at
// [kDeployAndTransferAddress] deploy the fibonacci contract and send it
// [amount], which gives the fibonacci contract its first balance.
struct DeployAndTransferTx {
  SignedTransaction tx;
  ContractAddress deployed_address;
};

DeployAndTransferTx
make_deploy_and_transfer_tx(uint128_t amount)
{
  const SHA256Hash deploy_nonce = make_test_nonce(1);
  std::shared_ptr<Contract> fibonacci_contract =
      load_rv32_contract("fibonacci.rv32a");
  CHECK(fibonacci_contract != nullptr);
  const SHA256Hash fibonacci_hash = sha256(*fibonacci_contract);

  deploy_and_transfer_client_t deploy_and_transfer_client(
      kDeployAndTransferAddress);
  return DeployAndTransferTx{
      .tx =
          SignedTransaction{
              .tx =
                  Transaction{
                      .invocation =
                          deploy_and_transfer_client
                              .make_invocation<u8"deploy_and_transfer">(
                                  /*gas_amount=*/5'000'000'000, deploy_nonce,
                                  fibonacci_hash, make_amount(amount)),
                      .uniquifier =
                          {.block_expiry_height =
                               std::numeric_limits<BlockHeight>::max(),
                           .nonce = 1},
                      .contracts_to_deploy = {*fibonacci_contract},
                  }},
      .deployed_address = sha256(
          ContractDeploymentHashPreimage{.deployer_address =
                                             kDeployAndTransferAddress,
                                         .nonce = deploy_nonce,
                                         .contract_hash = fibonacci_hash}),
  };
}

} // namespace

TEST(Mempool, NewlyDeployedContractNativeTokenCount)
{
  constexpr uint128_t kTransferAmount = 100'000'000;
  std::shared_ptr<Contract> fibonacci_contract =
      load_rv32_contract("fibonacci.rv32a");
  ASSERT_TRUE(fibonacci_contract);
  const SHA256Hash fibonacci_hash = sha256(*fibonacci_contract);
  const auto [tx, deployed_address] =
      make_deploy_and_transfer_tx(kTransferAmount);

  MempoolTestInfra server;
  server.deploy_built_contract_to_address(kDeployAndTransferAddress,
                                          "deploy_and_transfer.rv32a");

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{tx})())();

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  auto res_nominate = propose_block(server, get_tip.db_tip());
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  SignedTransactionBatch parsed_txs;
  ASSERT_TRUE(parallel_batch_to_t(res_nominate.proposed_block().txs, parsed_txs,
                                  kNoBatchSizeLimit)());
  ASSERT_EQ(parsed_txs.size(), 1UL);
  EXPECT_EQ(parsed_txs[0], tx);

  SignedTransactionHashBatch signed_tx_hashes;
  ASSERT_TRUE(parallel_batch_to_t(
      res_nominate.proposed_block().proposal.transactions.signed_hash,
      signed_tx_hashes, kNoBatchSizeLimit)());
  ASSERT_EQ(signed_tx_hashes.size(), 1UL);
  EXPECT_EQ(signed_tx_hashes[0], sha256(tx));

  auto res_commit =
      commit_block(server, get_tip.db_tip(), res_nominate.proposed_block());
  ASSERT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);

  HogDbStatus<DeployedContractHash> deployed_metadata =
      server.read_address_metadata(deployed_address);
  ASSERT_TRUE(deployed_metadata.has_value());
  EXPECT_EQ(deployed_metadata->hash, fibonacci_hash);

  HogDbStatus<int128_t> deployed_balance =
      server.read_address_balance(deployed_address);
  ASSERT_TRUE(deployed_balance.has_value());
  EXPECT_GT(*deployed_balance, 0);

  server.mempool_coord_rpc().wait_for_transfer_data(
      res_nominate.proposed_block().proposal.header.block_height)();
  auto [deployed_native_token_age, deployed_native_token_age_lock] =
      server.mempool_coord_rpc().scheduler()->get_cached_native_token_age(
          deployed_address);
  ASSERT_EQ(deployed_native_token_age->address, deployed_address);
  EXPECT_EQ(from_xdr(deployed_native_token_age
                         ->num_native_tokens[kNativeTokenAgeGroupToSchedule]),
            0UL);
  EXPECT_EQ(from_xdr(
                deployed_native_token_age
                    ->num_native_tokens[kNativeTokenAgeGroupAlreadyScheduled]),
            0UL);
  // The fibonacci contract needs to pay for storage, so the storage cost is
  // deducted from the live native tokens used for scheduling. Thus, the number
  // of native tokens in the [kNativeTokenAgeGroupReceived] scheduling group
  // will be less than [kTransferAmount].
  EXPECT_GT(from_xdr(deployed_native_token_age
                         ->num_native_tokens[kNativeTokenAgeGroupReceived]),
            0UL);
  EXPECT_LT(from_xdr(deployed_native_token_age
                         ->num_native_tokens[kNativeTokenAgeGroupReceived]),
            kTransferAmount);
  HogDbStatus<int128_t> deployed_address_balance =
      server.read_address_balance(deployed_address);
  ASSERT_TRUE(deployed_address_balance.has_value());
  EXPECT_EQ(from_xdr(deployed_native_token_age
                         ->num_native_tokens[kNativeTokenAgeGroupReceived]),
            static_cast<uint128_t>(*deployed_address_balance));
}

// An age write becomes durable only with the next commit's sync, so a node that
// stops right after first funding an account recovers an all-zero age row.
// Reconciliation must credit the tokens as received at the recovered height.
TEST(Mempool, RestartReconcilesUnwrittenNativeTokenAgeAsReceivedAtTip)
{
  TmpDir db_dir;
  const auto [tx, deployed_address] =
      make_deploy_and_transfer_tx(/*amount=*/100'000'000);

  BlockHeight funded_height = -1;
  NativeTokenAge age_before_restart{};
  {
    MempoolTestInfra server(
        MempoolTestInfra::Options{.db_directory = db_dir.directory()});
    server.deploy_built_contract_to_address(kDeployAndTransferAddress,
                                            "deploy_and_transfer.rv32a");
    server.mempool_coord_rpc().schedulercoord_submit_vetted(
        ValidatorID{}, t_to_parallel_batch(SignedTransactionBatch{tx})())();

    const SchedulerGetTipResult tip =
        server.mempool_coord_rpc().schedcoord_get_tip()();
    ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    const SchedulerProposalResult proposal =
        propose_block(server, tip.db_tip());
    ASSERT_EQ(proposal.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);
    ASSERT_EQ(commit_block(server, tip.db_tip(), proposal.proposed_block()),
              SchedulerCommitOutcome::SchedulerCommitOK);
    funded_height = proposal.proposed_block().proposal.header.block_height;

    // The scheduler has applied the funding transfer to its cache: every
    // token received at the funding height.
    server.mempool_coord_rpc().wait_for_transfer_data(funded_height)();
    auto [cached_age, lock] =
        server.mempool_coord_rpc().scheduler()->get_cached_native_token_age(
            deployed_address);
    age_before_restart = *cached_age;
    ASSERT_GT(from_xdr(age_before_restart
                           .num_native_tokens[kNativeTokenAgeGroupReceived]),
              0UL);
    ASSERT_EQ(age_before_restart.average_ages[kNativeTokenAgeGroupReceived],
              funded_height);
  }

  // Stopping commits nothing more, so the funding block is the recovered tip.
  MempoolTestInfra restarted(
      MempoolTestInfra::Options{.skip_genesis_block = true,
                                .db_directory = db_dir.directory()});
  const SchedulerGetTipResult tip =
      restarted.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  ASSERT_EQ(tip.db_tip().value.proposal_header.block_height, funded_height);

  const HogDbStatus<int128_t> balance =
      restarted.read_address_balance(deployed_address);
  ASSERT_TRUE(balance.has_value());
  EXPECT_GT(*balance, 0);
  HogDbStatus<NativeTokenAge> recovered_age =
      restarted.read_address_average_native_token_age(deployed_address);
  ASSERT_TRUE(recovered_age.has_value());
  for (size_t group = 0; group < kNativeTokenAgeNumGroups; ++group) {
    ASSERT_EQ(from_xdr(recovered_age->num_native_tokens[group]), 0UL)
        << "the age write survived the restart, so reconciliation has nothing "
           "to recover";
  }

  // What hog-db's main and hog-devnode run before the scheduler reads a row.
  ASSERT_TRUE(restarted.reconcile_native_token_ages_at_recovered_tip());

  recovered_age =
      restarted.read_address_average_native_token_age(deployed_address);
  ASSERT_TRUE(recovered_age.has_value());
  EXPECT_EQ(from_xdr(
                recovered_age->num_native_tokens[kNativeTokenAgeGroupReceived]),
            static_cast<uint128_t>(*balance));
  EXPECT_EQ(from_xdr(recovered_age
                         ->num_native_tokens[kNativeTokenAgeGroupToSchedule]),
            0UL);
  // The restart is invisible: the account recovers exactly the age the
  // scheduler had cached before it.
  EXPECT_EQ(*recovered_age, age_before_restart);
}

TEST(Mempool, CommitBlockNotFound)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  ConsensusValue value{};
  value.proposal_header.block_height = 2;
  auto res_commit = server.mempool_coord_rpc().schedulercoord_commit_block(
      /*block_id=*/1, std::move(value))();
  EXPECT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitBlockNotFound);
}

TEST(Mempool, ProducesSuccessorDuringParentSync)
{
  MempoolTestInfra server;
  auto client = server.mempool_coord_client();
  auto &rpc = server.mempool_coord_rpc();
  fib_client_t fib(MempoolTestInfra::kAccountAddresses[0]);
  const auto txs = generate_unsigned_txs(fib, 2);
  const auto before = client.schedcoord_get_tip()();
  ASSERT_EQ(before.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  client.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  const auto parent = client.schedulercoord_propose_block(
      before.db_tip().id, ProposalContext{.block_timepoint = 10})();
  ASSERT_EQ(parent.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  const auto &block = parent.proposed_block();
  // Select a validated candidate so the local nomination also needs cleanup.
  const auto winner = validate_block(rpc, before.db_tip().id, block.proposal);
  ASSERT_EQ(winner.outcome(),
            SchedulerValidationOutcome::SchedulerValidationOK);
  const BlockID parent_id = winner.block().block_id;
  ASSERT_NE(parent_id, block.block_id);
  const auto value = consensus_value(before.db_tip(), block.proposal);
  client.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[1]})())();

  std::promise<void> syncing;
  std::latch resume(1);
  auto &db = server.db_context().get_db().get_ramdb();
  db.set_sync_hook_for_test([&]() -> std::optional<HogDbStatus<uint64_t>> {
    syncing.set_value();
    resume.wait();
    return std::nullopt;
  });

  // Send both calls on one connection, without a tip read between them.
  auto commit = client.schedulercoord_commit_block(parent_id, value);
  auto proposal = std::async(std::launch::async, [&] {
                    return client.schedulercoord_propose_block(
                        parent_id, ProposalContext{.block_timepoint = 11})();
                  }).share();
  constexpr auto kTimeout = std::chrono::seconds(10);
  const auto entered = syncing.get_future().wait_for(kTimeout);
  const auto produced = proposal.wait_for(kTimeout);
  auto validation = std::async(std::launch::async, [&] {
    return validate_block(rpc, parent_id,
                          proposal.get().proposed_block().proposal);
  });
  const auto validated = validation.wait_for(kTimeout);
  const auto during = rpc.schedcoord_get_tip()();
  const auto event_tip = Registration::registration().event_canonical_tip();
  const auto concurrent = rpc.schedulercoord_commit_block(parent_id, value)();
  resume.count_down();
  ASSERT_EQ(commit(), SchedulerCommitOutcome::SchedulerCommitOK);
  db.set_sync_hook_for_test({});

  ASSERT_EQ(entered, std::future_status::ready);
  ASSERT_EQ(produced, std::future_status::ready);
  ASSERT_EQ(validated, std::future_status::ready);
  ASSERT_EQ(validation.get().outcome(),
            SchedulerValidationOutcome::SchedulerValidationOK);
  ASSERT_EQ(during.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(during.db_tip().id, before.db_tip().id);
  if (!event_tip) {
    FAIL() << "missing canonical event tip while commit is paused";
  }
  EXPECT_EQ(event_tip->block_id, before.db_tip().id);
  EXPECT_EQ(concurrent, SchedulerCommitOutcome::SchedulerConcurrentCommit);

  const auto child = proposal.get();
  ASSERT_EQ(child.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  const auto &next = child.proposed_block();
  EXPECT_EQ(next.proposal.header.block_height,
            value.proposal_header.block_height + 1);
  SignedTransactionBatch included;
  ASSERT_TRUE(parallel_batch_to_t(next.txs, included, kNoBatchSizeLimit)());
  EXPECT_EQ(included, SignedTransactionBatch{txs[1]});
  const auto tip = rpc.schedcoord_get_tip()();
  ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  ASSERT_EQ(tip.db_tip().value, value);
  EXPECT_EQ(client.schedulercoord_commit_block(parent_id, value)(),
            SchedulerCommitOutcome::SchedulerCommitOK);
  ASSERT_EQ(commit_block(server, tip.db_tip(), next),
            SchedulerCommitOutcome::SchedulerCommitOK);
  const auto after = rpc.schedcoord_get_tip()();
  ASSERT_EQ(after.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(after.db_tip().id, next.block_id);
  EXPECT_EQ(after.db_tip().value.prev_hash, sha256(value));
  const auto outcomes = rpc.schedcoord_lookup_transaction_outcomes(
      {sha256(txs[0].tx), sha256(txs[1].tx)});
  ASSERT_EQ(outcomes.size(), txs.size());
  EXPECT_EQ(outcomes[0].height, value.proposal_header.block_height);
  EXPECT_EQ(outcomes[1].height, next.proposal.header.block_height);
}

TEST(Mempool, BlockDriverDrainsPipelinedProposalOnStop)
{
  MempoolTestInfra server;
  auto client = server.mempool_coord_client();
  BlockDriver driver(client);
  auto before = client.schedcoord_get_tip()();
  ASSERT_EQ(before.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  fib_client_t fib(MempoolTestInfra::kAccountAddresses[0]);
  client.schedulercoord_submit_unvetted(
      t_to_parallel_batch(generate_unsigned_txs(fib, 1))())();

  auto &nominations = MempoolMetrics::instance().nomination_success_count;
  const auto target = nominations.value() + 2;
  std::stop_source stop;
  auto &db = server.db_context().get_db().get_ramdb();
  db.set_sync_hook_for_test([&]() -> std::optional<HogDbStatus<uint64_t>> {
    // Hold the first commit until the second proposal has finished.
    if (!stop.stop_requested()) {
      const auto deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(10);
      while (nominations.value() < target &&
             std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      stop.request_stop();
    }
    return std::nullopt;
  });
  auto result = driver.run(std::chrono::steady_clock::now(),
                           std::chrono::milliseconds(1), stop.get_token());
  db.set_sync_hook_for_test({});
  ASSERT_TRUE(result.has_value()) << result.error();
  EXPECT_EQ(driver.blocks(), 2U);
  EXPECT_EQ(driver.transactions(), 1U);
  const auto after = client.schedcoord_get_tip()();
  ASSERT_EQ(after.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(after.db_tip().value.proposal_header.block_height,
            before.db_tip().value.proposal_header.block_height + 2);
  EXPECT_EQ(driver.produce_block(), 0U);
  EXPECT_EQ(driver.blocks(), 3U);
}

TEST(Mempool, RejectedCommitLeavesSpeculativeChainIntact)
{
  MempoolTestInfra server;
  auto &rpc = server.mempool_coord_rpc();
  const auto before = rpc.schedcoord_get_tip()();
  ASSERT_EQ(before.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  const auto nomination = propose_block(server, before.db_tip());
  ASSERT_EQ(nomination.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  const auto &block = nomination.proposed_block();
  auto wrong = consensus_value(before.db_tip(), block.proposal);
  wrong.prev_hash[0] ^= 1;
  auto commit = rpc.schedulercoord_commit_block(block.block_id, wrong);
  auto proposal = rpc.schedulercoord_propose_block(block.block_id, {});
  EXPECT_EQ(commit(),
            SchedulerCommitOutcome::SchedulerCommitInvalidConsensusValue);
  const auto successor = proposal();
  ASSERT_EQ(successor.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_EQ(rpc.schedcoord_get_tip()().db_tip().id, before.db_tip().id);
  EXPECT_EQ(commit_block(server, before.db_tip(), block),
            SchedulerCommitOutcome::SchedulerCommitOK);
}

TEST(Mempool, ConcurrentCommitRejected)
{
  MempoolTestInfra server;
  MempoolCoordinatorRpc &rpc = server.mempool_coord_rpc();

  const SchedulerGetTipResult tip = rpc.schedcoord_get_tip()();
  ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);

  const SchedulerProposalResult nomination =
      propose_block(server, tip.db_tip());
  ASSERT_EQ(nomination.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  const SchedulerProposedBlock &block = nomination.proposed_block();
  const ConsensusValue value = consensus_value(tip.db_tip(), block.proposal);

  // Hold a lock that is acquired *after* the validation gate is closed in the
  // [schedulercoord_commit_block()] path so that the first commit keeps the
  // validation gate closed until the second commit has tried to enter.
  x23::CoroGuard guard;
  [&]() -> x23::Async<void> {
    co_await guard(rpc.scheduler()->pending_native_token_age_update_lock_);
  }()();

  x23::Async<SchedulerCommitOutcome> first =
      rpc.schedulercoord_commit_block(block.block_id, value);
  const SchedulerCommitOutcome second =
      rpc.schedulercoord_commit_block(block.block_id, value)();

  // Release the lock so that the first commit can complete.
  guard.reset();

  EXPECT_EQ(second, SchedulerCommitOutcome::SchedulerConcurrentCommit);
  EXPECT_EQ(first(), SchedulerCommitOutcome::SchedulerCommitOK);
}

// A commit attempt that commits nothing must not record a commit interval. One
// that read [last_commit_] before closing the validation gate was not ordered
// after the previous commit's write of it (a data race under TSan), and it
// overwrote [last_commit_interval_ms] with the interval of a commit that never
// happened.
TEST(Mempool, RetriedCommitDoesNotRecordCommitInterval)
{
  MempoolTestInfra server;
  MempoolCoordinatorRpc &rpc = server.mempool_coord_rpc();

  const SchedulerGetTipResult tip = rpc.schedcoord_get_tip()();
  ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);

  const SchedulerProposalResult nomination =
      propose_block(server, tip.db_tip());
  ASSERT_EQ(nomination.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  const SchedulerProposedBlock &block = nomination.proposed_block();
  const ConsensusValue value = consensus_value(tip.db_tip(), block.proposal);

  // The retry runs on a thread that has not synchronized with the first
  // commit, as an RPC handler need not have synchronized with the thread-pool
  // worker that finalized the previous commit. The flag is relaxed on purpose:
  // an acquire would order the retry after the first commit's write of
  // [last_commit_] and hide the race from TSan.
  std::atomic<bool> committed = false;
  SchedulerCommitOutcome retry{};
  std::thread retry_thread([&] {
    while (!committed.load(std::memory_order_relaxed)) {
      std::this_thread::yield();
    }
    retry = rpc.schedulercoord_commit_block(block.block_id, value)();
  });

  EXPECT_EQ(rpc.schedulercoord_commit_block(block.block_id, value)(),
            SchedulerCommitOutcome::SchedulerCommitOK);
  // No real interval is negative, so any record by the retry replaces this.
  MempoolMetrics::instance().last_commit_interval_ms.record(-1);
  committed.store(true, std::memory_order_relaxed);
  retry_thread.join();

  // The retry commits the tip again under its value, which answers OK (see
  // CommittingTheTipAgainSucceeds) and is no commit of its own.
  EXPECT_EQ(retry, SchedulerCommitOutcome::SchedulerCommitOK);
  EXPECT_EQ(MempoolMetrics::instance().last_commit_interval_ms.value(), -1);
}

TEST(Mempool, Validate)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  // We propose a block first and then reuse the returned [Proposal] struct
  // for the validation below. The [Proposal] struct contains some data, such
  // as the nondeterministic data, that I would prefer not to have to construct
  // myself in this test.
  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  auto res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  // We reuse the [Proposal] struct.
  Proposal proposal = res_nominate.proposed_block().proposal;
  {
    get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
    EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    db_tip = get_tip.db_tip();
    EXPECT_EQ(db_tip.value.proposal_header.block_height, 1);
  }
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  auto res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationOK);
}

TEST(Mempool, RejectsMismatchedConfigHash)
{
  MempoolTestInfra server;
  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);

  SchedulerProposalResult nominated = propose_block(server, get_tip.db_tip());
  ASSERT_EQ(nominated.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  Proposal proposal = nominated.proposed_block().proposal;
  const ProposalHeader original_header = proposal.header;
  proposal.header.config_hash[0] ^= 1;
  EXPECT_NE(sha256(original_header), sha256(proposal.header));

  SchedulerValidationResult validated =
      validate_block(server.mempool_coord_rpc(), get_tip.db_tip().id,
                     std::move(proposal));
  EXPECT_EQ(validated.outcome(),
            SchedulerValidationOutcome::SchedulerValidationInvalid);
}

TEST(Mempool, ValidateMalformedProposalDecodeReturnsInvalid)
{
  MempoolTestInfra server;

  SignedTransactionHashBatch signed_tx_hashes{SignedTransactionHash{}};
  x23::XdrVec<NondeterministicProposalData> tx_nondeterministic_data{
      NondeterministicProposalData{}};

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  Proposal proposal{
      .header = {.ext = {},
                 .network_hash = MempoolTestInfra::kNetworkHash,
                 .block_height = db_tip.value.proposal_header.block_height + 1},
      .transactions = {.ext = {},
                       .signed_hash = t_to_parallel_batch(signed_tx_hashes)(),
                       .nondeterministic_data =
                           t_to_parallel_batch(tx_nondeterministic_data)()}};

  ASSERT_EQ(proposal.transactions.signed_hash.segment_tokens.size(), 1UL);
  ASSERT_EQ(proposal.transactions.nondeterministic_data.segment_tokens.size(),
            1UL);
  proposal.transactions.signed_hash.segment_tokens[0]++;
  proposal.transactions.nondeterministic_data.segment_tokens[0]++;

  auto res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationMalformed);
}

TEST(Mempool, ValidateMismatchedProposalCountsReturnsInvalid)
{
  MempoolTestInfra server;

  SignedTransactionHashBatch signed_tx_hashes{SignedTransactionHash{},
                                              SignedTransactionHash{}};
  x23::XdrVec<NondeterministicProposalData> tx_nondeterministic_data{
      NondeterministicProposalData{}};

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  Proposal proposal{
      .header = {.ext = {},
                 .network_hash = MempoolTestInfra::kNetworkHash,
                 .block_height = db_tip.value.proposal_header.block_height + 1},
      .transactions = {.ext = {},
                       .signed_hash = t_to_parallel_batch(signed_tx_hashes)(),
                       .nondeterministic_data =
                           t_to_parallel_batch(tx_nondeterministic_data)()}};

  auto res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationMalformed);
}

namespace {

// Repeats [one_element_batch]'s sole element [count] times into one segment.
// The result is self-consistent, so only an explicit size bound rejects it.
template<typename Batch>
ParallelBatch
repeated_parallel_batch(const Batch &one_element_batch, size_t count)
{
  const ParallelBatch one = t_to_parallel_batch(one_element_batch)();
  EXPECT_EQ(one.segment_tokens.size(), 1UL);
  EXPECT_EQ(one.segment_tokens[0], 1U);
  const size_t element_size = one.xdr.size();
  const size_t total_bytes = element_size * count;

  ParallelBatch batch;
  batch.segment_tokens.push_back(static_cast<unsigned int>(count));
  batch.segment_bytes.push_back(static_cast<unsigned int>(total_bytes));
  batch.xdr.resize(total_bytes, 0);
  for (size_t i = 0; i < count; i++) {
    std::memcpy(&batch.xdr[i * element_size], one.xdr.data(), element_size);
  }
  return batch;
}

} // namespace

// Both batches decode cleanly, so without the bound validation would fan
// [kMaxBlockSize] + 1 transactions out across the executors.
TEST(Mempool, ValidateOversizedProposalIsRejected)
{
  MempoolTestInfra server;

  constexpr size_t kOverCapCount = MempoolCoordinatorRpc::kMaxBlockSize + 1;

  const SignedTransactionHashBatch one_signed_hash{SignedTransactionHash{}};
  const x23::XdrVec<NondeterministicProposalData> one_nomination{
      NondeterministicProposalData{}};
  ParallelBatch signed_hashes =
      repeated_parallel_batch(one_signed_hash, kOverCapCount);
  ParallelBatch nominations =
      repeated_parallel_batch(one_nomination, kOverCapCount);

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  Proposal proposal{
      .header = {.ext = {},
                 .network_hash = MempoolTestInfra::kNetworkHash,
                 .block_height = db_tip.value.proposal_header.block_height + 1},
      .transactions = {.ext = {},
                       .signed_hash = std::move(signed_hashes),
                       .nondeterministic_data = std::move(nominations)}};

  auto res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationMalformed);
}

TEST(Mempool, ValidateBatch)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(validator_id,
                                                          t_to_parallel_batch(
                                                              txs)())();

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  auto res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  // We reuse the [Proposal] struct.
  Proposal proposal = res_nominate.proposed_block().proposal;
  {
    get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
    EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    db_tip = get_tip.db_tip();
    EXPECT_EQ(db_tip.value.proposal_header.block_height, 1);
  }

  server.mempool_coord_rpc().schedulercoord_submit_vetted(validator_id,
                                                          t_to_parallel_batch(
                                                              txs)())();
  auto res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationOK);
}

TEST(Mempool, ValidateRejectsBlockWithFailedTx)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  SchedulerProposalResult res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  SchedulerCommitOutcome res_commit =
      commit_block(server, db_tip, res_nominate.proposed_block());
  ASSERT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);

  Proposal proposal = res_nominate.proposed_block().proposal;
  proposal.header.block_height++;
  {
    get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
    ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    db_tip = get_tip.db_tip();
    ASSERT_EQ(db_tip.value.proposal_header.block_height, 2);
  }

  // Submit the same tx again so that hog_db detects the duplicate tx and
  // hog_exec fails the tx.
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

  SchedulerValidationResult res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationInvalid);
}

namespace {

// Opens and finishes blocks like an executor, but answers each validated
// transaction with a scripted [ExecResult] instead of executing it.
class ScriptedValidationExecutorRpc {
public:
  using rpc_service = ExecutorSched1;

  // Every validated transaction gets [result] unless [script_tx()] names it.
  void script(ExecResult result)
  {
    std::lock_guard lock(mutex_);
    default_result_ = result;
  }

  void script_tx(const TransactionHash &tx_hash, ExecResult result)
  {
    std::lock_guard lock(mutex_);
    tx_results_[tx_hash] = result;
  }

  size_t validated_tx_count() const { return validated_tx_count_.load(); }

  static x23::Async<void> executorsched_null() { co_return; }

  static x23::Async<ExecResult> executorsched_ready()
  {
    co_return ExecResult::ExecResultOK;
  }

  static x23::Async<ExecProposeResult>
  executorsched_propose_transaction(BlockID /*unused*/,
                                    SignedTransaction /*unused*/)
  {
    co_return ExecProposeResult(ExecResult::ExecResultSystemError);
  }

  x23::Async<ExecResult>
  executorsched_validate_transaction(BlockID /*unused*/,
                                     ProposedTransaction proposed_tx)
  {
    validated_tx_count_.fetch_add(1);
    co_return result_for(proposed_tx);
  }

  static x23::Async<ExecProposeBatchResult>
  executorsched_propose_batch(BlockID /*unused*/,
                              SignedTransactionBatch signed_txs)
  {
    co_return ExecProposeBatchResult(signed_txs.size(),
                                     ExecProposeResult(
                                         ExecResult::ExecResultSystemError));
  }

  x23::Async<ExecValidateBatchResult>
  executorsched_validate_batch(BlockID /*unused*/,
                               ProposedTransactionBatch proposed_txs)
  {
    validated_tx_count_.fetch_add(proposed_txs.size());
    ExecValidateBatchResult results;
    results.reserve(proposed_txs.size());
    for (const ProposedTransaction &proposed_tx : proposed_txs) {
      results.push_back(result_for(proposed_tx));
    }
    co_return results;
  }

  static x23::Async<ExecResult>
  executorsched_open_proposal_block(BlockID /*unused*/,
                                    BlockExecutionContext /*unused*/)
  {
    co_return ExecResult::ExecResultSystemError;
  }

  static x23::Async<ExecResult>
  executorsched_open_validation_block(BlockID /*unused*/,
                                      BlockExecutionContext /*unused*/)
  {
    co_return ExecResult::ExecResultOK;
  }

  static x23::Async<ExecResult> executorsched_finish_block(BlockID /*unused*/)
  {
    co_return ExecResult::ExecResultOK;
  }

  static x23::Async<void> executorsched_shutdown() { co_return; }

private:
  ExecResult result_for(const ProposedTransaction &proposed_tx)
  {
    std::lock_guard lock(mutex_);
    auto it = tx_results_.find(sha256(proposed_tx.signed_tx.tx));
    return it == tx_results_.end() ? default_result_ : it->second;
  }

  std::mutex mutex_;
  ExecResult default_result_ = ExecResult::ExecResultOK;
  std::map<TransactionHash, ExecResult> tx_results_;
  std::atomic<size_t> validated_tx_count_{0};
};
static_assert(is_ExecutorSched1<ScriptedValidationExecutorRpc *, x23::Async>);

} // namespace

// Proposes a real block, then validates it with [ScriptedValidationExecutorRpc]
// standing in for the registered executors.
class MempoolValidationExecutorResultTest : public testing::Test {
protected:
  static constexpr size_t kNumBlockTxs = 2;

  void SetUp() override
  {
    fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
    txs_ = generate_unsigned_txs(fib_client, kNumBlockTxs);
    server_.mempool_coord_rpc().schedulercoord_submit_vetted(
        ValidatorID{}, t_to_parallel_batch(txs_)())();

    SchedulerGetTipResult get_tip =
        server_.mempool_coord_rpc().schedcoord_get_tip()();
    ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    parent_ = get_tip.db_tip();
    SchedulerProposalResult res_nominate = propose_block(server_, parent_);
    ASSERT_EQ(res_nominate.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);
    proposal_ = res_nominate.proposed_block().proposal;

    executor_.start_server(/*port=*/0);
    x23::Vec<exec_sched_client_t> &exec_clients =
        server_.mempool_coord_rpc().exec_clients_;
    for (size_t i = 0; i < exec_clients.size(); ++i) {
      swapped_clients_.push_back(
          create_client<ExecutorSched1>(MempoolTestInfra::kAddress,
                                        executor_.port())()
              .value());
    }
    std::swap(exec_clients, swapped_clients_);
    swapped_ = true;
  }

  void TearDown() override
  {
    if (swapped_) {
      std::swap(server_.mempool_coord_rpc().exec_clients_, swapped_clients_);
    }
  }

  ScriptedValidationExecutorRpc &executor() { return *executor_.impl(); }

  SchedulerValidationOutcome validate()
  {
    return validate_block(server_.mempool_coord_rpc(), parent_.id, proposal_)
        .outcome();
  }

  MempoolTestInfra server_;
  SignedTransactionBatch txs_;
  DbTip parent_;
  Proposal proposal_;

private:
  RpcServer<ScriptedValidationExecutorRpc> executor_;
  // The scripted executor's clients until [SetUp()] swaps them in, then the
  // registered executors' clients until [TearDown()] swaps them back.
  x23::Vec<exec_sched_client_t> swapped_clients_;
  bool swapped_ = false;
};

TEST_F(MempoolValidationExecutorResultTest, TxValidationFailureIsInvalid)
{
  executor().script(ExecResult::ExecResultTxValidationFailure);
  EXPECT_EQ(validate(), SchedulerValidationOutcome::SchedulerValidationInvalid);
  EXPECT_EQ(executor().validated_tx_count(), kNumBlockTxs);
}

// A system error means this node could not run the block, which says nothing
// about whether the block is valid.
TEST_F(MempoolValidationExecutorResultTest, SystemErrorIsNotInvalid)
{
  executor().script(ExecResult::ExecResultSystemError);
  EXPECT_EQ(validate(),
            SchedulerValidationOutcome::SchedulerValidationExecutorFailed);
  EXPECT_EQ(executor().validated_tx_count(), kNumBlockTxs);
}

// Once one transaction hits a system error, the others' results come from a
// run this node could not complete, so they cannot show the block is invalid.
TEST_F(MempoolValidationExecutorResultTest,
       SystemErrorOutranksTxValidationFailure)
{
  executor().script(ExecResult::ExecResultTxValidationFailure);
  executor().script_tx(sha256(txs_[0].tx), ExecResult::ExecResultSystemError);
  EXPECT_EQ(validate(),
            SchedulerValidationOutcome::SchedulerValidationExecutorFailed);
  EXPECT_EQ(executor().validated_tx_count(), kNumBlockTxs);
}

namespace {

// How [forge_nondeterministic_data] corrupts one transaction's
// nondeterministic data. A peer controls this field outright, and either way
// the executor's replay fails the transaction with
// [ExecResultTxValidationFailure].
enum class NondeterministicForgery {
  // Claims more bits than it supplies, so the replay rejects the data before
  // the transaction runs.
  kMalformedBitCount,
  // Supplies a bit the transaction never consumes, so the replay runs the
  // transaction to completion and only then rejects it.
  kUnconsumedBit,
};

// [proposal] with the nondeterministic data of its transaction at [index]
// forged as [forgery].
Proposal
forge_nondeterministic_data(Proposal proposal, size_t index,
                            NondeterministicForgery forgery)
{
  x23::XdrVec<NondeterministicProposalData> data;
  CHECK(parallel_batch_to_t(proposal.transactions.nondeterministic_data, data,
                            kNoBatchSizeLimit)());
  CHECK_LT(index, data.size());
  NondeterministicProposalData &forged = data[index];
  switch (forgery) {
  case NondeterministicForgery::kMalformedBitCount:
    forged.nondeterministic_bit_count += 8;
    break;
  case NondeterministicForgery::kUnconsumedBit:
    if (forged.nondeterministic_bit_count % 8 == 0) {
      forged.nondeterministic_bits.push_back(0);
    }
    forged.nondeterministic_bit_count++;
    break;
  }
  proposal.transactions.nondeterministic_data = t_to_parallel_batch(data)();
  return proposal;
}

size_t
proposal_tx_count(const Proposal &proposal)
{
  SignedTransactionHashBatch signed_tx_hashes;
  CHECK(parallel_batch_to_t(proposal.transactions.signed_hash, signed_tx_hashes,
                            kNoBatchSizeLimit)());
  return signed_tx_hashes.size();
}

// Nominates [txs] on top of [db_tip] and returns the proposal, with [txs]
// submitted again so that validating it finds every transaction, as a
// validator sees a block that a peer nominated.
Proposal
nominate_for_validation(MempoolTestInfra &server, const DbTip &db_tip,
                        const SignedTransactionBatch &txs)
{
  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(validator_id,
                                                          t_to_parallel_batch(
                                                              txs)())();
  SchedulerProposalResult res_nominate = propose_block(server, db_tip);
  CHECK_EQ(res_nominate.outcome(),
           SchedulerProposalOutcome::SchedulerProposalOK);
  server.mempool_coord_rpc().schedulercoord_submit_vetted(validator_id,
                                                          t_to_parallel_batch(
                                                              txs)())();
  return res_nominate.proposed_block().proposal;
}

DbTip
current_tip(MempoolTestInfra &server)
{
  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  CHECK_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  return get_tip.db_tip();
}

// A peer forges one transaction's nondeterministic data in an otherwise
// honest block. The executor fails that transaction while the rest of the
// block executes and emits events, so the validation is cancelled with those
// emissions in flight. The validator must vote the block down, release the
// executor, event and snapshot handles the attempt took, and still validate
// and commit the honest block at the same height.
void
expect_forged_block_rejected_then_honest_block_commits(
    NondeterministicForgery forgery)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;
  const DbTip db_tip = current_tip(server);
  const Proposal honest = nominate_for_validation(server, db_tip, txs);
  // The forged transaction sits mid-block, past several executor chunks.
  ASSERT_EQ(proposal_tx_count(honest), kNumTxs);
  const Proposal forged =
      forge_nondeterministic_data(honest, kNumTxs / 2, forgery);

  SchedulerValidationResult res_forged =
      validate_block(server.mempool_coord_rpc(), db_tip.id, forged);
  EXPECT_EQ(res_forged.outcome(),
            SchedulerValidationResult::SchedulerValidationInvalid);

  SchedulerValidationResult res_honest =
      validate_block(server.mempool_coord_rpc(), db_tip.id, honest);
  ASSERT_EQ(res_honest.outcome(),
            SchedulerValidationResult::SchedulerValidationOK);
  EXPECT_EQ(commit_block(server, res_honest.block().block_id, db_tip, honest),
            SchedulerCommitOutcome::SchedulerCommitOK);
}

} // namespace

TEST(Mempool, ValidateRejectsMalformedNondeterministicDataThenCommitsHonest)
{
  expect_forged_block_rejected_then_honest_block_commits(
      NondeterministicForgery::kMalformedBitCount);
}

TEST(Mempool, ValidateRejectsUnconsumedNondeterministicDataThenCommitsHonest)
{
  expect_forged_block_rejected_then_honest_block_commits(
      NondeterministicForgery::kUnconsumedBit);
}

TEST(Mempool, ValidateEmpty)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);

  MempoolTestInfra server;

  const SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);

  Proposal proposal{};
  proposal.header.block_height =
      get_tip.db_tip().value.proposal_header.block_height + 1;
  auto res_validate = validate_block(server.mempool_coord_rpc(),
                                     get_tip.db_tip().id, std::move(proposal));
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationInvalid);
}

TEST(Mempool, ValidateWrongTxsHash)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  auto res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  auto res_commit = commit_block(server, db_tip, res_nominate.proposed_block());
  EXPECT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);

  Proposal proposal = res_nominate.proposed_block().proposal;
  proposal.header.block_height++;
  {
    get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
    EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    db_tip = get_tip.db_tip();
    EXPECT_EQ(db_tip.value.proposal_header.block_height, 2);

    proposal.header.txs_hash[0] ^= 0xff;
  }
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  auto res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationInvalid);
}

TEST(Mempool, ValidateBatchRemoveTxFromProposal)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(validator_id,
                                                          t_to_parallel_batch(
                                                              txs)())();

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  auto res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  auto res_commit = commit_block(server, db_tip, res_nominate.proposed_block());
  EXPECT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);

  // We reuse the [Proposal] struct and make some adjustments for the
  // validation.
  Proposal proposal = res_nominate.proposed_block().proposal;
  proposal.header.block_height++;
  {
    SignedTransactionHashBatch signed_tx_hashes;
    EXPECT_TRUE(parallel_batch_to_t(proposal.transactions.signed_hash,
                                    signed_tx_hashes, kNoBatchSizeLimit)());

    get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
    EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    db_tip = get_tip.db_tip();
    EXPECT_EQ(db_tip.value.proposal_header.block_height, 2);

    // Remove a transaction from the proposal.
    signed_tx_hashes.pop_back();
    x23::XdrVec<NondeterministicProposalData> tx_nondeterministic_data;
    EXPECT_TRUE(parallel_batch_to_t(proposal.transactions.nondeterministic_data,
                                    tx_nondeterministic_data,
                                    kNoBatchSizeLimit)());
    tx_nondeterministic_data.pop_back();

    proposal.transactions.signed_hash = t_to_parallel_batch(signed_tx_hashes)();
    proposal.transactions.nondeterministic_data =
        t_to_parallel_batch(tx_nondeterministic_data)();
  }

  server.mempool_coord_rpc().schedulercoord_submit_vetted(validator_id,
                                                          t_to_parallel_batch(
                                                              txs)())();
  auto res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationInvalid);
}

TEST(Mempool, ValidateBatchMissingTx)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, /*num_txs=*/5);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  server.mempool_coord_rpc().schedulercoord_submit_vetted(validator_id,
                                                          t_to_parallel_batch(
                                                              txs)())();

  SchedulerProposalResult res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  auto res_commit = commit_block(server, db_tip, res_nominate.proposed_block());
  EXPECT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);
  Proposal proposal = res_nominate.proposed_block().proposal;
  proposal.header.block_height++;
  {
    SignedTransactionHashBatch signed_tx_hashes;
    EXPECT_TRUE(parallel_batch_to_t(proposal.transactions.signed_hash,
                                    signed_tx_hashes, kNoBatchSizeLimit)());

    get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
    EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    db_tip = get_tip.db_tip();
    EXPECT_EQ(db_tip.value.proposal_header.block_height, 2);
  }

  // Remove a transaction.
  txs.pop_back();

  server.mempool_coord_rpc().schedulercoord_submit_vetted(validator_id,
                                                          t_to_parallel_batch(
                                                              txs)())();

  auto res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationMissingTxs);
}

TEST(Mempool, ValidateCommit)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  // We propose a block first and then reuse the returned [Proposal] struct
  // for the validation below. The [Proposal] struct contains some data,
  // such as the nondeterministic data, that I would prefer not to have to
  // construct myself in this test.
  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  auto res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  // We reuse the [Proposal] struct.
  Proposal proposal = res_nominate.proposed_block().proposal;
  {
    get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
    EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    db_tip = get_tip.db_tip();
    EXPECT_EQ(db_tip.value.proposal_header.block_height, 1);
  }
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  auto res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationOK);

  auto res_commit =
      commit_block(server, res_validate.block().block_id, db_tip, proposal);
  EXPECT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);

  // Validation resolved the proposal's [SignedTransactionHash]es to the txs'
  // [TransactionHash]es, by which committing the validated block evicts them
  // and records their outcomes.
  std::shared_ptr<Scheduler> scheduler = server.mempool_coord_rpc().scheduler();
  EXPECT_EQ(scheduler->size(), 0UL);
  EXPECT_EQ(scheduler->tx_cache_size(), 0UL);
  EXPECT_FALSE(scheduler->find_tx(sha256(txs[0].tx)));
  const SchedulerTransactionOutcome outcome =
      server.mempool_coord_rpc().schedcoord_lookup_transaction_outcomes(
          {sha256(txs[0].tx)})[0];
  EXPECT_EQ(outcome.status,
            SchedulerTransactionStatus::SchedulerTransactionSucceeded);
  EXPECT_EQ(outcome.height, proposal.header.block_height);
}

// Regression test for a validation-gate leak: the
// [SchedulerValidationUnknownParentBlock] early return in
// [schedulercoord_validate_block()] used to skip
// [decrement_num_validations_in_progress()], leaking the gate increment.
// The commit then waits forever for the count to reach zero,
// so every subsequent [schedulercoord_commit_block()] wedges. (The bench
// harness maps a timeout to success, so a wedged validator is silently
// masked in CI.) Without the fix this test HANGS at the commit below; with
// it, it completes in well under a second.
TEST(Mempool, UnknownParentBlockReleasesValidationGate)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 32);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(validator_id,
                                                          t_to_parallel_batch(
                                                              txs)())();
  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  const DbTip db_tip = get_tip.db_tip();
  auto res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  const Proposal proposal = res_nominate.proposed_block().proposal;

  // Validate against a parent id that is not the last committed block.
  auto res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id + 1, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationUnknownParentBlock);

  // The commit must not wedge on a leaked validation-gate increment.
  auto res_commit = commit_block(server, res_nominate.proposed_block().block_id,
                                 db_tip, proposal);
  EXPECT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);
}

TEST(Mempool, ValidationRejectsHeightGapAbovePendingParent)
{
  MempoolTestInfra server;

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  const DbTip db_tip = get_tip.db_tip();
  auto res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  Proposal above = res_nominate.proposed_block().proposal;
  above.header.block_height = db_tip.value.proposal_header.block_height + 3;

  auto res_validate =
      validate_block(server.mempool_coord_rpc(),
                     res_nominate.proposed_block().block_id, std::move(above));
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationUnknownParentBlock);

  // The validation released its gate increment.
  auto res_commit = commit_block(server, db_tip, res_nominate.proposed_block());
  EXPECT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);
}

// Once committed, heights 0 and 1 are too late to validate, like any other
// committed height.
TEST(Mempool, ValidationAtACommittedGenesisHeightIsTooLate)
{
  MempoolTestInfra server;

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  const DbTip db_tip = get_tip.db_tip();
  ASSERT_GE(db_tip.value.proposal_header.block_height, 1);
  auto res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  for (const BlockHeight height : {BlockHeight{0}, BlockHeight{1}}) {
    Proposal committed = res_nominate.proposed_block().proposal;
    committed.header.block_height = height;
    auto res_validate = validate_block(server.mempool_coord_rpc(), db_tip.id,
                                       std::move(committed));
    EXPECT_EQ(res_validate.outcome(),
              SchedulerValidationResult::SchedulerValidationTooLateToValidate)
        << "height " << height;
  }
}

// A commit whose answer the coordinator did not see may be retried: the tip
// committed again under the value it committed with succeeds, and changes
// nothing. The tip's id under another value is still refused.
TEST(Mempool, CommittingTheTipAgainSucceeds)
{
  MempoolTestInfra server;

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  const DbTip parent = get_tip.db_tip();
  auto res_nominate = propose_block(server, parent);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  const SchedulerProposedBlock &proposed = res_nominate.proposed_block();
  ASSERT_EQ(commit_block(server, parent, proposed),
            SchedulerCommitOutcome::SchedulerCommitOK);
  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  const DbTip tip = get_tip.db_tip();

  EXPECT_EQ(commit_block(server, parent, proposed),
            SchedulerCommitOutcome::SchedulerCommitOK);
  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(get_tip.db_tip().id, tip.id);
  EXPECT_EQ(get_tip.db_tip().value, tip.value);

  ConsensusValue other = consensus_value(parent, proposed.proposal);
  other.proposal_header.storage_hash[0] ^= 1;
  EXPECT_NE(server.mempool_coord_rpc().schedulercoord_commit_block(
                proposed.block_id, std::move(other))(),
            SchedulerCommitOutcome::SchedulerCommitOK);
}

TEST(Mempool, ProposalUsesTransactionRoot)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  const DbTip parent_tip = get_tip.db_tip();

  SchedulerProposalResult res_nominate = propose_block(server, parent_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  const Proposal proposal = res_nominate.proposed_block().proposal;

  SchedulerCommitOutcome res_commit =
      commit_block(server, parent_tip, res_nominate.proposed_block());
  ASSERT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);

  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  SignedTransactionBatch proposed_txs;
  ASSERT_TRUE(parallel_batch_to_t(res_nominate.proposed_block().txs,
                                  proposed_txs, kNoBatchSizeLimit)());
  SignedTransactionHashBatch signed_tx_hashes;
  ASSERT_TRUE(parallel_batch_to_t(proposal.transactions.signed_hash,
                                  signed_tx_hashes, kNoBatchSizeLimit)());
  ASSERT_EQ(signed_tx_hashes.size(), proposed_txs.size());
  ASSERT_FALSE(proposed_txs.empty());

  // [ProposalTxs] names each tx by its exact signed encoding, while the header
  // commits to the txset over the same txs' [TransactionHash]es.
  TransactionHashBatch tx_hashes;
  for (size_t i = 0; i < proposed_txs.size(); i++) {
    EXPECT_EQ(signed_tx_hashes[i], sha256(proposed_txs[i]));
    tx_hashes.push_back(sha256(proposed_txs[i].tx));
  }
  EXPECT_EQ(proposal.header.txs_hash,
            MempoolCoordinatorRpc::get_txset_hash(tx_hashes));
  EXPECT_NE(proposal.header.txs_hash,
            MempoolCoordinatorRpc::get_txset_hash(signed_tx_hashes));
}

TEST(Mempool, RejectsABlockWhoseTimepointPrecedesTheTip)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;
  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  const DbTip parent_tip = get_tip.db_tip();

  // Commit a block carrying a timepoint, so the tip has one to be behind.
  constexpr TimePoint kTipTimepoint = 1'000'000;
  SchedulerProposalResult res_propose =
      propose_block(server, parent_tip,
                    ProposalContext{.block_timepoint = kTipTimepoint});
  ASSERT_EQ(res_propose.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  const Proposal committed = res_propose.proposed_block().proposal;
  ASSERT_EQ(committed.header.block_timepoint, kTipTimepoint);
  ASSERT_EQ(commit_block(server, parent_tip, res_propose.proposed_block()),
            SchedulerCommitOutcome::SchedulerCommitOK);

  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip tip = get_tip.db_tip();
  ASSERT_EQ(tip.value.proposal_header.block_timepoint, kTipTimepoint);

  // Nominating behind the tip is refused.
  EXPECT_EQ(propose_block(server, tip,
                          ProposalContext{.block_timepoint = kTipTimepoint - 1})
                .outcome(),
            SchedulerProposalOutcome::SchedulerProposalError);

  // Equal is allowed: two blocks sharing a timepoint is implausible, not
  // incoherent. This also leaves the mempool able to nominate afterwards,
  // showing the refusal above did not wedge it.
  SchedulerProposalResult equal_timepoint =
      propose_block(server, tip,
                    ProposalContext{.block_timepoint = kTipTimepoint});
  ASSERT_EQ(equal_timepoint.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_EQ(propose_block(server, tip,
                          ProposalContext{.block_timepoint = kTipTimepoint - 1})
                .outcome(),
            SchedulerProposalOutcome::SchedulerProposalError);
  // Commit the nomination.
  ASSERT_EQ(commit_block(server, tip, equal_timepoint.proposed_block()),
            SchedulerCommitOutcome::SchedulerCommitOK);

  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  tip = get_tip.db_tip();
  ASSERT_EQ(tip.value.proposal_header.block_timepoint, kTipTimepoint);

  // Greater than is allowed.
  SchedulerProposalResult greater =
      propose_block(server, tip,
                    ProposalContext{.block_timepoint = kTipTimepoint + 1});
  ASSERT_EQ(greater.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);

  // Proposing and validating do not advance the committed tip.
  // A peer's proposal behind the tip is invalid.
  Proposal backwards = greater.proposed_block().proposal;
  backwards.header.block_timepoint = kTipTimepoint - 1;
  EXPECT_EQ(validate_block(server.mempool_coord_rpc(), tip.id,
                           std::move(backwards))
                .outcome(),
            SchedulerValidationOutcome::SchedulerValidationInvalid);

  // A peer's proposal equal to the tip is allowed.
  Proposal equal = greater.proposed_block().proposal;
  equal.header.block_timepoint = kTipTimepoint;
  EXPECT_EQ(validate_block(server.mempool_coord_rpc(), tip.id, std::move(equal))
                .outcome(),
            SchedulerValidationOutcome::SchedulerValidationOK);

  // A peer's proposal greater than the tip is allowed.
  Proposal greater2 = greater.proposed_block().proposal;
  greater2.header.block_timepoint = kTipTimepoint + 2;
  EXPECT_EQ(validate_block(server.mempool_coord_rpc(), tip.id,
                           std::move(greater2))
                .outcome(),
            SchedulerValidationOutcome::SchedulerValidationOK);
}

TEST(Mempool, ProposeBlockReturnsClosedRootsAndContext)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  const DbTip parent_tip = get_tip.db_tip();

  ProposalContext unsupported_context{.protocol = 1};
  EXPECT_EQ(server.mempool_coord_rpc()
                .schedulercoord_propose_block(parent_tip.id,
                                              unsupported_context)()
                .outcome(),
            SchedulerProposalOutcome::SchedulerProposalError);

  ProposalContext context{.proposer = make_validator_id(0x42),
                          .block_timepoint = 123456789};
  SchedulerProposalResult res_propose =
      server.mempool_coord_rpc().schedulercoord_propose_block(parent_tip.id,
                                                              context)();
  ASSERT_EQ(res_propose.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  const SchedulerProposedBlock &proposed = res_propose.proposed_block();

  EXPECT_EQ(proposed.proposal.header.proposer, context.proposer);
  EXPECT_EQ(proposed.proposal.header.block_timepoint, context.block_timepoint);
  EXPECT_NE(proposed.proposal.header.storage_hash, StorageShortHash{});

  ConsensusValue value = consensus_value(parent_tip, proposed.proposal);
  SchedulerCommitOutcome res_commit =
      server.mempool_coord_rpc().schedulercoord_commit_block(proposed.block_id,
                                                             value)();
  ASSERT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);
  auto forwarded_consensus =
      server.event_sched_rpc().get_committed_consensus_value(
          proposed.block_id)();
  if (!forwarded_consensus.has_value()) {
    ADD_FAILURE() << "Consensus value was not forwarded";
    return;
  }
  EXPECT_EQ(x23::serialize(forwarded_consensus.value()), x23::serialize(value));

  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(get_tip.db_tip().value.proposal_header, proposed.proposal.header);
}

TEST(Mempool, EmptyProposalForwardsConsensusValue)
{
  MempoolTestInfra server;
  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  const DbTip parent_tip = get_tip.db_tip();

  SchedulerProposalResult res_propose =
      server.mempool_coord_rpc().schedulercoord_propose_block(
          parent_tip.id, ProposalContext{})();
  ASSERT_EQ(res_propose.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  const SchedulerProposedBlock &proposed = res_propose.proposed_block();
  EXPECT_TRUE(proposed.proposal.transactions.signed_hash.xdr.empty());
  EXPECT_TRUE(proposed.proposal.transactions.nondeterministic_data.xdr.empty());

  ConsensusValue value = consensus_value(parent_tip, proposed.proposal);
  ASSERT_EQ(server.mempool_coord_rpc().schedulercoord_commit_block(
                proposed.block_id, value)(),
            SchedulerCommitOutcome::SchedulerCommitOK);
  auto forwarded_consensus =
      server.event_sched_rpc().get_committed_consensus_value(
          proposed.block_id)();
  if (!forwarded_consensus.has_value()) {
    ADD_FAILURE() << "Consensus value was not forwarded";
    return;
  }
  EXPECT_EQ(x23::serialize(forwarded_consensus.value()), x23::serialize(value));
}

TEST(Mempool, CommitBlockRejectsMismatchedConsensusValue)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  const DbTip parent_tip = get_tip.db_tip();

  SchedulerProposalResult res_propose =
      server.mempool_coord_rpc().schedulercoord_propose_block(
          parent_tip.id, ProposalContext{})();
  ASSERT_EQ(res_propose.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  const SchedulerProposedBlock &proposed = res_propose.proposed_block();

  const ConsensusValue expected =
      consensus_value(parent_tip, proposed.proposal);
  auto expect_rejected = [&](ConsensusValue value) {
    EXPECT_EQ(server.mempool_coord_rpc().schedulercoord_commit_block(
                  proposed.block_id, std::move(value))(),
              SchedulerCommitOutcome::SchedulerCommitInvalidConsensusValue);
  };

  ConsensusValue wrong_header = expected;
  wrong_header.proposal_header.events_hash[0] ^= 0xff;
  expect_rejected(std::move(wrong_header));

  ConsensusValue wrong_protocol = expected;
  wrong_protocol.protocol = 1;
  expect_rejected(std::move(wrong_protocol));

  ConsensusValue unexpected_upgrade = expected;
  unexpected_upgrade.upgrades.push_back(Upgrade{1});
  expect_rejected(std::move(unexpected_upgrade));

  EXPECT_EQ(server.mempool_coord_rpc().schedulercoord_commit_block(
                proposed.block_id, expected)(),
            SchedulerCommitOutcome::SchedulerCommitOK);

  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(get_tip.db_tip().id, proposed.block_id);
  EXPECT_EQ(get_tip.db_tip().value.proposal_header.block_height,
            proposed.proposal.header.block_height);
}

TEST(Mempool, ValidateBlockRejectsTamperedHeaderRoots)
{
  auto expect_tampered_root_rejected = [](auto tamper) {
    fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
    const SignedTransactionBatch txs =
        generate_unsigned_txs(fib_client, kNumTxs);

    MempoolTestInfra server;

    server.mempool_coord_rpc().schedulercoord_submit_unvetted(
        t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

    SchedulerGetTipResult get_tip =
        server.mempool_coord_rpc().schedcoord_get_tip()();
    ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    const DbTip parent_tip = get_tip.db_tip();

    SchedulerProposalResult res_propose =
        server.mempool_coord_rpc().schedulercoord_propose_block(
            parent_tip.id, ProposalContext{})();
    ASSERT_EQ(res_propose.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);
    Proposal proposal = res_propose.proposed_block().proposal;
    tamper(proposal.header);

    server.mempool_coord_rpc().schedulercoord_submit_unvetted(
        t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

    SchedulerValidationResult res_validate =
        validate_block(server.mempool_coord_rpc(), parent_tip.id,
                       std::move(proposal));
    EXPECT_EQ(res_validate.outcome(),
              SchedulerValidationResult::SchedulerValidationInvalid);
  };

  expect_tampered_root_rejected(
      [](ProposalHeader &header) { header.storage_hash[0] ^= 0xff; });
  expect_tampered_root_rejected(
      [](ProposalHeader &header) { header.events_hash[0] ^= 0xff; });
  expect_tampered_root_rejected(
      [](ProposalHeader &header) { header.outbound_hash[0] ^= 0xff; });
}

TEST(Mempool, ValidateTwo)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  // We propose a block first and then reuse the returned [Proposal] struct
  // for the validation below. The [Proposal] struct contains some data, such
  // as the nondeterministic data, that I would prefer not to have to construct
  // myself in this test.
  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  auto res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  // We reuse the [Proposal] struct.
  Proposal proposal = res_nominate.proposed_block().proposal;
  {
    get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
    EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    db_tip = get_tip.db_tip();
    EXPECT_EQ(db_tip.value.proposal_header.block_height, 1);
  }
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  auto res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationOK);

  auto res_commit =
      commit_block(server, res_validate.block().block_id, db_tip, proposal);
  EXPECT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);

  // Now propose another block.
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  db_tip = get_tip.db_tip();
  EXPECT_EQ(db_tip.value.proposal_header.block_height, 2);

  res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  // Now validate another block.
  proposal = res_nominate.proposed_block().proposal;
  {
    get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
    EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    db_tip = get_tip.db_tip();
    EXPECT_EQ(db_tip.value.proposal_header.block_height, 2);
  }
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationOK);
  res_commit =
      commit_block(server, res_validate.block().block_id, db_tip, proposal);
  EXPECT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);

  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  db_tip = get_tip.db_tip();
  EXPECT_EQ(db_tip.id, res_validate.block().block_id);
  EXPECT_EQ(db_tip.value.proposal_header.block_height, 3);
}

TEST(Mempool, GetTip)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  EXPECT_EQ(db_tip.value.proposal_header.block_height, 1);
  auto event_tip = Registration::registration().event_canonical_tip();
  if (!event_tip.has_value()) {
    ADD_FAILURE() << "Event canonical tip was not published";
    return;
  }
  const EventCanonicalTip &initial_event_tip = event_tip.value();
  EXPECT_EQ(initial_event_tip.block_id, db_tip.id);
  EXPECT_EQ(x23::serialize(initial_event_tip.consensus_value),
            x23::serialize(db_tip.value));

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  // We propose a block first and then reuse the returned [Proposal] struct
  // for the validation below. The [Proposal] struct contains some data,
  // such as the nondeterministic data, that I would prefer not to have to
  // construct myself in this test.
  auto res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  // We reuse the [Proposal] struct.
  Proposal proposal = res_nominate.proposed_block().proposal;
  {
    get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
    EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    db_tip = get_tip.db_tip();
    EXPECT_EQ(db_tip.value.proposal_header.block_height, 1);
  }
  // The nominated block above also contains [txs[0]], we did not commit the
  // block, so [txs[0]] should not be detected as a duplicate.
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  auto res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationResult::SchedulerValidationOK);

  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  db_tip = get_tip.db_tip();
  EXPECT_EQ(db_tip.value.proposal_header.block_height, 1);

  auto res_commit =
      commit_block(server, res_validate.block().block_id, db_tip, proposal);
  EXPECT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);

  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  db_tip = get_tip.db_tip();
  EXPECT_EQ(db_tip.id, res_validate.block().block_id);
  EXPECT_EQ(db_tip.value.proposal_header.block_height, 2);
  event_tip = Registration::registration().event_canonical_tip();
  if (!event_tip.has_value()) {
    ADD_FAILURE() << "Event canonical tip was not updated";
    return;
  }
  const EventCanonicalTip &committed_event_tip = event_tip.value();
  EXPECT_EQ(committed_event_tip.block_id, db_tip.id);
  EXPECT_EQ(x23::serialize(committed_event_tip.consensus_value),
            x23::serialize(db_tip.value));
}

// The gateway health probe calls get_tip every few seconds. It must answer
// with the current tip while a commit holds [commit_lock_], rather than wait
// for the commit to finish.
TEST(Mempool, GetTipDoesNotWaitForCommitLock)
{
  MempoolTestInfra server;
  MempoolCoordinatorRpc &coord = server.mempool_coord_rpc();
  MempoolGatewayRpc gateway(&coord);

  const SchedulerGetTipResult before = coord.schedcoord_get_tip()();
  ASSERT_EQ(before.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);

  const SchedulerProposalResult nomination =
      propose_block(server, before.db_tip());
  ASSERT_EQ(nomination.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  const SchedulerProposedBlock &block = nomination.proposed_block();
  const ConsensusValue value = consensus_value(before.db_tip(), block.proposal);

  // A commit takes [commit_lock_] and then needs this lock, so holding it
  // parks the commit with [commit_lock_] held.
  x23::CoroGuard guard;
  [&]() -> x23::Async<void> {
    co_await guard(coord.scheduler()->pending_native_token_age_update_lock_);
  }()();
  Metrics::Histogram &lock_waits =
      MempoolMetrics::instance().block_commit_lock_wait_seconds;
  const uint64_t waits_before = lock_waits.count();
  x23::Async<SchedulerCommitOutcome> commit =
      coord.schedulercoord_commit_block(block.block_id, value);

  // The commit records its wait once it owns [commit_lock_].
  constexpr auto kTimeout = std::chrono::seconds(10);
  const auto deadline = std::chrono::steady_clock::now() + kTimeout;
  while (lock_waits.count() == waits_before &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const bool commit_locked = lock_waits.count() > waits_before;

  std::future<ExpectedDBTip> gateway_tip = std::async(std::launch::async, [&] {
    return gateway.schedgateway_get_tip()();
  });
  std::future<SchedulerGetTipResult> coord_tip =
      std::async(std::launch::async,
                 [&] { return coord.schedcoord_get_tip()(); });
  const bool gateway_answered =
      gateway_tip.wait_for(kTimeout) == std::future_status::ready;
  const bool coord_answered =
      coord_tip.wait_for(kTimeout) == std::future_status::ready;

  // Release before asserting, so a failure does not leave the waiters hung.
  guard.reset();
  EXPECT_EQ(commit(), SchedulerCommitOutcome::SchedulerCommitOK);

  ASSERT_TRUE(commit_locked) << "the commit never took commit_lock_";
  EXPECT_TRUE(gateway_answered)
      << "schedgateway_get_tip waited on commit_lock_";
  EXPECT_TRUE(coord_answered) << "schedcoord_get_tip waited on commit_lock_";

  // Mid-commit, both report the tip the commit is replacing.
  const ExpectedDBTip from_gateway = gateway_tip.get();
  ASSERT_EQ(from_gateway.error(), RPCError::kRPCNone);
  EXPECT_EQ(x23::serialize(from_gateway.db_tip()),
            x23::serialize(before.db_tip()));
  const SchedulerGetTipResult from_coord = coord_tip.get();
  ASSERT_EQ(from_coord.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(x23::serialize(from_coord.db_tip()),
            x23::serialize(before.db_tip()));

  const SchedulerGetTipResult after = coord.schedcoord_get_tip()();
  ASSERT_EQ(after.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(after.db_tip().id, block.block_id);
}

class MempoolSubmissionAuthTest : public testing::TestWithParam<bool> {
protected:
  static bool is_submit_vetted() { return GetParam(); }

  static SchedGatewaySubmitOutcomeBatch
  submit(MempoolTestInfra &server, const SignedTransactionBatch &txs)
  {
    ParallelSignedTransactionBatch batch = t_to_parallel_batch(txs)();
    if (is_submit_vetted()) {
      server.mempool_coord_rpc().schedulercoord_submit_vetted(ValidatorID{},
                                                              std::move(
                                                                  batch))();
      return {};
    }
    return server.mempool_coord_rpc()
        .submit_unvetted_with_outcomes(std::move(batch))()
        .outcomes();
  }

  static x23::Async<void> commit_empty_block(MempoolTestInfra &server)
  {
    MempoolCoordinatorRpc &coord = server.mempool_coord_rpc();
    SchedulerGetTipResult tip = co_await coord.schedcoord_get_tip();
    EXPECT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);

    SchedulerProposalResult proposed =
        co_await coord.schedulercoord_propose_block(tip.db_tip().id, {});
    EXPECT_EQ(proposed.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);

    SchedulerCommitOutcome committed =
        co_await coord.schedulercoord_commit_block(
            proposed.proposed_block().block_id,
            consensus_value(tip.db_tip(), proposed.proposed_block().proposal));
    EXPECT_EQ(committed, SchedulerCommitOutcome::SchedulerCommitOK);

    co_await coord.wait_for_block_commit(
        tip.db_tip().value.proposal_header.block_height + 1);
  }
};

// A block is committed before the tx starts being verified, so the block height
// advances while the previous block height is what the tx is authenticated
// against. The authentication returns a stale height error, so we check that
// the tx is verified again against the new block height.
TEST_P(MempoolSubmissionAuthTest, StaleHeightRetriesUnchangedAccounts)
{
  MempoolTestInfra server;
  MempoolCoordinatorRpc &coord = server.mempool_coord_rpc();
  coord.wait_for_block_commit(1)();

  fib_client_t client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(client, 1);
  std::vector<BlockHeight> heights;

  coord.set_submission_auth_test_hook([&](BlockHeight height,
                                          const SignedTransactionBatch &batch,
                                          bool after_auth) -> x23::Async<void> {
    EXPECT_EQ(batch.size(), 1UL);
    EXPECT_EQ(batch[0], txs[0]);

    if (after_auth) {
      co_return;
    }

    heights.push_back(height);
    EXPECT_EQ(coord.scheduler()->size(), 0);
    if (heights.size() == 1) {
      co_await commit_empty_block(server);
    }
  });

  SchedGatewaySubmitOutcomeBatch outcomes = submit(server, txs);
  coord.set_submission_auth_test_hook({});

  EXPECT_EQ(heights, (std::vector<BlockHeight>{1, 2}));
  EXPECT_TRUE(coord.scheduler()->is_pending(txs[0], sha256(txs[0].tx)));
  if (!is_submit_vetted()) {
    ASSERT_EQ(outcomes.size(), 1UL);
    EXPECT_EQ(outcomes[0],
              SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  }
}

// When a block is committed immediately after a tx is authenticated but before
// that tx is added to the scheduler runqueue, the tx must be added to the
// scheduler runqueue without authenticating it again *as long as the tx
// wallet's auth data does not change in the newly committed block*.
TEST_P(MempoolSubmissionAuthTest, CommitKeepsVerifiedUnchangedAccounts)
{
  MempoolTestInfra server;
  MempoolCoordinatorRpc &coord = server.mempool_coord_rpc();
  coord.wait_for_block_commit(1)();

  fib_client_t client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(client, 1);
  size_t calls = 0;

  coord.set_submission_auth_test_hook([&](BlockHeight height,
                                          const SignedTransactionBatch &batch,
                                          bool after_auth) -> x23::Async<void> {
    EXPECT_EQ(batch.size(), 1UL);
    EXPECT_EQ(batch[0], txs[0]);

    if (!after_auth) {
      co_return;
    }

    ++calls;
    EXPECT_EQ(calls, 1UL);
    EXPECT_EQ(height, 1);
    EXPECT_EQ(coord.scheduler()->size(), 0);

    // We enforce above that [calls == 1], so we do not need to worry about
    // calling [commit_empty_block()] multiple times.
    co_await commit_empty_block(server);
  });

  SchedGatewaySubmitOutcomeBatch outcomes = submit(server, txs);
  coord.set_submission_auth_test_hook({});

  EXPECT_EQ(calls, 1UL);
  EXPECT_EQ(coord.scheduler()->current_block(), 2);
  EXPECT_TRUE(coord.scheduler()->is_pending(txs[0], sha256(txs[0].tx)));
  if (!is_submit_vetted()) {
    ASSERT_EQ(outcomes.size(), 1UL);
    EXPECT_EQ(outcomes[0],
              SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  }
}

// Auth updates across multiple heights must retry only affected accounts,
// coalesce repeated changes, and retain changes received during a retry.
// Both submission paths must apply the latest results, including a rejection
// becoming valid, while preserving the original transaction/result ordering.
TEST_P(MempoolSubmissionAuthTest,
       RetriesOnlyAccountsChangedAcrossMultipleHeights)
{
  MempoolTestInfra server;
  MempoolCoordinatorRpc &coord = server.mempool_coord_rpc();
  coord.wait_for_block_commit(1)();

  const std::array<ContractAddress, 4> &addresses =
      MempoolTestInfra::kAccountAddresses;
  fib_client_t client_a(addresses[0]);
  fib_client_t client_b(addresses[1]);
  fib_client_t client_c(addresses[2]);
  SignedTransactionBatch a = generate_unsigned_txs(client_a, 2);
  SignedTransactionBatch b = generate_unsigned_txs(client_b, 1);
  SignedTransactionBatch c = generate_unsigned_txs(client_c, 1);

  AddressAuthData auth_a = get_default_account();
  AddressAuthData auth_b = get_default_account();
  auto sign = [&](SignedTransactionBatch &batch, AddressAuthData &auth,
                  Weight required_weight) {
    SecretKey key(CryptographicScheme::Ed25519);
    key.ed25519() = create_key_pair(auth, /*idx=*/0, /*weight=*/1);
    auth.required_weight = required_weight;
    auth.last_written_height = 1;

    server.set_address_auth_data(batch[0].tx.invocation.invoked_address, auth);
    for (SignedTransaction &tx : batch) {
      tx.tx.auth_claim = make_sign_claim(0);
      tx.signatures.push_back(make_signature(key, tx.tx, /*public_key_id=*/0,
                                             MempoolTestInfra::kNetworkHash));
    }
  };
  sign(a, auth_a, /*required_weight=*/1);
  sign(b, auth_b, /*required_weight=*/2);

  // Interleave accounts to check that retried results retain their indices.
  SignedTransactionBatch txs{a[0], b[0], c[0], a[1]};
  auto change = [&](BlockHeight height, size_t account_idx,
                    AddressAuthData &auth,
                    Weight required_weight) -> x23::Async<void> {
    auth.required_weight = required_weight;
    auth.last_written_height = height;
    server.set_address_auth_data(addresses[account_idx], auth);
    // Inject the commit's height and auth callback to isolate retry behavior.
    coord.scheduler()->set_current_block(height);
    co_await server.register_auth_data_updates(
        height, KeyChangeBatch{{.address = addresses[account_idx],
                                .auth_data = x23::Ptr<AddressAuthData>(auth)}});
  };
  std::vector<BlockHeight> heights;
  std::vector<std::multiset<ContractAddress>> accounts;
  coord.set_submission_auth_test_hook([&](BlockHeight height,
                                          const SignedTransactionBatch &batch,
                                          bool after_auth) -> x23::Async<void> {
    if (!after_auth) {
      co_return;
    }

    heights.push_back(height);
    accounts.emplace_back();
    for (const SignedTransaction &tx : batch) {
      accounts.back().insert(tx.tx.invocation.invoked_address);
    }
    EXPECT_EQ(coord.scheduler()->size(), 0);

    if (heights.size() == 1) {
      EXPECT_EQ(heights, (std::vector<BlockHeight>{1}));

      // Account A goes from valid to invalid.
      co_await change(/*height=*/2, /*account_idx=*/0, auth_a,
                      /*required_weight=*/2);
      co_await change(/*height=*/3, /*account_idx=*/0, auth_a,
                      /*required_weight=*/3);
      // Account B goes from invalid to valid.
      co_await change(/*height=*/4, /*account_idx=*/1, auth_b,
                      /*required_weight=*/1);
      // Account C stays unchanged.
    }
    else if (heights.size() == 2) {
      EXPECT_EQ(heights, (std::vector<BlockHeight>{1, 4}));

      // Change the auth data for account A again while we are already retrying
      // the authentication for its txs. Account A now goes from invalid to
      // still invalid, though we still need to re-authenticate A's txs against
      // the new auth data.
      co_await change(/*height=*/5, /*account_idx=*/0, auth_a,
                      /*required_weight=*/4);
    }
  });

  SchedGatewaySubmitOutcomeBatch outcomes = submit(server, txs);
  coord.set_submission_auth_test_hook({});

  EXPECT_EQ(heights, (std::vector<BlockHeight>{1, 4, 5}));
  ASSERT_EQ(accounts.size(), 3UL);
  // Txs for all three accounts are authenticated.
  EXPECT_EQ(accounts[0],
            (std::multiset<ContractAddress>{addresses[0], addresses[0],
                                            addresses[1], addresses[2]}));
  // Txs just for accounts A and B are re-authenticated.
  EXPECT_EQ(accounts[1],
            (std::multiset<ContractAddress>{addresses[0], addresses[0],
                                            addresses[1]}));
  // Txs just for account A are re-authenticated.
  EXPECT_EQ(accounts[2],
            (std::multiset<ContractAddress>{addresses[0], addresses[0]}));
  EXPECT_EQ(coord.scheduler()->size(), 2);
  for (size_t i = 0; i < txs.size(); i++) {
    // Only B's tx (txs[1]) and C's tx (txs[2]) are admitted. A's txs are
    // rejected (txs[0] and txs[3]).
    //
    // C's tx is authenticated successfully--despite no [sign()] call above for
    // C--because C's auth data is default-initialized to have a required weight
    // of 0. Therefore, any tx submitted for C is authenticated successfully,
    // even if the tx is unsigned (as in this case).
    const bool admitted = i == 1 || i == 2;

    EXPECT_EQ(coord.scheduler()->is_pending(txs[i], sha256(txs[i].tx)),
              admitted);
    if (!is_submit_vetted()) {
      ASSERT_EQ(outcomes.size(), txs.size());
      EXPECT_EQ(outcomes[i],
                admitted ? SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted
                         : SchedGatewaySubmitOutcome::
                               SchedGatewaySubmitAuthenticationRejected);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(SubmissionPaths, MempoolSubmissionAuthTest,
                         testing::Bool(),
                         [](const testing::TestParamInfo<bool> &info) {
                           return info.param ? "Vetted" : "Unvetted";
                         });

TEST(Mempool, AuthChangedEvictsInvalidTxs)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);

  MempoolTestInfra server;
  // The fixture commits genesis and the ceremony; wait for the height-1
  // [auth_data_changed()] callback before injecting height 2.
  server.mempool_coord_rpc().wait_for_block_commit(/*expected_height=*/1)();

  AddressAuthData auth_data = get_default_account();
  const Ed25519SecretKey private_key =
      create_key_pair(auth_data, /*idx=*/0, /*weight=*/1);
  auth_data.last_written_height = 1;
  auth_data.required_weight = 1;

  server.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                               auth_data);
  Transaction &tx = txs[0].tx;
  tx.auth_claim = make_sign_claim(0);

  SecretKey sk(CryptographicScheme::Ed25519);
  sk.ed25519() = private_key;
  txs[0].signatures.push_back(make_signature(sk, tx, /*public_key_id=*/0,
                                             MempoolTestInfra::kNetworkHash));

  // Submit the tx; should pass auth (weight 1 >= required 1)
  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);

  // Now raise the required_weight to 10; the tx (weight 1) no longer qualifies
  auth_data.required_weight = 10;
  auth_data.last_written_height = 2;
  server.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                               auth_data);
  KeyChangeBatch key_changes_update = {
      {.address = MempoolTestInfra::kAccountAddresses[0],
       .auth_data = x23::Ptr<AddressAuthData>(auth_data)}};

  server.register_auth_data_updates(2, std::move(key_changes_update))();

  // The auth_data_changed callback should re-verify and evict the tx
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
  // ...from the cache as well as the runqueue.
  EXPECT_TRUE(cache_matches_runqueue(*server.mempool_coord_rpc().scheduler(),
                                     /*nominated=*/0));
}

namespace {

// Transactions that fail authentication at the first and last index of each
// 256-transaction auth call, including the partial last call, in a batch of
// 600: two full calls and a partial third.
constexpr size_t kMultiCallTxs = 600;
constexpr std::array<size_t, 6> kMultiCallFailures = {0,   255, 256,
                                                      511, 512, 599};

bool
is_multi_call_failure(size_t i)
{
  return std::ranges::contains(kMultiCallFailures, i);
}

} // namespace

// A submission larger than one auth call goes to auth as several calls over
// several connections. Each verdict must come back to its own transaction.
TEST(Mempool, SubmissionAcrossSeveralAuthCallsKeepsEachVerdict)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kMultiCallTxs);

  MempoolTestInfra server;

  AddressAuthData auth_data = get_default_account();
  const Ed25519SecretKey private_key =
      create_key_pair(auth_data, /*idx=*/0, /*weight=*/1);
  auth_data.last_written_height = 1;
  auth_data.required_weight = 1;
  server.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                               auth_data);

  SecretKey sk(CryptographicScheme::Ed25519);
  sk.ed25519() = private_key;
  for (size_t i = 0; i < txs.size(); i++) {
    txs[i].tx.auth_claim = make_sign_claim(0);
    DecoratedSignature signature =
        make_signature(sk, txs[i].tx, /*public_key_id=*/0,
                       MempoolTestInfra::kNetworkHash);
    if (is_multi_call_failure(i)) {
      signature.signature.ed25519()[0] ^= 0xff;
    }
    txs[i].signatures.push_back(signature);
  }

  MempoolGatewayRpc gateway(&server.mempool_coord_rpc());
  const SchedGatewaySubmitOutcomeBatch outcomes =
      gateway.schedgateway_submit_tx_batch(t_to_parallel_batch(txs)())()
          .outcomes();
  ASSERT_EQ(outcomes.size(), kMultiCallTxs);
  for (size_t i = 0; i < kMultiCallTxs; i++) {
    EXPECT_EQ(outcomes[i],
              is_multi_call_failure(i)
                  ? SchedGatewaySubmitOutcome::
                        SchedGatewaySubmitAuthenticationRejected
                  : SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted)
        << "tx " << i;
  }
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(),
            kMultiCallTxs - kMultiCallFailures.size());
}

TEST(Mempool, FailedAuthenticationDoesNotInvalidateBlocks)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);

  MempoolTestInfra server;

  AddressAuthData auth_data = get_default_account();
  create_key_pair(auth_data, /*idx=*/0, /*weight=*/1);
  auth_data.last_written_height = 0;
  auth_data.required_weight = 1;
  server.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                               auth_data);

  txs[0].tx.auth_claim = make_sign_claim(0);
  const SignedTransactionHash signed_tx_hash = sha256(txs[0]);

  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);

  auto expect_validation_outcome = [&](auto expected_outcome) {
    SchedulerGetTipResult get_tip =
        server.mempool_coord_rpc().schedcoord_get_tip()();
    EXPECT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);

    SignedTransactionHashBatch signed_tx_hashes{signed_tx_hash};
    x23::XdrVec<NondeterministicProposalData> tx_nondeterministic_data{
        NondeterministicProposalData{}};
    Proposal proposal{
        .header = {.ext = {},
                   .network_hash = MempoolTestInfra::kNetworkHash,
                   .block_height =
                       get_tip.db_tip().value.proposal_header.block_height + 1},
        .transactions = {.ext = {},
                         .signed_hash = t_to_parallel_batch(signed_tx_hashes)(),
                         .nondeterministic_data =
                             t_to_parallel_batch(tx_nondeterministic_data)()}};

    SchedulerValidationResult res_validate =
        validate_block(server.mempool_coord_rpc(), get_tip.db_tip().id,
                       proposal);
    EXPECT_EQ(res_validate.outcome(), expected_outcome);
    return res_validate;
  };

  // A local auth failure must not become a vote against a block. The failed
  // signing was never admitted, so a proposal naming it by
  // [SignedTransactionHash] finds it missing: validation must ask the
  // coordinator for the authoritative [SignedTransaction] instead of voting
  // the block invalid, and must keep doing so however many blocks elapse.
  for (size_t blocks_elapsed = 0; blocks_elapsed < 5; blocks_elapsed++) {
    SchedulerValidationResult res_missing = expect_validation_outcome(
        SchedulerValidationResult::SchedulerValidationMissingTxs);
    ASSERT_EQ(res_missing.missing_signed_tx_hashes().size(), 1UL);
    EXPECT_EQ(res_missing.missing_signed_tx_hashes()[0], signed_tx_hash);

    // Now commit an empty block.
    SchedulerGetTipResult get_tip =
        server.mempool_coord_rpc().schedcoord_get_tip()();
    ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);

    SchedulerProposalResult res_nominate =
        propose_block(server, get_tip.db_tip());
    ASSERT_EQ(res_nominate.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);

    SchedulerCommitOutcome res_commit =
        commit_block(server, get_tip.db_tip(), res_nominate.proposed_block());
    ASSERT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);
  }

  SchedulerValidationResult res_validate = expect_validation_outcome(
      SchedulerValidationResult::SchedulerValidationMissingTxs);
  ASSERT_EQ(res_validate.missing_signed_tx_hashes().size(), 1UL);
  EXPECT_EQ(res_validate.missing_signed_tx_hashes()[0], signed_tx_hash);
}

// [TransactionHash] hashes [Transaction] and deliberately excludes signatures
// so that a third party cannot change an in-flight transaction's identity. A
// failed authentication is therefore a verdict about particular signature
// bytes, while the hash naming it covers every signing of that transaction.
// An attacker who takes a validly signed transaction, corrupts its signatures
// and submits the result must not be able to move this node's verdict on a
// block carrying the genuine transaction.
TEST(Mempool, CorruptedSignatureSubmitCannotPoisonValidation)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);

  MempoolTestInfra server;

  AddressAuthData auth_data = get_default_account();
  const Ed25519SecretKey private_key =
      create_key_pair(auth_data, /*idx=*/0, /*weight=*/1);
  auth_data.last_written_height = 1;
  auth_data.required_weight = 1;
  server.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                               auth_data);

  Transaction &tx = txs[0].tx;
  tx.auth_claim = make_sign_claim(0);

  SecretKey sk(CryptographicScheme::Ed25519);
  sk.ed25519() = private_key;

  // The genuine transaction, correctly signed.
  SignedTransaction good_tx = txs[0];
  good_tx.signatures.push_back(make_signature(sk, tx, /*public_key_id=*/0,
                                              MempoolTestInfra::kNetworkHash));

  // The attacker's copy: identical [Transaction], corrupted signature bytes.
  // The two share a [TransactionHash], which is what makes the attack possible.
  SignedTransaction poisoned_tx = txs[0];
  DecoratedSignature bad_signature =
      make_signature(sk, tx, /*public_key_id=*/0,
                     MempoolTestInfra::kNetworkHash);
  bad_signature.signature.ed25519()[0] ^= 0xff;
  poisoned_tx.signatures.push_back(bad_signature);

  const TransactionHash tx_hash = sha256(tx);
  ASSERT_EQ(sha256(poisoned_tx.tx), tx_hash);
  const SignedTransactionHash good_signed_hash = sha256(good_tx);
  ASSERT_NE(sha256(poisoned_tx), good_signed_hash);

  // The attacker submits the corrupted copy over the unauthenticated path. It
  // must fail authentication and must not be admitted.
  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{poisoned_tx})())();
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);

  // A proposal carrying the genuine transaction must come back as MissingTxs,
  // so the coordinator is asked for the authoritative [SignedTransaction].
  // Voting Invalid here would reject a perfectly good block on the strength of
  // signature bytes this node was handed by an anonymous submitter.
  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);

  SignedTransactionHashBatch signed_tx_hashes{good_signed_hash};
  x23::XdrVec<NondeterministicProposalData> tx_nondeterministic_data{
      NondeterministicProposalData{}};
  Proposal poisoned_proposal{
      .header = {.ext = {},
                 .network_hash = MempoolTestInfra::kNetworkHash,
                 .block_height =
                     get_tip.db_tip().value.proposal_header.block_height + 1},
      .transactions = {.ext = {},
                       .signed_hash = t_to_parallel_batch(signed_tx_hashes)(),
                       .nondeterministic_data =
                           t_to_parallel_batch(tx_nondeterministic_data)()}};

  SchedulerValidationResult res_poisoned =
      validate_block(server.mempool_coord_rpc(), get_tip.db_tip().id,
                     poisoned_proposal);
  ASSERT_EQ(res_poisoned.outcome(),
            SchedulerValidationResult::SchedulerValidationMissingTxs);
  ASSERT_EQ(res_poisoned.missing_signed_tx_hashes().size(), 1UL);
  EXPECT_EQ(res_poisoned.missing_signed_tx_hashes()[0], good_signed_hash);

  // Once the genuine transaction arrives the same hash validates normally: the
  // earlier authentication failure left no residue behind.
  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{good_tx})())();
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);

  SchedulerProposalResult res_nominate =
      propose_block(server, get_tip.db_tip());
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  Proposal good_proposal = res_nominate.proposed_block().proposal;

  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{good_tx})())();

  SchedulerValidationResult res_good =
      validate_block(server.mempool_coord_rpc(), get_tip.db_tip().id,
                     good_proposal);
  EXPECT_EQ(res_good.outcome(),
            SchedulerValidationResult::SchedulerValidationOK);
}

namespace {

struct NamedSigning {
  const char *name;
  SignedTransaction signed_tx;
};

// Signings that share [base_tx] -- and therefore its [TransactionHash] -- but
// that authentication must reject. Between them they cover what someone who
// does not hold the signing key can produce (corrupt, absent, borrowed from
// another key, another transaction, or another network) and the orderings the
// auth-claim rules turn down as malformed.
//
// [key_id_0_sk] signs as registered key 0. [unrelated_sk] is a key the account
// has never registered.
inline std::vector<NamedSigning>
rejectable_signings(const Transaction &base_tx, const SecretKey &key_id_0_sk,
                    const SecretKey &unrelated_sk,
                    const NetworkHash &network_hash)
{
  const DecoratedSignature good =
      make_signature(key_id_0_sk, base_tx, /*public_key_id=*/0, network_hash);

  auto signing = [&base_tx](std::initializer_list<DecoratedSignature> sigs) {
    SignedTransaction out;
    out.tx = base_tx;
    for (const DecoratedSignature &sig : sigs) {
      out.signatures.push_back(sig);
    }
    return out;
  };

  DecoratedSignature flipped = good;
  flipped.signature.ed25519()[0] ^= 0xff;

  DecoratedSignature zeroed = good;
  for (auto &byte : zeroed.signature.ed25519()) {
    byte = 0;
  }

  // A real signature by a key the account does not list.
  const DecoratedSignature unrelated_key =
      make_signature(unrelated_sk, base_tx, /*public_key_id=*/0, network_hash);

  // A real signature by the right key over a different transaction.
  Transaction other_tx = base_tx;
  other_tx.uniquifier.nonce = base_tx.uniquifier.nonce + 1;
  const DecoratedSignature other_message =
      make_signature(key_id_0_sk, other_tx, /*public_key_id=*/0, network_hash);

  // A real signature by the right key over this transaction, but bound to a
  // different network by the signature preimage.
  NetworkHash other_network = network_hash;
  other_network[0] ^= 0xff;
  const DecoratedSignature other_chain =
      make_signature(key_id_0_sk, base_tx, /*public_key_id=*/0, other_network);

  // Valid bytes attributed to a key slot the account has not registered.
  DecoratedSignature unregistered_slot = good;
  unregistered_slot.public_key_id = 1;

  return {
      {"no signatures", signing({})},
      {"bit-flipped signature", signing({flipped})},
      {"zeroed signature", signing({zeroed})},
      {"signature by an unregistered key", signing({unrelated_key})},
      {"signature over a different transaction", signing({other_message})},
      {"signature bound to a different network", signing({other_chain})},
      {"signature attributed to an unregistered slot",
       signing({unregistered_slot})},
      // Signer ids must be strictly increasing, so a repeated id is malformed
      // even though each copy verifies on its own.
      {"duplicated signer id", signing({good, good})},
      {"valid signature followed by a corrupt one", signing({good, flipped})},
  };
}

// Registers [key_id_0_sk] as key 0 with weight 1 and requires weight 1.
inline SecretKey
register_single_signer(MempoolTestInfra &server, Transaction &tx)
{
  AddressAuthData auth_data = get_default_account();
  const Ed25519SecretKey private_key =
      create_key_pair(auth_data, /*idx=*/0, /*weight=*/1);
  auth_data.last_written_height = 1;
  auth_data.required_weight = 1;
  server.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                               auth_data);
  tx.auth_claim = make_sign_claim(0);

  SecretKey sk(CryptographicScheme::Ed25519);
  sk.ed25519() = private_key;
  return sk;
}

inline SecretKey
unregistered_signer()
{
  AddressAuthData scratch = get_default_account();
  SecretKey sk(CryptographicScheme::Ed25519);
  sk.ed25519() = create_key_pair(scratch, /*idx=*/0, /*weight=*/1);
  return sk;
}

} // namespace

TEST(Mempool, AuthenticationFailureIsNotRecorded)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);

  MempoolTestInfra server;
  register_single_signer(server, txs[0].tx);
  const TransactionHash tx_hash = sha256(txs[0].tx);

  const SchedGatewaySubmitOutcomeBatch outcomes =
      server.mempool_coord_rpc()
          .submit_unvetted_with_outcomes(t_to_parallel_batch(txs)())()
          .outcomes();
  ASSERT_EQ(outcomes.size(), 1UL);
  EXPECT_EQ(
      outcomes[0],
      SchedGatewaySubmitOutcome::SchedGatewaySubmitAuthenticationRejected);
  EXPECT_EQ(server.mempool_coord_rpc()
                .scheduler()
                ->lookup_transaction_outcome(tx_hash)
                .status,
            SchedulerTransactionStatus::SchedulerTransactionNotFound);
}

// The property the whole design rests on: [TransactionHash] covers
// [Transaction] and nothing else, so no manipulation of the signatures can
// change it. That is what makes a signature-keyed verdict stored under a
// [TransactionHash] unsound.
TEST(Mempool, TransactionHashIsIndependentOfSignatureManipulation)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);

  MempoolTestInfra server;
  Transaction &tx = txs[0].tx;
  const SecretKey sk = register_single_signer(server, tx);
  const SecretKey unrelated = unregistered_signer();

  SignedTransaction good_tx = txs[0];
  good_tx.signatures.push_back(make_signature(sk, tx, /*public_key_id=*/0,
                                              MempoolTestInfra::kNetworkHash));

  const TransactionHash tx_hash = sha256(tx);
  const SHA256Hash good_signing_hash = sha256(good_tx);

  for (const NamedSigning &attack :
       rejectable_signings(tx, sk, unrelated, MempoolTestInfra::kNetworkHash)) {
    SCOPED_TRACE(attack.name);
    // The manipulated signing is indistinguishable from the genuine one by
    // transaction hash ...
    EXPECT_EQ(sha256(attack.signed_tx.tx), tx_hash);
    // ... and distinguishable by the hash that covers the signatures.
    EXPECT_NE(sha256(attack.signed_tx), good_signing_hash);
  }
}

// No manipulation of a transaction's signatures may let a third party move this
// node's verdict on a block carrying the genuine transaction. Every rejected
// signing must leave validation answering MissingTxs, and the genuine
// transaction must still be admitted and validate afterwards.
TEST(Mempool, NoSignatureManipulationCanInvalidateABlock)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);

  MempoolTestInfra server;
  Transaction &tx = txs[0].tx;
  const SecretKey sk = register_single_signer(server, tx);
  const SecretKey unrelated = unregistered_signer();

  SignedTransaction good_tx = txs[0];
  good_tx.signatures.push_back(make_signature(sk, tx, /*public_key_id=*/0,
                                              MempoolTestInfra::kNetworkHash));
  const SignedTransactionHash good_signed_hash = sha256(good_tx);

  // Submit every rejectable signing over the unauthenticated gateway path,
  // twice each so a resubmission of already-rejected bytes is covered too.
  // None may be admitted.
  for (const NamedSigning &attack :
       rejectable_signings(tx, sk, unrelated, MempoolTestInfra::kNetworkHash)) {
    SCOPED_TRACE(attack.name);
    for (int attempt = 0; attempt < 2; attempt++) {
      server.mempool_coord_rpc().schedulercoord_submit_unvetted(
          t_to_parallel_batch(SignedTransactionBatch{attack.signed_tx})())();
      ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
    }
  }

  // After all of that, a proposal carrying the genuine transaction is still
  // only missing data -- never invalid.
  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);

  SignedTransactionHashBatch signed_tx_hashes{good_signed_hash};
  x23::XdrVec<NondeterministicProposalData> tx_nondeterministic_data{
      NondeterministicProposalData{}};
  Proposal proposal{
      .header = {.ext = {},
                 .network_hash = MempoolTestInfra::kNetworkHash,
                 .block_height =
                     get_tip.db_tip().value.proposal_header.block_height + 1},
      .transactions = {.ext = {},
                       .signed_hash = t_to_parallel_batch(signed_tx_hashes)(),
                       .nondeterministic_data =
                           t_to_parallel_batch(tx_nondeterministic_data)()}};

  SchedulerValidationResult res_missing =
      validate_block(server.mempool_coord_rpc(), get_tip.db_tip().id, proposal);
  ASSERT_EQ(res_missing.outcome(),
            SchedulerValidationResult::SchedulerValidationMissingTxs);
  ASSERT_EQ(res_missing.missing_signed_tx_hashes().size(), 1UL);
  EXPECT_EQ(res_missing.missing_signed_tx_hashes()[0], good_signed_hash);

  // And the genuine signing of that same transaction is still accepted.
  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{good_tx})())();
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);

  SchedulerProposalResult res_nominate =
      propose_block(server, get_tip.db_tip());
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  Proposal good_proposal = res_nominate.proposed_block().proposal;

  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{good_tx})())();

  SchedulerValidationResult res_good =
      validate_block(server.mempool_coord_rpc(), get_tip.db_tip().id,
                     good_proposal);
  EXPECT_EQ(res_good.outcome(),
            SchedulerValidationResult::SchedulerValidationOK);
}

// With k-of-N signers a transaction legitimately has many valid signings, so
// the distinction between "this transaction" and "these signature bytes"
// matters in normal operation and not only under attack.
TEST(Mempool, MultiSignerSigningsShareATransactionHash)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);

  MempoolTestInfra server;

  AddressAuthData auth_data = get_default_account();
  const Ed25519SecretKey key_0 =
      create_key_pair(auth_data, /*idx=*/0, /*weight=*/1);
  const Ed25519SecretKey key_1 =
      create_key_pair(auth_data, /*idx=*/1, /*weight=*/1);
  auth_data.last_written_height = 1;
  auth_data.required_weight = 2;
  server.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                               auth_data);

  Transaction &tx = txs[0].tx;
  AuthClaim claim(AuthClaimType::kSourceAddressAuthData);
  claim.source_address_claim().allowed_keys = 0b11;
  claim.source_address_claim().required_weight = 2;
  tx.auth_claim = claim;

  SecretKey sk_0(CryptographicScheme::Ed25519);
  sk_0.ed25519() = key_0;
  SecretKey sk_1(CryptographicScheme::Ed25519);
  sk_1.ed25519() = key_1;

  const DecoratedSignature sig_0 =
      make_signature(sk_0, tx, /*public_key_id=*/0,
                     MempoolTestInfra::kNetworkHash);
  const DecoratedSignature sig_1 =
      make_signature(sk_1, tx, /*public_key_id=*/1,
                     MempoolTestInfra::kNetworkHash);

  // Signer ids must be strictly increasing, so this is the one accepted
  // ordering and the reverse is malformed.
  SignedTransaction ordered = txs[0];
  ordered.signatures.push_back(sig_0);
  ordered.signatures.push_back(sig_1);

  SignedTransaction reversed = txs[0];
  reversed.signatures.push_back(sig_1);
  reversed.signatures.push_back(sig_0);

  // Only one signer: below the required weight.
  SignedTransaction below_threshold = txs[0];
  below_threshold.signatures.push_back(sig_0);

  const TransactionHash tx_hash = sha256(tx);
  EXPECT_EQ(sha256(reversed.tx), tx_hash);
  EXPECT_EQ(sha256(below_threshold.tx), tx_hash);
  EXPECT_NE(sha256(reversed), sha256(ordered));
  EXPECT_NE(sha256(below_threshold), sha256(ordered));

  // Neither rejected signing is admitted, and neither may keep the properly
  // ordered, fully weighted signing out afterwards.
  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{reversed})())();
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{below_threshold})())();
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);

  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{ordered})())();
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);
}

// Driven entirely through the gateway and coordinator RPCs, with the auth
// change written by ordinary execution rather than injected: a transaction is
// refused for want of signing weight, a committed block lowers the account's
// threshold, and the same bytes are then accepted.
TEST(Mempool, RejectedTransactionAcceptedAfterCommittedAuthChange)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);

  MempoolTestInfra server;
  MempoolGatewayRpc gateway(&server.mempool_coord_rpc());

  // Two keys of weight 1 apiece, against a threshold of 2.
  AddressAuthData auth_data = get_default_account();
  const Ed25519SecretKey key_a =
      create_key_pair(auth_data, /*idx=*/0, /*weight=*/1);
  const Ed25519SecretKey key_b =
      create_key_pair(auth_data, /*idx=*/1, /*weight=*/1);
  auth_data.last_written_height = 1;
  auth_data.required_weight = 2;
  server.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                               auth_data);

  SecretKey sk_a(CryptographicScheme::Ed25519);
  sk_a.ed25519() = key_a;
  SecretKey sk_b(CryptographicScheme::Ed25519);
  sk_b.ed25519() = key_b;

  AuthClaim claim(AuthClaimType::kSourceAddressAuthData);
  claim.source_address_claim().allowed_keys = 0b11;
  claim.source_address_claim().required_weight = 1;

  auto submit_over_gateway = [&](const SignedTransaction &tx) {
    gateway.schedgateway_submit_tx_batch(
        t_to_parallel_batch(SignedTransactionBatch{tx})())();
  };

  // Signed by one key, so weight 1 against a threshold of 2.
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);
  txs[0].tx.auth_claim = claim;
  SignedTransaction underweight = txs[0];
  underweight.signatures.push_back(
      make_signature(sk_a, txs[0].tx, /*public_key_id=*/0,
                     MempoolTestInfra::kNetworkHash));

  submit_over_gateway(underweight);
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
  // Again, rejected the same way.
  submit_over_gateway(underweight);
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);

  // A transaction that does meet the threshold, lowering it to 1.
  SignedTransactionBatch lower_txs = generate_unsigned_txs(fib_client, 1);
  lower_txs[0].tx.invocation =
      fib_client.make_invocation<u8"change_nonce_config">(
          /*gas_amount=*/5'000'000'000, uint32_t{1});
  lower_txs[0].tx.uniquifier.nonce = 99;
  lower_txs[0].tx.auth_claim = claim;
  SignedTransaction lower = lower_txs[0];
  lower.signatures.push_back(make_signature(sk_a, lower_txs[0].tx,
                                            /*public_key_id=*/0,
                                            MempoolTestInfra::kNetworkHash));
  lower.signatures.push_back(make_signature(sk_b, lower_txs[0].tx,
                                            /*public_key_id=*/1,
                                            MempoolTestInfra::kNetworkHash));

  submit_over_gateway(lower);
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  SchedulerProposalResult res_nominate =
      propose_block(server, get_tip.db_tip());
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_TRUE(cache_matches_runqueue(*server.mempool_coord_rpc().scheduler(),
                                     /*nominated=*/1));
  ASSERT_EQ(commit_block(server, get_tip.db_tip(),
                         res_nominate.proposed_block()),
            SchedulerCommitOutcome::SchedulerCommitOK);
  server.mempool_coord_rpc().wait_for_block_commit(
      get_tip.db_tip().value.proposal_header.block_height + 1)();
  EXPECT_TRUE(cache_matches_runqueue(*server.mempool_coord_rpc().scheduler(),
                                     /*nominated=*/0));

  // The same bytes now carry enough weight, and the earlier rejections must
  // not stand in the way.
  submit_over_gateway(underweight);
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);
  EXPECT_TRUE(cache_matches_runqueue(*server.mempool_coord_rpc().scheduler(),
                                     /*nominated=*/0));
}

// A rejection is never remembered: every resubmission of a turned-down
// signing reaches authentication and is judged against the account's current
// auth data, so a signing this node turned down is re-verified -- and can be
// admitted -- once a committed block changes the account's keys.
TEST(Mempool, RejectedSigningIsReverifiedOnEveryResubmission)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);

  MempoolTestInfra server;
  // The fixture commits genesis and the ceremony; wait for the height-1
  // [auth_data_changed()] callback before injecting height 2.
  server.mempool_coord_rpc().wait_for_block_commit(/*expected_height=*/1)();

  // The account lists one key now and a different one after the change, and
  // the transaction is signed by neither. Authentication turns it down either
  // way; the auth-failure counter shows every submission reaching it.
  AddressAuthData initial_auth_data = get_default_account();
  create_key_pair(initial_auth_data, /*idx=*/0, /*weight=*/1);
  initial_auth_data.last_written_height = 1;
  initial_auth_data.required_weight = 1;
  server.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                               initial_auth_data);

  AddressAuthData later_auth_data = get_default_account();
  create_key_pair(later_auth_data, /*idx=*/0, /*weight=*/1);
  later_auth_data.required_weight = 1;

  Transaction &tx = txs[0].tx;
  tx.auth_claim = make_sign_claim(0);

  const SecretKey sk = unregistered_signer();
  SignedTransaction signed_tx = txs[0];
  signed_tx.signatures.push_back(
      make_signature(sk, tx, /*public_key_id=*/0,
                     MempoolTestInfra::kNetworkHash));

  auto submit_over_gateway = [&] {
    server.mempool_coord_rpc().schedulercoord_submit_unvetted(
        t_to_parallel_batch(SignedTransactionBatch{signed_tx})())();
  };
  auto auth_failures = [] {
    return MempoolMetrics::instance().auth_failed_tx_count.value();
  };

  // Rejected against the initial auth data, and again on resubmission: each
  // attempt reaches authentication.
  const ssize_t before = auth_failures();
  submit_over_gateway();
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
  ASSERT_EQ(auth_failures(), before + 1);
  submit_over_gateway();
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
  ASSERT_EQ(auth_failures(), before + 2);

  // The account's keys change.
  later_auth_data.last_written_height = 2;
  server.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                               later_auth_data);
  KeyChangeBatch key_changes = {
      {.address = MempoolTestInfra::kAccountAddresses[0],
       .auth_data = x23::Ptr<AddressAuthData>(later_auth_data)}};
  server.register_auth_data_updates(2, std::move(key_changes))();

  // The same bytes reach authentication again, judged against the new auth
  // data. Had this account's new keys made the signature valid, this is what
  // would let the transaction in.
  submit_over_gateway();
  EXPECT_EQ(auth_failures(), before + 3);
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
}

// A body supplied for a nomination is always authenticated, whatever this
// node concluded about the same bytes over the gateway: dropping one
// unexamined would keep this node from validating the block that referenced
// it. The auth-failure counter shows every path reaching authentication.
TEST(Mempool, VettedSubmissionsAreAlwaysAuthenticated)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);

  MempoolTestInfra server;
  Transaction &tx = txs[0].tx;
  const SecretKey sk = register_single_signer(server, tx);

  SignedTransaction poisoned_tx = txs[0];
  DecoratedSignature bad_signature =
      make_signature(sk, tx, /*public_key_id=*/0,
                     MempoolTestInfra::kNetworkHash);
  bad_signature.signature.ed25519()[0] ^= 0xff;
  poisoned_tx.signatures.push_back(bad_signature);

  auto submit_over_gateway = [&] {
    server.mempool_coord_rpc().schedulercoord_submit_unvetted(
        t_to_parallel_batch(SignedTransactionBatch{poisoned_tx})())();
  };
  auto auth_failures = [] {
    return MempoolMetrics::instance().auth_failed_tx_count.value();
  };

  // The first gateway submission reaches authentication and is turned down.
  const ssize_t before_first = auth_failures();
  submit_over_gateway();
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
  const ssize_t after_first = auth_failures();
  ASSERT_EQ(after_first, before_first + 1);

  // So does the second: rejections are not remembered.
  submit_over_gateway();
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
  EXPECT_EQ(auth_failures(), after_first + 1);

  // The same bytes arriving for a nomination are authenticated regardless of
  // the gateway rejections.
  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id,
      t_to_parallel_batch(SignedTransactionBatch{poisoned_tx})())();
  EXPECT_EQ(auth_failures(), after_first + 2);
}

// A rejected signing is a verdict about those bytes alone. The genuine
// signing shares its [TransactionHash] -- signatures are deliberately outside
// the hash -- so one bad copy from an anonymous submitter must never lock out
// the genuine one.
TEST(Mempool, RejectedSigningDoesNotBlockValidSigning)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);

  // One free slot makes this a regression for capacity-before-auth prefix
  // truncation: the invalid first signing must not starve the valid tail.
  MempoolTestInfra server(/*skip_genesis_block=*/false,
                          /*mempool_tx_size_limit=*/1);

  AddressAuthData auth_data = get_default_account();
  const Ed25519SecretKey private_key =
      create_key_pair(auth_data, /*idx=*/0, /*weight=*/1);
  auth_data.last_written_height = 1;
  auth_data.required_weight = 1;
  server.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                               auth_data);

  Transaction &tx = txs[0].tx;
  tx.auth_claim = make_sign_claim(0);

  SecretKey sk(CryptographicScheme::Ed25519);
  sk.ed25519() = private_key;

  SignedTransaction good_tx = txs[0];
  good_tx.signatures.push_back(make_signature(sk, tx, /*public_key_id=*/0,
                                              MempoolTestInfra::kNetworkHash));

  SignedTransaction poisoned_tx = txs[0];
  DecoratedSignature bad_signature =
      make_signature(sk, tx, /*public_key_id=*/0,
                     MempoolTestInfra::kNetworkHash);
  bad_signature.signature.ed25519()[0] ^= 0xff;
  poisoned_tx.signatures.push_back(bad_signature);

  // Same transaction, so the two share a [TransactionHash] ...
  ASSERT_EQ(sha256(poisoned_tx.tx), sha256(good_tx.tx));
  // ... but different signings, distinguished by their signature bytes.
  ASSERT_NE(sha256(poisoned_tx), sha256(good_tx));

  // One request may contain both signings. Its results stay aligned to the
  // exact signed encodings even though both entries share a transaction hash.
  MempoolGatewayRpc gateway(&server.mempool_coord_rpc());
  const SchedGatewaySubmitOutcomeBatch mixed_outcomes =
      gateway
          .schedgateway_submit_tx_batch(t_to_parallel_batch(
              SignedTransactionBatch{poisoned_tx, good_tx})())()
          .outcomes();
  ASSERT_EQ(mixed_outcomes.size(), 2UL);
  EXPECT_EQ(
      mixed_outcomes[0],
      SchedGatewaySubmitOutcome::SchedGatewaySubmitAuthenticationRejected);
  EXPECT_EQ(mixed_outcomes[1],
            SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);

  // Rejection is request-scoped rather than retained under the shared hash.
  const SchedGatewaySubmitOutcomeBatch rejected_again =
      gateway
          .schedgateway_submit_tx_batch(
              t_to_parallel_batch(SignedTransactionBatch{poisoned_tx})())()
          .outcomes();
  ASSERT_EQ(rejected_again.size(), 1UL);
  EXPECT_EQ(
      rejected_again[0],
      SchedGatewaySubmitOutcome::SchedGatewaySubmitAuthenticationRejected);
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);
}

// A stack restarted over a database that another network produced must fail
// at startup, the way a shard given the wrong --network-hash would, instead of
// publishing that network's tip to every downstream and then failing every
// propose and validate on the parent-id gate.
TEST(Mempool, RestartRejectsDatabaseFromAnotherNetwork)
{
  TmpDir db_dir;
  NetworkHash other_network = MempoolTestInfra::kNetworkHash;
  other_network[0] ^= 0x01;

  // Bring the stack up as one network and let it commit genesis, so the
  // database carries a tip stamped with that network's hash.
  {
    MempoolTestInfra server(
        MempoolTestInfra::Options{.network_hash =
                                      MempoolTestInfra::kNetworkHash,
                                  .db_directory = db_dir.directory()});
    const SchedulerGetTipResult tip =
        server.mempool_coord_rpc().schedcoord_get_tip()();
    ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    EXPECT_EQ(tip.db_tip().value.proposal_header.block_height, 1);
    EXPECT_EQ(tip.db_tip().value.proposal_header.network_hash,
              MempoolTestInfra::kNetworkHash);
  }

#ifdef __cpp_exceptions
  // Restart over the same database as another network. The mempool rejects
  // the coordinator intro that recovers the tip, which fails startup.
  const MempoolTestInfra::Options other_network_options{
      .skip_genesis_block = true,
      .network_hash = other_network,
      .db_directory = db_dir.directory()};
  EXPECT_THROW(
      { MempoolTestInfra rejected(other_network_options); },
      x23::XdrCallFailed);
#endif // __cpp_exceptions

  // Restarting as the network that produced the database recovers its tip.
  MempoolTestInfra restarted(
      MempoolTestInfra::Options{.skip_genesis_block = true,
                                .network_hash = MempoolTestInfra::kNetworkHash,
                                .db_directory = db_dir.directory()});
  const SchedulerGetTipResult tip =
      restarted.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(tip.db_tip().value.proposal_header.block_height, 1);
  EXPECT_EQ(tip.db_tip().value.proposal_header.network_hash,
            MempoolTestInfra::kNetworkHash);
}

namespace {

// Holds the scheduler's tip recovery until released.
class HeldTipDbSchedRpc : public HogDbSchedRpc {
public:
  enum class FirstRecovery { kSucceeds, kFails };

  HeldTipDbSchedRpc(RPCContext &ctx, FirstRecovery first_recovery)
    : HogDbSchedRpc(ctx), fail_next_(first_recovery == FirstRecovery::kFails)
  {}

  x23::Async<DbTipResult> dbsched_get_tip()
  {
    recovery_started_.test_and_set();
    recovery_started_.notify_all();
    while (!released_.load()) {
      co_await released_.wait(false);
    }
    if (fail_next_.exchange(false)) {
      X23_THROW_OR_ABORT(std::runtime_error("injected tip recovery failure"));
    }
    co_return HogDbSchedRpc::dbsched_get_tip();
  }

  void wait_for_recovery() { recovery_started_.wait(false); }

  void release()
  {
    released_.store(true);
    released_.broadcast(&default_threadpool());
  }

private:
  std::atomic_flag recovery_started_;
  x23::CoroFutex<bool> released_{false};
  std::atomic<bool> fail_next_;
};
static_assert(is_DbSched1<HeldTipDbSchedRpc *, x23::MaybeAsync>);

// Signals once an intro or tip read has returned or suspended.
class SignalingCoordinatorRpc : public MempoolCoordinatorRpc {
public:
  using MempoolCoordinatorRpc::MempoolCoordinatorRpc;

  x23::Async<CoordinatorRegistrationOutcome>
  schedulercoord_intro_coord(CoordCard card)
  {
    auto intro =
        MempoolCoordinatorRpc::schedulercoord_intro_coord(std::move(card));
    signal_call();
    co_return co_await intro;
  }

  x23::Async<SchedulerGetTipResult> schedcoord_get_tip()
  {
    auto tip = MempoolCoordinatorRpc::schedcoord_get_tip();
    signal_call();
    co_return co_await tip;
  }

  void wait_for_calls(size_t count)
  {
    size_t started;
    while ((started = calls_started_.load()) < count) {
      calls_started_.wait(started);
    }
  }

private:
  void signal_call()
  {
    calls_started_.fetch_add(1);
    calls_started_.notify_all();
  }

  std::atomic<size_t> calls_started_ = 0;
};
static_assert(is_SchedulerCoord1<SignalingCoordinatorRpc *, x23::MaybeAsync>);

// A second scheduler over [server]'s database whose tip recovery is held.
class RestartedScheduler {
public:
  RestartedScheduler(MempoolTestInfra &server,
                     HeldTipDbSchedRpc::FirstRecovery first_recovery)
    : db_server_(server.db_context(), first_recovery),
      coord_server_(&db_rpc_, &auth_rpc_, MempoolTestInfra::kNetworkHash,
                    MempoolCoordinatorRpc::kDefaultMempoolTxSizeLimit)
  {
    Registration &registration = Registration::registration();
    AuthCard auth_card;
    CHECK(registration.coordinator_registered(&coord_card_));
    CHECK(registration.auth_registered(&auth_card));

    registration.clear();
    registration.set_network_hash(MempoolTestInfra::kNetworkHash);
    CHECK(registration.register_auth(auth_card));
    const std::string db_address =
        std::format("{}:{}", MempoolTestInfra::kAddress,
                    db_server_.start_server(/*port=*/0));
    registration.register_shard({.protocol = version::kHogdProtocol(),
                                 .block_height = 0,
                                 .address_for_exec = db_address.c_str(),
                                 .address_for_sched = db_address.c_str(),
                                 .address_for_auth = db_address.c_str()});
    coord_server_.start_server(/*port=*/0);
  }

  struct Intros {
    std::future<CoordinatorRegistrationOutcome> first;
    std::future<CoordinatorRegistrationOutcome> retry;
  };

  // Retries the intro on a second connection while recovery is held, then
  // releases recovery.
  Intros retry_intro_during_recovery()
  {
    Intros intros;
    intros.first = introduce();
    db_server_.impl()->wait_for_recovery();
    intros.retry = introduce();
    coord_server_.impl()->wait_for_calls(/*count=*/2);
    EXPECT_EQ(intros.retry.wait_for(std::chrono::milliseconds(100)),
              std::future_status::timeout);
    db_server_.impl()->release();
    return intros;
  }

  struct TipRead {
    std::future<CoordinatorRegistrationOutcome> intro;
    std::future<SchedulerGetTipResult> tip;
  };

  // Reads the tip while an intro's recovery is held, then releases recovery.
  TipRead read_tip_during_recovery()
  {
    TipRead read;
    read.intro = introduce();
    db_server_.impl()->wait_for_recovery();
    read.tip = std::async(std::launch::async, [this] { return get_tip(); });
    coord_server_.impl()->wait_for_calls(/*count=*/2);
    EXPECT_EQ(read.tip.wait_for(std::chrono::milliseconds(100)),
              std::future_status::timeout);
    db_server_.impl()->release();
    return read;
  }

  SchedulerGetTipResult get_tip() { return connect().schedcoord_get_tip()(); }

private:
  sched_coord_client_t connect()
  {
    return create_client<SchedulerCoord1>(MempoolTestInfra::kAddress,
                                          coord_server_.port())()
        .value();
  }

  std::future<CoordinatorRegistrationOutcome> introduce()
  {
    return std::async(std::launch::async, [this] {
      return connect().schedulercoord_intro_coord(coord_card_)();
    });
  }

  CoordCard coord_card_;
  RpcServer<HeldTipDbSchedRpc> db_server_;
  MempoolDbRpc db_rpc_;
  MempoolAuthRpc auth_rpc_;
  RpcServer<SignalingCoordinatorRpc> coord_server_;
};

} // namespace

TEST(Mempool, DuplicateIntroWaitsForRecoveredTip)
{
  MempoolTestInfra server(/*skip_genesis_block=*/true);
  GenesisConfigurationBuilder builder;
  auto root_contract = load_stock_genesis_root_contract();
  ASSERT_EQ(server.mempool_coord_rpc().schedcoord_load_genesis_configuration(
                builder.build(MempoolTestInfra::kNetworkHash,
                              StorageCostModel::default_cost_model(),
                              *root_contract, stock_network_config()))(),
            DbSchedResult::DbSchedResultOK);

  RestartedScheduler scheduler(server,
                               HeldTipDbSchedRpc::FirstRecovery::kSucceeds);
  auto [first, retry] = scheduler.retry_intro_during_recovery();
  EXPECT_EQ(first.get(),
            CoordinatorRegistrationOutcome::CoordinatorRegistrationOK);
  EXPECT_EQ(
      retry.get(),
      CoordinatorRegistrationOutcome::CoordinatorRegistrationAlreadyRegistered);

  const SchedulerGetTipResult tip = scheduler.get_tip();
  ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(tip.db_tip().value.proposal_header.block_height, 0);
}

TEST(Mempool, DuplicateIntroReportsNoGenesisBlockForEmptyDatabase)
{
  MempoolTestInfra server(/*skip_genesis_block=*/true);
  RestartedScheduler scheduler(server,
                               HeldTipDbSchedRpc::FirstRecovery::kSucceeds);
  auto [first, retry] = scheduler.retry_intro_during_recovery();
  EXPECT_EQ(first.get(),
            CoordinatorRegistrationOutcome::CoordinatorRegistrationOK);
  EXPECT_EQ(
      retry.get(),
      CoordinatorRegistrationOutcome::CoordinatorRegistrationAlreadyRegistered);
  EXPECT_EQ(scheduler.get_tip().outcome(),
            SchedulerGetTipOutcome::SchedulerGetTipNoGenesisBlock);
}

#ifdef __cpp_exceptions
TEST(Mempool, DuplicateIntroTakesOverAfterFailedRecovery)
{
  MempoolTestInfra server(/*skip_genesis_block=*/true);
  RestartedScheduler scheduler(server,
                               HeldTipDbSchedRpc::FirstRecovery::kFails);
  auto [first, retry] = scheduler.retry_intro_during_recovery();
  EXPECT_THROW(first.get(), x23::XdrCallFailed);
  EXPECT_EQ(retry.get(),
            CoordinatorRegistrationOutcome::CoordinatorRegistrationOK);
}
#endif // __cpp_exceptions

TEST(Mempool, GetTipDuringIntroWaitsForRecoveredTip)
{
  MempoolTestInfra server(/*skip_genesis_block=*/true);
  GenesisConfigurationBuilder builder;
  auto root_contract = load_stock_genesis_root_contract();
  ASSERT_EQ(server.mempool_coord_rpc().schedcoord_load_genesis_configuration(
                builder.build(MempoolTestInfra::kNetworkHash,
                              StorageCostModel::default_cost_model(),
                              *root_contract, stock_network_config()))(),
            DbSchedResult::DbSchedResultOK);

  RestartedScheduler scheduler(server,
                               HeldTipDbSchedRpc::FirstRecovery::kSucceeds);
  auto [intro, pending_tip] = scheduler.read_tip_during_recovery();
  EXPECT_EQ(intro.get(),
            CoordinatorRegistrationOutcome::CoordinatorRegistrationOK);
  const SchedulerGetTipResult tip = pending_tip.get();
  ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  EXPECT_EQ(tip.db_tip().value.proposal_header.block_height, 0);
}

#ifdef __cpp_exceptions
TEST(Mempool, GetTipDuringIntroIsAnsweredWhenRecoveryFails)
{
  MempoolTestInfra server(/*skip_genesis_block=*/true);
  RestartedScheduler scheduler(server,
                               HeldTipDbSchedRpc::FirstRecovery::kFails);
  auto [intro, tip] = scheduler.read_tip_during_recovery();
  EXPECT_THROW(intro.get(), x23::XdrCallFailed);
  EXPECT_EQ(tip.get().outcome(),
            SchedulerGetTipOutcome::SchedulerGetTipNoGenesisBlock);
}
#endif // __cpp_exceptions

TEST(Mempool, GenesisLoadGatewayGetTipDataRace)
{
  MempoolTestInfra server(/*skip_genesis_block=*/true);
  MempoolGatewayRpc gateway(&server.mempool_coord_rpc());
  Registration &registration = Registration::registration();
  EXPECT_FALSE(registration.event_registered(nullptr));
  EventCard event_card{.protocol = version::kHogdProtocol(),
                       .address_for_exec = "127.0.0.1:1",
                       .address_for_sched = "127.0.0.1:2"};
  EXPECT_EQ(MempoolEventRpc::schedevent_prepare_event(event_card).outcome(),
            EventPrepareOutcome::EventPrepareNotReady);

  GenesisConfigurationBuilder builder;
  auto root_contract = load_stock_genesis_root_contract();
  GenesisConfiguration genesis_configuration =
      builder.build(MempoolTestInfra::kNetworkHash,
                    StorageCostModel::default_cost_model(), *root_contract,
                    stock_network_config());

  constexpr size_t kWarmupReads = 100;
  std::atomic<bool> load_done = false;
  std::atomic<bool> failure = false;
  std::atomic<size_t> public_tip_reads = 0;
  std::latch start_latch(2);

  std::thread tip_reader([&]() {
    start_latch.arrive_and_wait();
    do {
      ExpectedDBTip tip = gateway.schedgateway_get_tip()();
      const RPCError error = tip.error();
      if (error != RPCError::kRPCNotFound && error != RPCError::kRPCNone) {
        failure.store(true, std::memory_order_release);
        break;
      }
      if (error == RPCError::kRPCNone &&
          tip.db_tip().value.proposal_header.block_height != 0) {
        failure.store(true, std::memory_order_release);
        break;
      }
      public_tip_reads.fetch_add(1, std::memory_order_relaxed);
    } while (!load_done.load(std::memory_order_acquire));
  });

  std::thread genesis_loader([&]() {
    start_latch.arrive_and_wait();
    while (public_tip_reads.load(std::memory_order_acquire) < kWarmupReads &&
           !failure.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    DbSchedResult result =
        server.mempool_coord_rpc().schedcoord_load_genesis_configuration(
            std::move(genesis_configuration))();
    if (result != DbSchedResult::DbSchedResultOK) {
      failure.store(true, std::memory_order_release);
    }
    load_done.store(true, std::memory_order_release);
  });

  genesis_loader.join();
  tip_reader.join();

  EXPECT_FALSE(failure.load(std::memory_order_acquire));
  EXPECT_GE(public_tip_reads.load(std::memory_order_relaxed), kWarmupReads);

  ExpectedDBTip final_tip = gateway.schedgateway_get_tip()();
  EXPECT_EQ(final_tip.error(), RPCError::kRPCNone);
  EXPECT_EQ(final_tip.db_tip().value.proposal_header.block_height, 0);
  server.register_runtime_after_genesis();
  EXPECT_TRUE(registration.event_registered(nullptr));
}

TEST(Mempool, OperatorStatusBeforeDatabaseRegistration)
{
  NetworkHash network_hash{};
  network_hash.back() = 1;
  auto daemon =
      DaemonProcess::start(HOG_MEMPOOL_BINARY,
                           {"--bind-ip", "127.0.0.1", "--network-hash",
                            format_network_hash(network_hash),
                            "--num-db-shards", "1", "--num-exec-shards", "1",
                            "--operator-port", "0"});
  ASSERT_TRUE(daemon) << daemon.error();
  ASSERT_TRUE(daemon->wait_until_log_contains("PORT mempool.db="));
  const auto metrics = daemon->require_port("mempool.metrics");
  ASSERT_TRUE(metrics) << metrics.error();
  const auto operator_port = daemon->require_port("mempool.operator");
  ASSERT_TRUE(operator_port) << operator_port.error();
  auto client = create_client<Operator1>("127.0.0.1", *operator_port)().value();
  const auto status = client.operator_status()();
  EXPECT_EQ(std::string_view(status.role), "scheduler");
  EXPECT_EQ(status.readiness, OperatorReadiness::OPERATOR_STARTING);
  ASSERT_TRUE(status.network_hash);
  EXPECT_EQ(*status.network_hash, network_hash);
  EXPECT_TRUE(status.positions.empty());

  const auto health =
      request(*metrics, "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n");
  EXPECT_NE(health.find("\"role\":\"scheduler\""), std::string::npos);
  EXPECT_NE(health.find("\"readiness\":\"starting\""), std::string::npos);
  const auto hex_hash = encode_hex(std::as_bytes(std::span(network_hash)));
  EXPECT_NE(health.find("\"network_hash\":\"" + hex_hash + "\""),
            std::string::npos);
}

TEST(Mempool, RuntimeReadinessWaitsForEventAndAllExecutors)
{
  Health::instance().set_role(kSchedulerRole, kSchedulerCommittedPosition,
                              MempoolTestInfra::kNetworkHash)();
  MempoolTestInfra server(/*skip_genesis_block=*/true);
  GenesisConfigurationBuilder builder;
  auto root_contract = load_stock_genesis_root_contract();
  ASSERT_EQ(server.mempool_coord_rpc().schedcoord_load_genesis_configuration(
                builder.build(MempoolTestInfra::kNetworkHash,
                              StorageCostModel::default_cost_model(),
                              *root_contract, stock_network_config()))(),
            DbSchedResult::DbSchedResultOK);

  HttpServer health_server;
  add_health_metrics_routes(health_server);
  const uint16_t health_port =
      health_server.start_server(x23::HostPort{"127.0.0.1", 0});
  auto health_status = [&] {
    return request(health_port,
                   "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n");
  };

  auto runtime_init = std::async(std::launch::async, [&] {
    server.mempool_coord_rpc().finish_runtime_init()();
  });
  EXPECT_EQ(runtime_init.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);
  EXPECT_FALSE(server.mempool_coord_rpc().ready());
  EXPECT_NE(health_status().find("\"status\":\"starting\""), std::string::npos);
  std::promise<void> proposal_suspended;
  auto proposal_suspended_future = proposal_suspended.get_future();
  auto pending_proposal = std::async(std::launch::async, [&] {
    auto proposal =
        server.mempool_coord_rpc().schedulercoord_propose_block(0, {});
    proposal_suspended.set_value();
    return proposal();
  });
  EXPECT_EQ(proposal_suspended_future.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
  EXPECT_EQ(pending_proposal.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);
  // Validation and vetted submission also wait; height 2 is above the tip.
  auto pending_validation = std::async(std::launch::async, [&] {
    Proposal proposal{};
    proposal.header.network_hash = MempoolTestInfra::kNetworkHash;
    proposal.header.block_height = 2;
    return validate_block(server.mempool_coord_rpc(), 0, std::move(proposal))
        .outcome();
  });
  auto pending_submit_vetted = std::async(std::launch::async, [&] {
    server.mempool_coord_rpc().schedulercoord_submit_vetted(
        ValidatorID{}, t_to_parallel_batch(SignedTransactionBatch{})())();
  });
  EXPECT_EQ(pending_validation.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);
  EXPECT_EQ(pending_submit_vetted.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);

  server.register_event_only_after_genesis();
  EXPECT_EQ(runtime_init.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);
  EXPECT_FALSE(server.mempool_coord_rpc().ready());
  EXPECT_NE(health_status().find("\"status\":\"starting\""), std::string::npos);

  server.register_executor_only_after_event();
  ASSERT_EQ(runtime_init.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
  runtime_init.get();
  EXPECT_TRUE(server.mempool_coord_rpc().ready());
  // Coordinator RPCs can proceed, but the public gateway is still closed.
  RpcServer<OperatorRpc> operator_server;
  const auto port = operator_server.start_server(x23::HostPort{"127.0.0.1", 0});
  auto client = create_client<Operator1>("127.0.0.1", port)().value();
  const auto status = client.operator_status()();
  EXPECT_EQ(status.readiness, OperatorReadiness::OPERATOR_STARTING);
  const auto readyz =
      request(health_port, "GET /readyz HTTP/1.1\r\nHost: localhost\r\n\r\n");
  EXPECT_NE(readyz.find("HTTP/1.1 503"), std::string::npos);
  ASSERT_EQ(status.positions.size(), 1U);
  EXPECT_EQ(std::string_view(status.positions[0].name), "committed");
  EXPECT_EQ(status.positions[0].height, 0);
  EXPECT_NE(health_status().find(
                R"("positions":[{"name":"committed","height":0}])"),
            std::string::npos);
  EXPECT_NE(health_status().find("\"status\":\"starting\""), std::string::npos);
  ASSERT_EQ(pending_proposal.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
  EXPECT_EQ(pending_proposal.get().outcome(),
            SchedulerProposalOutcome::SchedulerProposalError);
  ASSERT_EQ(pending_validation.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
  EXPECT_EQ(pending_validation.get(),
            SchedulerValidationOutcome::SchedulerValidationUnknownParentBlock);
  ASSERT_EQ(pending_submit_vetted.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
  pending_submit_vetted.get();
}

// starve-exec: event is up, executor never registers. Readiness must stay
// starting and finish_runtime_init must not return. Register the executor at
// the end so test teardown does not hang.
TEST(Mempool, RuntimeStaysUnreadyWhenExecutorNeverRegisters)
{
  MempoolTestInfra server(/*skip_genesis_block=*/true);
  GenesisConfigurationBuilder builder;
  auto root_contract = load_stock_genesis_root_contract();
  ASSERT_EQ(server.mempool_coord_rpc().schedcoord_load_genesis_configuration(
                builder.build(MempoolTestInfra::kNetworkHash,
                              StorageCostModel::default_cost_model(),
                              *root_contract, stock_network_config()))(),
            DbSchedResult::DbSchedResultOK);

  HttpServer health_server;
  add_health_metrics_routes(health_server);
  const uint16_t health_port =
      health_server.start_server(x23::HostPort{"127.0.0.1", 0});
  auto health_status = [&] {
    return request(health_port,
                   "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n");
  };

  auto runtime_init = std::async(std::launch::async, [&] {
    server.mempool_coord_rpc().finish_runtime_init()();
  });
  server.register_event_only_after_genesis();
  EXPECT_EQ(runtime_init.wait_for(std::chrono::milliseconds(200)),
            std::future_status::timeout);
  EXPECT_FALSE(server.mempool_coord_rpc().ready());
  EXPECT_NE(health_status().find("\"status\":\"starting\""), std::string::npos);

  server.register_executor_only_after_event();
  ASSERT_EQ(runtime_init.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
  runtime_init.get();
  EXPECT_TRUE(server.mempool_coord_rpc().ready());
}

TEST(Mempool, GenesisValidationIsAtomicAndRequiresCommit)
{
  MempoolTestInfra server(/*skip_genesis_block=*/true);
  const StorageCostModel cost_model = StorageCostModel::default_cost_model();

  GenesisConfigurationBuilder builder;
  auto fibonacci_contract = load_rv32_contract("fibonacci.rv32a");
  const SHA256Hash deployment_nonce = make_test_nonce(9001);
  const SHA256Hash second_deployment_nonce = make_test_nonce(9002);
  const int128_t allocation = 1'000'000'000;
  using fibonacci_meta = ContractTraitMeta<fibonacci::Fibonacci>;
  builder.add_distribution(fibonacci_contract, deployment_nonce,
                           fibonacci_meta::entrypoint<u8"fibonacci">(),
                           fibonacci_meta::make_calldata<u8"fibonacci">(
                               uint32_t{0}),
                           allocation);
  builder.add_distribution(fibonacci_contract, second_deployment_nonce,
                           fibonacci_meta::entrypoint<u8"fibonacci">(),
                           fibonacci_meta::make_calldata<u8"fibonacci">(
                               uint32_t{1}),
                           allocation);

  auto [raw_public_key, raw_secret_key] = ed25519_keygen();
  PublicKey public_key(CryptographicScheme::Ed25519);
  public_key.ed25519() = raw_public_key;
  const auto native_account =
      pubkey_auth_address(make_pubkey_account_preimage(public_key, 0));
  if (!native_account.has_value()) {
    ADD_FAILURE() << "native account address derivation failed";
    return;
  }
  builder.add_account_allocation(*native_account, allocation);

  auto root_contract = load_stock_genesis_root_contract();
  GenesisConfiguration genesis =
      builder.build(MempoolTestInfra::kNetworkHash, cost_model, *root_contract,
                    stock_network_config());
  ASSERT_EQ(server.mempool_coord_rpc().schedcoord_load_genesis_configuration(
                std::move(genesis))(),
            DbSchedResult::DbSchedResultOK);

  const auto root_balance =
      server.read_address_balance(kGenesisRootContractAddress);
  ASSERT_TRUE(root_balance.has_value());
  EXPECT_EQ(*root_balance, 0);
  const auto root_age =
      server.read_address_average_native_token_age(kGenesisRootContractAddress);
  ASSERT_TRUE(root_age.has_value());
  NativeTokenAge expected_age{};
  expected_age.address = kGenesisRootContractAddress;
  EXPECT_EQ(*root_age, expected_age);
  for (const auto &address : {kNativeTokenContractAddress, *native_account}) {
    const auto balance = server.read_address_balance(address);
    ASSERT_FALSE(balance.has_value());
    EXPECT_EQ(balance.error(), HogDbCode::kNotFound);
    const auto age = server.read_address_average_native_token_age(address);
    ASSERT_FALSE(age.has_value());
    EXPECT_EQ(age.error(), HogDbCode::kNotFound);
  }
  auto replay_meta =
      server.read_address_replay_cache_meta(kGenesisRootContractAddress);
  ASSERT_FALSE(replay_meta.has_value());
  EXPECT_EQ(replay_meta.error(), HogDbCode::kNotFound);
  auto total_supply = server.read_nnint128(
      ItemKey(kNativeTokenContractAddress, kNativeTokenTotalSupplyKey));
  ASSERT_FALSE(total_supply.has_value());
  EXPECT_EQ(total_supply.error(), HogDbCode::kNotFound);

  const SchedulerGetTipResult parent =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(parent.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  ASSERT_EQ(parent.db_tip().value.proposal_header.block_height, 0);
  const ConfigHash expected_config_hash = compute_config_hash(
      make_config_hash_preimage(cost_model, stock_network_config(),
                                native_default_wallet_hash()));
  EXPECT_EQ(parent.db_tip().value.proposal_header.config_hash,
            expected_config_hash);

  SignedTransactionBatch ceremony_txs;
  ceremony_txs.append_range(
      builder.make_genesis_ceremony_transactions(cost_model));
  ASSERT_EQ(ceremony_txs.size(), 1);
  ASSERT_EQ(ceremony_txs[0].tx.contracts_to_deploy.size(), 1);

  SignedTransactionBatch unauthorized_txs = ceremony_txs;
  unauthorized_txs[0].tx.auth_claim.source_address_claim().required_weight = 1;
  auto coordinator_client = server.mempool_coord_client();
  std::promise<void> ceremony_started;
  auto ceremony_started_future = ceremony_started.get_future();
  auto pending_unauthorized = std::async(std::launch::async, [&] {
    auto submit = coordinator_client.schedulercoord_submit_vetted(
        ValidatorID{}, t_to_parallel_batch(unauthorized_txs)());
    ceremony_started.set_value();
    submit();
    return coordinator_client.schedulercoord_validate_block(
        parent.db_tip().id,
        GenesisBlock::validation_input(parent.db_tip(), unauthorized_txs))();
  });
  ASSERT_EQ(ceremony_started_future.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
  EXPECT_EQ(pending_unauthorized.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);
  EXPECT_FALSE(server.mempool_coord_rpc().ready());

  server.register_runtime_after_genesis();

  ASSERT_EQ(pending_unauthorized.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
  EXPECT_EQ(pending_unauthorized.get().outcome(),
            SchedulerValidationOutcome::SchedulerValidationMissingTxs);

  // Direct credits and deployed fixtures share one atomic ceremony: a failed
  // initializer must leave neither the account balance nor minted supply.
  GenesisConfigurationBuilder failing_builder;
  failing_builder.add_account_allocation(*native_account, allocation);
  ContractEntrypointID missing_initializer{};
  missing_initializer.fill(0xff);
  failing_builder.add_distribution(fibonacci_contract, deployment_nonce,
                                   missing_initializer, {}, allocation);
  SignedTransactionBatch failing_txs;
  failing_txs.append_range(
      failing_builder.make_genesis_ceremony_transactions(cost_model));
  auto execute = [&](const SignedTransactionBatch &txs) {
    coordinator_client.schedulercoord_submit_vetted(ValidatorID{},
                                                    t_to_parallel_batch(
                                                        txs)())();
    return coordinator_client.schedulercoord_validate_block(
        parent.db_tip().id,
        GenesisBlock::validation_input(parent.db_tip(), txs))();
  };
  EXPECT_EQ(execute(failing_txs).outcome(),
            SchedulerValidationOutcome::SchedulerValidationInvalid);
  EXPECT_FALSE(server.read_address_balance(*native_account).has_value());
  EXPECT_FALSE(server
                   .read_nnint128(ItemKey(kNativeTokenContractAddress,
                                          kNativeTokenTotalSupplyKey))
                   .has_value());

  const auto input =
      GenesisBlock::validation_input(parent.db_tip(), ceremony_txs);
  auto malformed = input;
  malformed.transactions.nondeterministic_data = {};
  EXPECT_EQ(coordinator_client
                .schedulercoord_validate_block(parent.db_tip().id, malformed)()
                .outcome(),
            SchedulerValidationOutcome::SchedulerValidationMalformed);

  auto duplicate = ceremony_txs;
  duplicate.push_back(ceremony_txs.front());
  EXPECT_EQ(execute(duplicate).outcome(),
            SchedulerValidationOutcome::SchedulerValidationInvalid);

  const auto result = execute(ceremony_txs);
  ASSERT_EQ(result.outcome(),
            SchedulerValidationOutcome::SchedulerValidationOK);
  const auto &block = result.block();
  EXPECT_EQ(block.header.block_height, 1);
  EXPECT_EQ(block.header.config_hash, expected_config_hash);
  EXPECT_EQ(coordinator_client.schedcoord_get_tip()().db_tip(),
            parent.db_tip());
  EXPECT_FALSE(server.read_address_balance(*native_account).has_value());

  auto value = consensus_value(parent.db_tip(),
                               Proposal{.header = block.header,
                                        .transactions = input.transactions});
  auto wrong = value;
  wrong.prev_hash[0] ^= 1;
  EXPECT_EQ(coordinator_client.schedulercoord_commit_block(block.block_id,
                                                           wrong)(),
            SchedulerCommitOutcome::SchedulerCommitInvalidConsensusValue);
  ASSERT_EQ(coordinator_client.schedulercoord_commit_block(block.block_id,
                                                           value)(),
            SchedulerCommitOutcome::SchedulerCommitOK);
  EXPECT_EQ(coordinator_client.schedulercoord_commit_block(block.block_id,
                                                           value)(),
            SchedulerCommitOutcome::SchedulerCommitOK);

  const ContractAddress deployed =
      calculate_genesis_deployment_address(sha256(*fibonacci_contract),
                                           deployment_nonce);
  ASSERT_TRUE(server.read_address_metadata(deployed).has_value());
  ASSERT_TRUE(server.read_address_balance(deployed).has_value());
  EXPECT_GT(*server.read_address_balance(deployed), 0);
  const ContractAddress second_deployed =
      calculate_genesis_deployment_address(sha256(*fibonacci_contract),
                                           second_deployment_nonce);
  ASSERT_TRUE(server.read_address_metadata(second_deployed).has_value());
  ASSERT_TRUE(server.read_address_balance(second_deployed).has_value());
  EXPECT_GT(*server.read_address_balance(second_deployed), 0);
  ASSERT_TRUE(
      server.read_address_balance(kGenesisRootContractAddress).has_value());
  EXPECT_EQ(*server.read_address_balance(kGenesisRootContractAddress), 0);

  auto native_balance = server.read_address_balance(*native_account);
  ASSERT_TRUE(native_balance.has_value());
  EXPECT_EQ(*native_balance, allocation - cost_model.get_balance_cost());
  EXPECT_FALSE(server.read_address_metadata(*native_account).has_value());
  EXPECT_FALSE(server.read_address_auth_data(*native_account).has_value());
  const auto minted_supply = server.read_nnint128(
      ItemKey(kNativeTokenContractAddress, kNativeTokenTotalSupplyKey));
  ASSERT_TRUE(minted_supply.has_value());
  const int128_t ceremony_funding =
      GenesisTestUtil::funding_per_transaction(cost_model);
  EXPECT_EQ(*minted_supply, (3 * allocation) + ceremony_funding);

  EXPECT_EQ(coordinator_client
                .schedulercoord_validate_block(parent.db_tip().id, input)()
                .outcome(),
            SchedulerValidationOutcome::SchedulerValidationTooLateToValidate);
}

TEST(Mempool, EmptyGenesisValidatesOnConfiguration)
{
  MempoolTestInfra server(/*skip_genesis_block=*/true);
  GenesisConfigurationBuilder builder;
  auto root_contract = load_stock_genesis_root_contract();
  ASSERT_EQ(server.mempool_coord_rpc().schedcoord_load_genesis_configuration(
                builder.build(MempoolTestInfra::kNetworkHash,
                              StorageCostModel::default_cost_model(),
                              *root_contract, stock_network_config()))(),
            DbSchedResult::DbSchedResultOK);
  server.register_runtime_after_genesis();

  const SchedulerGetTipResult parent =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(parent.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  ASSERT_EQ(parent.db_tip().value.proposal_header.block_height, 0);

  SchedulerProposalResult normal_proposal =
      server.mempool_coord_rpc().schedulercoord_propose_block(
          parent.db_tip().id, ProposalContext{.protocol = 0})();
  EXPECT_EQ(normal_proposal.outcome(),
            SchedulerProposalOutcome::SchedulerProposalError);

  auto &rpc = server.mempool_coord_rpc();
  const auto input = GenesisBlock::validation_input(parent.db_tip(), {});
  const auto empty =
      rpc.schedulercoord_validate_block(parent.db_tip().id, input)();
  ASSERT_EQ(empty.outcome(), SchedulerValidationOutcome::SchedulerValidationOK);
  const auto &block = empty.block();
  EXPECT_TRUE(block.signed_transactions.xdr.empty());
  EXPECT_EQ(rpc.schedcoord_get_tip()().db_tip(), parent.db_tip());
  const auto value =
      consensus_value(parent.db_tip(),
                      Proposal{.header = block.header,
                               .transactions = input.transactions});
  rpc.schedulercoord_discard_block(block.block_id)();
  rpc.schedulercoord_discard_block(block.block_id)();
  EXPECT_EQ(rpc.schedulercoord_commit_block(block.block_id, value)(),
            SchedulerCommitOutcome::SchedulerCommitBlockNotFound);
  GenesisBlock::execute_and_commit(rpc, parent.db_tip(), {});
}

TEST(Mempool, SubmitUnvettedDuplicateTxDropped)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 2);
  txs[1].tx.invocation = fib_client.make_invocation<u8"slow_fibonacci">(
      /*gas_amount=*/5'000'000'000, uint32_t{11});
  txs[1].tx.uniquifier = txs[0].tx.uniquifier;

  ASSERT_EQ(txs[0].tx.invocation.invoked_address,
            txs[1].tx.invocation.invoked_address);
  ASSERT_EQ(txs[0].tx.uniquifier.block_expiry_height,
            txs[1].tx.uniquifier.block_expiry_height);
  ASSERT_EQ(txs[0].tx.uniquifier.nonce, txs[1].tx.uniquifier.nonce);
  ASSERT_NE(sha256(txs[0].tx), sha256(txs[1].tx));

  MempoolTestInfra server;

  server.mempool_coord_rpc().schedulercoord_submit_unvetted(
      t_to_parallel_batch(txs)())();
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 2UL);
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->tx_cache_size(), 2UL);

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);

  SchedulerProposalResult res_nominate =
      propose_block(server, get_tip.db_tip());
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  SignedTransactionBatch parsed_txs;
  ASSERT_TRUE(parallel_batch_to_t(res_nominate.proposed_block().txs, parsed_txs,
                                  kNoBatchSizeLimit)());
  ASSERT_EQ(parsed_txs.size(), 1UL);
  ASSERT_TRUE(parsed_txs[0] == txs[0] || parsed_txs[0] == txs[1]);

  const TransactionHash tx0_hash = sha256(txs[0].tx);
  const TransactionHash tx1_hash = sha256(txs[1].tx);
  const SignedTransactionHash tx0_signed_hash = sha256(txs[0]);
  const SignedTransactionHash tx1_signed_hash = sha256(txs[1]);

  SignedTransactionHashBatch signed_tx_hashes;
  ASSERT_TRUE(parallel_batch_to_t(
      res_nominate.proposed_block().proposal.transactions.signed_hash,
      signed_tx_hashes, kNoBatchSizeLimit)());
  ASSERT_EQ(signed_tx_hashes.size(), 1UL);
  ASSERT_TRUE(signed_tx_hashes[0] == tx0_signed_hash ||
              signed_tx_hashes[0] == tx1_signed_hash);

  x23::XdrVec<NondeterministicProposalData> tx_nondeterministic_data;
  ASSERT_TRUE(parallel_batch_to_t(
      res_nominate.proposed_block().proposal.transactions.nondeterministic_data,
      tx_nondeterministic_data, kNoBatchSizeLimit)());
  EXPECT_EQ(tx_nondeterministic_data.size(), 1UL);

  const TransactionHash included_hash =
      signed_tx_hashes[0] == tx0_signed_hash ? tx0_hash : tx1_hash;
  const TransactionHash sibling_hash =
      included_hash == tx0_hash ? tx1_hash : tx0_hash;

  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->tx_cache_size(), 2UL);
  EXPECT_TRUE(server.mempool_coord_rpc().scheduler()->find_tx(included_hash));
  EXPECT_TRUE(server.mempool_coord_rpc().scheduler()->find_tx(sibling_hash));

  SchedulerCommitOutcome res_commit =
      commit_block(server, get_tip.db_tip(), res_nominate.proposed_block());
  ASSERT_EQ(res_commit, SchedulerCommitOutcome::SchedulerCommitOK);

  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->tx_cache_size(), 0UL);
  EXPECT_FALSE(server.mempool_coord_rpc().scheduler()->find_tx(included_hash));
  EXPECT_FALSE(server.mempool_coord_rpc().scheduler()->find_tx(sibling_hash));
}

namespace {

// Two authenticated wrappers over one [body_bytes]-byte Transaction: [thin]
// carries one signature, [fat] all kMaxSigners. Same TransactionHash.
struct SignatureVariants {
  AddressAuthData auth_data;
  SignedTransaction thin;
  SignedTransaction fat;
  TransactionHash tx_hash;
};

SignatureVariants
make_signature_variants(size_t body_bytes)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  SignedTransactionBatch txs = generate_unsigned_txs(fib_client, 1);

  SignatureVariants variants{.auth_data = get_default_account()};
  std::vector<SecretKey> signers;
  signers.reserve(kMaxSigners);
  for (size_t i = 0; i < kMaxSigners; i++) {
    SecretKey signer(CryptographicScheme::Ed25519);
    signer.ed25519() = create_key_pair(variants.auth_data, i, /*weight=*/1);
    signers.push_back(std::move(signer));
  }
  variants.auth_data.last_written_height = 1;
  variants.auth_data.required_weight = 1;

  Transaction &tx = txs[0].tx;
  AuthClaim claim(AuthClaimType::kSourceAddressAuthData);
  claim.source_address_claim().allowed_keys = (uint32_t{1} << kMaxSigners) - 1;
  claim.source_address_claim().required_weight = 1;
  tx.auth_claim = claim;
  tx.invocation.calldata.clear();
  const size_t base = x23::xdr_size(tx);
  CHECK_LE(base, body_bytes);
  tx.invocation.calldata.resize(body_bytes - base, 0);
  CHECK_EQ(x23::xdr_size(tx), body_bytes);

  variants.thin = txs[0];
  variants.thin.signatures.push_back(
      make_signature(signers[0], tx, /*public_key_id=*/0,
                     MempoolTestInfra::kNetworkHash));
  variants.fat = txs[0];
  for (size_t i = 0; i < kMaxSigners; i++) {
    variants.fat.signatures.push_back(
        make_signature(signers[i], tx, /*public_key_id=*/i,
                       MempoolTestInfra::kNetworkHash));
  }
  variants.tx_hash = sha256(tx);
  CHECK_EQ(sha256(variants.thin.tx), variants.tx_hash);
  CHECK_EQ(sha256(variants.fat.tx), variants.tx_hash);
  return variants;
}

// Submits [stx] through the gateway (the authenticated admission path).
SchedGatewaySubmitOutcome
submit_through_gateway(MempoolTestInfra &server, const SignedTransaction &stx)
{
  MempoolGatewayRpc gateway(&server.mempool_coord_rpc());
  const SchedGatewaySubmitOutcomeBatch outcomes =
      gateway
          .schedgateway_submit_tx_batch(
              t_to_parallel_batch(SignedTransactionBatch{stx})())()
          .outcomes();
  CHECK_EQ(outcomes.size(), 1UL);
  return outcomes[0];
}

SignedTransactionHashBatch
nominated_hashes(const Proposal &proposal)
{
  SignedTransactionHashBatch hashes;
  CHECK(parallel_batch_to_t(proposal.transactions.signed_hash, hashes,
                            kNoBatchSizeLimit)());
  return hashes;
}

} // namespace

TEST(Mempool, ProducesThreeNonemptyHeightsBeforeAnyCommit)
{
  MempoolTestInfra server;
  auto client = server.mempool_coord_client();
  auto &rpc = server.mempool_coord_rpc();
  fib_client_t fib(MempoolTestInfra::kAccountAddresses[0]);
  const auto txs = generate_unsigned_txs(fib, 4);
  const auto base = client.schedcoord_get_tip()().db_tip();
  const auto initial = server.auth_checks().committed.load();
  std::vector<DbTip> parents{base};
  std::vector<SchedulerProposedBlock> blocks;
  for (size_t i = 0; i < 3; ++i) {
    client.schedulercoord_submit_unvetted(
        t_to_parallel_batch(SignedTransactionBatch{txs[i]})())();
    auto result = client.schedulercoord_propose_block(
        parents.back().id, ProposalContext{.block_timepoint = 10 + i})();
    ASSERT_EQ(result.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
    auto &block = blocks.emplace_back(std::move(result.proposed_block()));
    EXPECT_EQ(block.proposal.header.block_height,
              parents.back().value.proposal_header.block_height + 1);
    EXPECT_EQ(nominated_hashes(block.proposal),
              SignedTransactionHashBatch{sha256(txs[i])});
    auto value = consensus_value(parents.back(), block.proposal);
    parents.push_back(DbTip{.id = block.block_id, .value = std::move(value)});
    EXPECT_EQ(client.schedcoord_get_tip()().db_tip(), base);
    EXPECT_EQ(server.db_context().get_tip().id, base.id);
  }
  EXPECT_EQ(commit_block(server, parents[1], blocks[1]),
            SchedulerCommitOutcome::SchedulerCommitBlockNotFound);
  EXPECT_EQ(
      propose_block(server, parents[1], {.block_timepoint = 13}).outcome(),
      SchedulerProposalOutcome::SchedulerProposalError);
  EXPECT_EQ(
      propose_block(server, parents[3], {.block_timepoint = 11}).outcome(),
      SchedulerProposalOutcome::SchedulerProposalError);
  for (size_t i = 0; i < blocks.size(); ++i) {
    // The same request replays the same bytes even with descendants pending.
    const auto retry = client.schedulercoord_propose_block(
        parents[i].id, ProposalContext{.block_timepoint = 10 + i})();
    ASSERT_EQ(retry.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
    EXPECT_EQ(retry.proposed_block(), blocks[i]);
    // Re-execution on the now committed parent must give the same header,
    // including storage, events and the replay cache, as speculative execution.
    auto replay = validate_block(rpc, parents[i].id, blocks[i].proposal);
    ASSERT_EQ(replay.outcome(),
              SchedulerValidationOutcome::SchedulerValidationOK);
    ASSERT_EQ(commit_block(server, parents[i], blocks[i]),
              SchedulerCommitOutcome::SchedulerCommitOK);
    EXPECT_EQ(client.schedcoord_get_tip()().db_tip().value,
              parents[i + 1].value);
    if (i == 0) {
      // Slide the window while its original suffix is still outstanding.
      client.schedulercoord_submit_unvetted(
          t_to_parallel_batch(SignedTransactionBatch{txs[3]})())();
      auto next =
          propose_block(server, parents.back(), {.block_timepoint = 13});
      ASSERT_EQ(next.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
      auto &block = blocks.emplace_back(std::move(next.proposed_block()));
      EXPECT_EQ(nominated_hashes(block.proposal),
                SignedTransactionHashBatch{sha256(txs[3])});
      auto value = consensus_value(parents.back(), block.proposal);
      parents.push_back(DbTip{.id = block.block_id, .value = std::move(value)});
    }
  }
  EXPECT_EQ(rpc.scheduler()->tx_cache_size(), 0UL);
  EXPECT_EQ(server.auth_checks().committed.load() - initial, txs.size());
  EXPECT_EQ(server.auth_checks().speculative.load(), 0UL);
}

TEST(Mempool, MixedParentsSurviveOrderedCommit)
{
  MempoolTestInfra server;
  auto &rpc = server.mempool_coord_rpc();
  const auto base = rpc.schedcoord_get_tip()().db_tip();
  fib_client_t fib(MempoolTestInfra::kAccountAddresses[0]);
  constexpr std::array kPeer{false, true, true, false, true, false, true};
  const auto txs = generate_unsigned_txs(fib, kPeer.size());
  std::vector<DbTip> chain{base};
  std::vector<SchedulerProposedBlock> proposals;
  const auto initial = server.auth_checks().committed.load();
  for (size_t i = 0; i < kPeer.size(); ++i) {
    SCOPED_TRACE(i);
    rpc.schedulercoord_submit_unvetted(
        t_to_parallel_batch(SignedTransactionBatch{txs[i]})())();
    auto result =
        propose_block(server, chain.back(), {.block_timepoint = 10 + i});
    ASSERT_EQ(result.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
    const auto &local =
        proposals.emplace_back(std::move(result.proposed_block()));
    ASSERT_EQ(nominated_hashes(local.proposal),
              SignedTransactionHashBatch{sha256(txs[i])});
    DbTip next{.id = local.block_id,
               .value = consensus_value(chain.back(), local.proposal)};
    if (kPeer[i]) {
      // Keep the peer copy as the only way to reach the next height.
      auto validation = validate_block(rpc, chain.back().id, local.proposal);
      ASSERT_EQ(validation.outcome(),
                SchedulerValidationOutcome::SchedulerValidationOK);
      next.id = validation.block().block_id;
      rpc.schedulercoord_discard_block(local.block_id)();
      EXPECT_TRUE(server.db_context().is_snapshot_read_stale(local.block_id));
    }
    chain.push_back(std::move(next));
    EXPECT_EQ(rpc.schedcoord_get_tip()().db_tip(), base);
    EXPECT_EQ(server.db_context().get_tip().id, base.id);
  }
  EXPECT_EQ(rpc.schedulercoord_commit_block(chain[2].id, chain[2].value)(),
            SchedulerCommitOutcome::SchedulerCommitBlockNotFound);
  for (size_t i = 0; i < kPeer.size(); ++i) {
    SCOPED_TRACE(i);
    if (!kPeer[i]) {
      auto retry = propose_block(server, chain[i], {.block_timepoint = 10 + i});
      ASSERT_EQ(retry.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
      EXPECT_EQ(retry.proposed_block(), proposals[i]);
    }
    const auto &winner = chain[i + 1];
    ASSERT_EQ(rpc.schedulercoord_commit_block(winner.id, winner.value)(),
              SchedulerCommitOutcome::SchedulerCommitOK);
    EXPECT_EQ(rpc.schedcoord_get_tip()().db_tip().value, winner.value);
  }
  EXPECT_EQ(rpc.scheduler()->tx_cache_size(), 0UL);
  EXPECT_EQ(server.auth_checks().committed.load() - initial, txs.size());
  EXPECT_EQ(server.auth_checks().speculative.load(), 0UL);
}

TEST(Mempool, ValidatedForkKeepsOnlyWinningDescendants)
{
  MempoolTestInfra server;
  auto &rpc = server.mempool_coord_rpc();
  auto base = rpc.schedcoord_get_tip()().db_tip();
  fib_client_t fib(MempoolTestInfra::kAccountAddresses[0]);
  const auto txs = generate_unsigned_txs(fib, 3);
  std::vector<DbTip> local{base}, peer{base};
  std::vector<Proposal> proposals;
  for (const auto &tx : txs) {
    rpc.schedulercoord_submit_unvetted(
        t_to_parallel_batch(SignedTransactionBatch{tx})())();
    auto result = propose_block(server, local.back());
    ASSERT_EQ(result.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
    const auto &block = result.proposed_block();
    const auto &proposal = proposals.emplace_back(block.proposal);
    local.push_back({.id = block.block_id,
                     .value = consensus_value(local.back(), proposal)});
    auto validated = validate_block(rpc, peer.back().id, proposal);
    ASSERT_EQ(validated.outcome(),
              SchedulerValidationOutcome::SchedulerValidationOK);
    peer.push_back(
        {.id = validated.block().block_id, .value = local.back().value});
  }

  auto sibling = validate_block(rpc, peer[1].id, proposals[1]);
  ASSERT_EQ(sibling.outcome(),
            SchedulerValidationOutcome::SchedulerValidationOK);
  auto grandchild = validate_block(rpc, sibling.block().block_id, proposals[2]);
  ASSERT_EQ(grandchild.outcome(),
            SchedulerValidationOutcome::SchedulerValidationOK);
  rpc.schedulercoord_discard_block(sibling.block().block_id)();
  EXPECT_TRUE(
      server.db_context().is_snapshot_read_stale(grandchild.block().block_id));
  EXPECT_EQ(
      validate_block(rpc, sibling.block().block_id, proposals[2]).outcome(),
      SchedulerValidationOutcome::SchedulerValidationUnknownParentBlock);
  auto bad = peer[1].value;
  bad.prev_hash[0] ^= 1;
  EXPECT_EQ(rpc.schedulercoord_commit_block(peer[1].id, bad)(),
            SchedulerCommitOutcome::SchedulerCommitInvalidConsensusValue);
  ASSERT_EQ(rpc.schedulercoord_commit_block(peer[1].id, peer[1].value)(),
            SchedulerCommitOutcome::SchedulerCommitOK);
  EXPECT_TRUE(server.db_context().is_snapshot_read_stale(local.back().id));
  EXPECT_EQ(rpc.schedulercoord_commit_block(local[2].id, local[2].value)(),
            SchedulerCommitOutcome::SchedulerCommitBlockNotFound);
  EXPECT_EQ(rpc.scheduler()->size(), 2UL);
  const auto child = propose_block(server, peer.back());
  ASSERT_EQ(child.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_TRUE(nominated_hashes(child.proposed_block().proposal).empty());
  EXPECT_EQ(rpc.scheduler()->size(), 0UL);
  for (size_t i = 2; i < peer.size(); ++i) {
    ASSERT_EQ(rpc.schedulercoord_commit_block(peer[i].id, peer[i].value)(),
              SchedulerCommitOutcome::SchedulerCommitOK);
  }
  EXPECT_EQ(commit_block(server, peer.back(), child.proposed_block()),
            SchedulerCommitOutcome::SchedulerCommitOK);
}

TEST(Mempool, DiscardSuffixAndReplaceHeadRestoreReservations)
{
  MempoolTestInfra server;
  auto &rpc = server.mempool_coord_rpc();
  fib_client_t fib(MempoolTestInfra::kAccountAddresses[0]);
  const auto txs = generate_unsigned_txs(fib, 3);
  const auto base = rpc.schedcoord_get_tip()().db_tip();
  std::vector<DbTip> chain{base};
  for (const auto &tx : txs) {
    rpc.schedulercoord_submit_unvetted(
        t_to_parallel_batch(SignedTransactionBatch{tx})())();
    auto result = propose_block(server, chain.back());
    ASSERT_EQ(result.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
    const auto &block = result.proposed_block();
    ASSERT_EQ(nominated_hashes(block.proposal),
              SignedTransactionHashBatch{sha256(tx)});
    if (chain.size() == 1) {
      // Keep a competing validated root with an overlapping transaction.
      auto winner = validate_block(rpc, base.id, block.proposal);
      ASSERT_EQ(winner.outcome(),
                SchedulerValidationOutcome::SchedulerValidationOK);
      chain.front().id = winner.block().block_id;
    }
    chain.push_back(
        DbTip{.id = block.block_id,
              .value = consensus_value(chain.back(), block.proposal)});
  }
  EXPECT_EQ(rpc.scheduler()->size(), 0UL);
  rpc.schedulercoord_discard_block(chain[2].id)();
  EXPECT_EQ(rpc.scheduler()->size(), 2UL);
  EXPECT_TRUE(server.db_context().is_snapshot_read_stale(chain[3].id));
  auto rebuilt = propose_block(server, chain[1]);
  ASSERT_EQ(rebuilt.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  ASSERT_EQ(nominated_hashes(rebuilt.proposed_block().proposal).size(), 2UL);
  ASSERT_EQ(rpc.schedulercoord_commit_block(chain.front().id, chain[1].value)(),
            SchedulerCommitOutcome::SchedulerCommitOK);
  EXPECT_EQ(rpc.scheduler()->size(), 2UL);
  EXPECT_TRUE(server.db_context().is_snapshot_read_stale(
      rebuilt.proposed_block().block_id));
  const auto next = propose_block(server, rpc.schedcoord_get_tip()().db_tip());
  ASSERT_EQ(next.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_EQ(nominated_hashes(next.proposed_block().proposal).size(), 2UL);
}

namespace {
SignedTransactionBatch
threshold_change_txs(
    MempoolTestInfra &server,
    BlockHeight expiry = std::numeric_limits<BlockHeight>::max())
{
  const auto account = MempoolTestInfra::kAccountAddresses[0];
  fib_client_t fib(account);
  auto auth = get_default_account();
  SecretKey a(CryptographicScheme::Ed25519), b(CryptographicScheme::Ed25519);
  a.ed25519() = create_key_pair(auth, 0, 1);
  b.ed25519() = create_key_pair(auth, 1, 1);
  auth.last_written_height = 1;
  auth.required_weight = 1;
  server.set_address_auth_data(account, auth);
  auto txs = generate_unsigned_txs(fib, 4);
  txs[0].tx.invocation =
      fib.make_invocation<u8"change_nonce_config">(5'000'000'000, uint32_t{2});
  txs[3].tx.invocation =
      fib.make_invocation<u8"change_nonce_config">(5'000'000'000, uint32_t{1});
  for (size_t i = 0; i < txs.size(); ++i) {
    auto &tx = txs[i];
    tx.tx.uniquifier.block_expiry_height = expiry;
    tx.tx.auth_claim = AuthClaim(AuthClaimType::kSourceAddressAuthData);
    tx.tx.auth_claim.source_address_claim().allowed_keys = 0b11;
    tx.tx.auth_claim.source_address_claim().required_weight = 1;
    tx.signatures.push_back(
        make_signature(a, tx.tx, 0, MempoolTestInfra::kNetworkHash));
    if (i != 1) {
      tx.signatures.push_back(
          make_signature(b, tx.tx, 1, MempoolTestInfra::kNetworkHash));
    }
  }
  return txs;
}

SchedulerValidationInput
validation_for_signing(const ProposalHeader &parent,
                       const SignedTransaction &tx)
{
  return SchedulerValidationInput{
      .network_hash = parent.network_hash,
      .block_height = parent.block_height + 1,
      .context = {.block_timepoint = parent.block_timepoint},
      .transactions = {.signed_hash = t_to_parallel_batch(
                           SignedTransactionHashBatch{sha256(tx)})(),
                       .nondeterministic_data = t_to_parallel_batch(
                           x23::XdrVec<NondeterministicProposalData>{{}})()},
  };
}
} // namespace

TEST(Mempool, SpeculativeRepairIsLocalToOneCopyOfAParent)
{
  using enum SchedulerValidationOutcome;
  MempoolTestInfra server;
  auto client = server.mempool_coord_client();
  const auto txs = threshold_change_txs(server);
  const auto base = client.schedcoord_get_tip()().db_tip();
  client.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  const auto raise = client.schedulercoord_propose_block(base.id, {})();
  ASSERT_EQ(raise.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  ASSERT_EQ(commit_block(server, base, raise.proposed_block()),
            SchedulerCommitOutcome::SchedulerCommitOK);
  const auto tip = client.schedcoord_get_tip()().db_tip();

  // The same threshold change has two distinct local execution IDs.
  client.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[3]})())();
  const auto lower = client.schedulercoord_propose_block(tip.id, {})();
  ASSERT_EQ(lower.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  const auto &local = lower.proposed_block();
  const auto copy =
      validate_block(server.mempool_coord_rpc(), tip.id, local.proposal);
  ASSERT_EQ(copy.outcome(), SchedulerValidationOK);
  const auto peer = copy.block().block_id;
  ASSERT_NE(peer, local.block_id);
  const auto &weak = txs[1];
  const auto input = validation_for_signing(local.proposal.header, weak);
  const auto missing = client.schedulercoord_validate_block(peer, input)();
  ASSERT_EQ(missing.outcome(), SchedulerValidationMissingTxs);
  ASSERT_EQ(missing.missing_signed_tx_hashes(),
            SignedTransactionHashBatch{sha256(weak)});

  // The requested body under a different signing must not fill the slot.
  auto corrupted = weak;
  corrupted.signatures.front().signature.ed25519()[0] ^= 1;
  const auto before = server.auth_checks().speculative.load();
  client.schedulercoord_submit_vetted(ValidatorID{}, t_to_parallel_batch(
                                                         SignedTransactionBatch{
                                                             corrupted})())();
  EXPECT_EQ(server.auth_checks().speculative.load(), before);
  ASSERT_EQ(client.schedulercoord_validate_block(peer, input)().outcome(),
            SchedulerValidationMissingTxs);
  client.schedulercoord_submit_vetted(ValidatorID{},
                                      t_to_parallel_batch(
                                          SignedTransactionBatch{weak})())();
  EXPECT_EQ(server.auth_checks().speculative.load() - before, 1UL);
  auto repaired = client.schedulercoord_validate_block(peer, input)();
  ASSERT_EQ(repaired.outcome(), SchedulerValidationOK);
  SignedTransactionBatch returned;
  ASSERT_TRUE(parallel_batch_to_t(repaired.block().signed_transactions,
                                  returned, kNoBatchSizeLimit)());
  EXPECT_EQ(returned, SignedTransactionBatch{weak});
  EXPECT_EQ(
      client.schedulercoord_validate_block(local.block_id, input)().outcome(),
      SchedulerValidationMissingTxs);
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->size(), 0UL);

  // The other ID wins. Repair must now go through committed admission.
  ASSERT_EQ(commit_block(server, tip, local),
            SchedulerCommitOutcome::SchedulerCommitOK);
  EXPECT_EQ(client.schedulercoord_validate_block(peer, input)().outcome(),
            SchedulerValidationUnknownParentBlock);
  ASSERT_EQ(
      client.schedulercoord_validate_block(local.block_id, input)().outcome(),
      SchedulerValidationMissingTxs);
  client.schedulercoord_submit_vetted(ValidatorID{},
                                      t_to_parallel_batch(
                                          SignedTransactionBatch{weak})())();
  const auto retry =
      client.schedulercoord_validate_block(local.block_id, input)();
  ASSERT_EQ(retry.outcome(), SchedulerValidationOK);
  EXPECT_EQ(retry.block().header, repaired.block().header);
  EXPECT_EQ(server.auth_checks().speculative.load() - before, 1UL);
  const DbTip parent{.id = local.block_id,
                     .value = consensus_value(tip, local.proposal)};
  const Proposal proposal{.header = retry.block().header,
                          .transactions = input.transactions};
  EXPECT_EQ(commit_block(server, retry.block().block_id, parent, proposal),
            SchedulerCommitOutcome::SchedulerCommitOK);
}

TEST(Mempool, CommitDrainsConcurrentSpeculativeSignings)
{
  using enum SchedulerValidationOutcome;
  MempoolTestInfra server;
  const auto txs = threshold_change_txs(server);
  auto client = server.mempool_coord_client();
  auto other = server.mempool_coord_client();
  const auto base = client.schedcoord_get_tip()().db_tip();
  client.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  auto &paused = server.pause_snapshot_delivery();
  auto resume = [&] {
    paused.store(false);
    paused.broadcast(&default_threadpool());
  };
  paused.store(true);
  x23::Defer release(resume);
  auto root = client.schedulercoord_propose_block(base.id, {})();
  ASSERT_EQ(root.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  const auto &parent = root.proposed_block();
  auto weak = txs[2];
  weak.signatures.pop_back();
  client.schedulercoord_submit_vetted(
      ValidatorID{},
      t_to_parallel_batch(SignedTransactionBatch{txs[2], weak})())();

  // Both encodings pass admission. Only one meets the parent's new threshold.
  const auto strong_input =
      validation_for_signing(parent.proposal.header, txs[2]);
  auto good =
      client.schedulercoord_validate_block(parent.block_id, strong_input);
  auto bad = other.schedulercoord_validate_block(
      parent.block_id, validation_for_signing(parent.proposal.header, weak));
  auto &requests = server.auth_checks().snapshot_requests;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  EXPECT_TRUE(requests.try_acquire_until(deadline));
  EXPECT_TRUE(requests.try_acquire_until(deadline));
  const auto value = consensus_value(base, parent.proposal);
  auto committing = client.schedulercoord_commit_block(parent.block_id, value);
  auto done = std::async(std::launch::async, [&] { return committing(); });
  EXPECT_EQ(done.wait_for(std::chrono::milliseconds(50)),
            std::future_status::timeout);
  EXPECT_EQ(server.db_context().get_tip().id, base.id);
  resume();
  release.release();
  const auto valid = good();
  const auto invalid = bad();
  const auto committed = done.get();
  ASSERT_EQ(valid.outcome(), SchedulerValidationOK);
  EXPECT_EQ(invalid.outcome(), SchedulerValidationInvalid);
  ASSERT_EQ(committed, SchedulerCommitOutcome::SchedulerCommitOK);
  const auto tip = client.schedcoord_get_tip()().db_tip();
  ASSERT_EQ(tip.id, parent.block_id);
  const Proposal proposal{.header = valid.block().header,
                          .transactions = strong_input.transactions};
  EXPECT_EQ(commit_block(server, valid.block().block_id, tip, proposal),
            SchedulerCommitOutcome::SchedulerCommitOK);
}

TEST(Mempool, RepairsSigningAuthorizedOnlyOnPendingParent)
{
  MempoolTestInfra server;
  auto &rpc = server.mempool_coord_rpc();
  const auto txs = threshold_change_txs(server);
  const auto base = rpc.schedcoord_get_tip()().db_tip();
  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  auto raise = propose_block(server, base);
  ASSERT_EQ(raise.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  ASSERT_EQ(commit_block(server, base, raise.proposed_block()),
            SchedulerCommitOutcome::SchedulerCommitOK);
  const auto tip = rpc.schedcoord_get_tip()().db_tip();
  auto empty = propose_block(server, tip);
  ASSERT_EQ(empty.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  auto sibling = validate_block(rpc, tip.id, empty.proposed_block().proposal);
  ASSERT_EQ(sibling.outcome(),
            SchedulerValidationOutcome::SchedulerValidationOK);
  rpc.schedulercoord_discard_block(empty.proposed_block().block_id)();

  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[3]})())();
  auto lower = propose_block(server, tip);
  ASSERT_EQ(lower.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  auto &first = lower.proposed_block();
  ASSERT_EQ(nominated_hashes(first.proposal),
            SignedTransactionHashBatch{sha256(txs[3])});
  const DbTip parent{.id = first.block_id,
                     .value = consensus_value(tip, first.proposal)};
  const auto &weak = txs[1];
  const auto hash = sha256(weak);
  const auto input = validation_for_signing(first.proposal.header, weak);
  auto submit = [&] {
    rpc.schedulercoord_submit_vetted(ValidatorID{},
                                     t_to_parallel_batch(
                                         SignedTransactionBatch{weak})())();
  };
  const auto before = server.auth_checks().speculative.load();
  submit();
  EXPECT_EQ(server.auth_checks().speculative.load(), before);
  auto missing = rpc.schedulercoord_validate_block(parent.id, input)();
  ASSERT_EQ(missing.outcome(),
            SchedulerValidationOutcome::SchedulerValidationMissingTxs);
  ASSERT_EQ(missing.missing_signed_tx_hashes(),
            SignedTransactionHashBatch{hash});
  server.auth_checks().truncate_next_reply = true;
  submit();
  ASSERT_EQ(rpc.schedulercoord_validate_block(parent.id, input)().outcome(),
            SchedulerValidationOutcome::SchedulerValidationMissingTxs);
  submit();
  EXPECT_EQ(server.auth_checks().speculative.load() - before, 2UL);
  EXPECT_EQ(rpc.scheduler()->find_signed_tx(hash), nullptr);
  EXPECT_EQ(rpc.scheduler()->size(), 0UL);
  EXPECT_EQ(rpc.schedulercoord_validate_block(sibling.block().block_id, input)()
                .outcome(),
            SchedulerValidationOutcome::SchedulerValidationMissingTxs);
  const auto child = rpc.schedulercoord_validate_block(parent.id, input)();
  ASSERT_EQ(child.outcome(), SchedulerValidationOutcome::SchedulerValidationOK);
  const DbTip peer{.id = child.block().block_id,
                   .value = consensus_value(
                       parent, Proposal{.header = child.block().header,
                                        .transactions = input.transactions})};
  auto next = propose_block(server, peer);
  ASSERT_EQ(next.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_TRUE(nominated_hashes(next.proposed_block().proposal).empty());
  rpc.schedulercoord_discard_block(next.proposed_block().block_id)();
  EXPECT_EQ(rpc.scheduler()->size(), 0UL);
  auto extension = propose_block(server, peer);
  ASSERT_EQ(extension.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_EQ(rpc.scheduler()->find_tx(sha256(weak.tx)), nullptr);
  ASSERT_EQ(commit_block(server, tip, first),
            SchedulerCommitOutcome::SchedulerCommitOK);

  // The threshold now permits ordinary admission. The peer block still
  // owns the reservation until we drop its last local descendant.
  submit();
  ASSERT_NE(rpc.scheduler()->find_signed_tx(hash), nullptr);
  EXPECT_EQ(rpc.scheduler()->size(), 0UL);
  EXPECT_TRUE(cache_matches_runqueue(*rpc.scheduler(), 1));
  rpc.schedulercoord_discard_block(extension.proposed_block().block_id)();
  EXPECT_EQ(rpc.scheduler()->size(), 1UL);
  EXPECT_TRUE(cache_matches_runqueue(*rpc.scheduler(), 0));
  auto retry = propose_block(server, peer);
  ASSERT_EQ(retry.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_EQ(retry.proposed_block().proposal, next.proposed_block().proposal);
  ASSERT_EQ(rpc.schedulercoord_commit_block(peer.id, peer.value)(),
            SchedulerCommitOutcome::SchedulerCommitOK);
  EXPECT_EQ(rpc.scheduler()->tx_cache_size(), 0UL);
  ASSERT_EQ(commit_block(server, peer, retry.proposed_block()),
            SchedulerCommitOutcome::SchedulerCommitOK);
  EXPECT_EQ(
      rpc.schedcoord_lookup_transaction_outcomes({sha256(weak.tx)})[0].height,
      input.block_height);
}

TEST(Mempool, DiscardDrainsPendingParentValidation)
{
  MempoolTestInfra server;
  auto &rpc = server.mempool_coord_rpc();
  const auto txs = threshold_change_txs(server);
  const auto base = rpc.schedcoord_get_tip()().db_tip();
  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  auto &paused = server.pause_snapshot_delivery();
  auto resume = [&] {
    paused.store(false);
    paused.broadcast(&default_threadpool());
  };
  paused.store(true);
  x23::Defer release(resume);
  auto parent = propose_block(server, base);
  ASSERT_EQ(parent.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  const auto &block = parent.proposed_block();
  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[2]})())();
  const auto input = validation_for_signing(block.proposal.header, txs[2]);
  auto validating = std::async(std::launch::async, [&] {
    return rpc.schedulercoord_validate_block(block.block_id, input)();
  });
  EXPECT_TRUE(server.auth_checks().snapshot_requests.try_acquire_for(
      std::chrono::seconds(3)));
  auto discard = std::async(std::launch::async, [&] {
    rpc.schedulercoord_discard_block(block.block_id)();
  });
  EXPECT_EQ(discard.wait_for(std::chrono::milliseconds(50)),
            std::future_status::timeout);
  resume();
  release.release();
  const auto child = validating.get();
  discard.get();
  ASSERT_EQ(child.outcome(), SchedulerValidationOutcome::SchedulerValidationOK);
  EXPECT_TRUE(
      server.db_context().is_snapshot_read_stale(child.block().block_id));
  EXPECT_EQ(
      rpc.schedulercoord_validate_block(block.block_id, input)().outcome(),
      SchedulerValidationOutcome::SchedulerValidationUnknownParentBlock);
  EXPECT_EQ(rpc.scheduler()->size(), 2UL);
}

TEST(Mempool, ValidationChecksOnlyTheSelectedFork)
{
  MempoolTestInfra server;
  auto &rpc = server.mempool_coord_rpc();
  const auto txs = threshold_change_txs(server);
  const auto base = rpc.schedcoord_get_tip()().db_tip();
  auto empty = propose_block(server, base);
  ASSERT_EQ(empty.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  auto unchanged =
      validate_block(rpc, base.id, empty.proposed_block().proposal);
  ASSERT_EQ(unchanged.outcome(),
            SchedulerValidationOutcome::SchedulerValidationOK);
  rpc.schedulercoord_discard_block(empty.proposed_block().block_id)();

  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  const auto root = propose_block(server, base, {.block_timepoint = 10});
  ASSERT_EQ(root.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  const auto &first = root.proposed_block();
  auto changed = validate_block(rpc, base.id, first.proposal);
  ASSERT_EQ(changed.outcome(),
            SchedulerValidationOutcome::SchedulerValidationOK);
  const DbTip parent{.id = first.block_id,
                     .value = consensus_value(base, first.proposal)};
  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[2]})())();
  const auto child = propose_block(server, parent, {.block_timepoint = 11});
  ASSERT_EQ(child.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  const auto &proposal = child.proposed_block().proposal;
  auto weak = txs[2];
  weak.signatures.pop_back();
  rpc.schedulercoord_submit_vetted(ValidatorID{},
                                   t_to_parallel_batch(
                                       SignedTransactionBatch{weak})())();
  SchedulerValidationInput input{
      .network_hash = proposal.header.network_hash,
      .block_height = proposal.header.block_height,
      .context = {.block_timepoint = 9},
      .transactions = proposal.transactions,
  };
  const auto before = server.auth_checks().speculative.load();
  EXPECT_EQ(rpc.schedulercoord_validate_block(parent.id, input)().outcome(),
            SchedulerValidationOutcome::SchedulerValidationInvalid);
  input.context.block_timepoint = 11;
  input.transactions.signed_hash =
      t_to_parallel_batch(SignedTransactionHashBatch{sha256(weak)})();
  auto ok =
      rpc.schedulercoord_validate_block(unchanged.block().block_id, input)();
  ASSERT_EQ(ok.outcome(), SchedulerValidationOutcome::SchedulerValidationOK);
  EXPECT_EQ(server.auth_checks().speculative.load(), before);
  for (const auto id : {parent.id, changed.block().block_id}) {
    EXPECT_EQ(rpc.schedulercoord_validate_block(id, input)().outcome(),
              SchedulerValidationOutcome::SchedulerValidationInvalid);
  }
  EXPECT_EQ(server.auth_checks().speculative.load() - before, 2UL);
  server.auth_checks().truncate_next_reply = true;
  EXPECT_EQ(validate_block(rpc, changed.block().block_id, proposal).outcome(),
            SchedulerValidationOutcome::SchedulerValidationDbFailed);
  auto winner = validate_block(rpc, changed.block().block_id, proposal);
  ASSERT_EQ(winner.outcome(),
            SchedulerValidationOutcome::SchedulerValidationOK);
  ASSERT_EQ(rpc.schedulercoord_commit_block(changed.block().block_id,
                                            parent.value)(),
            SchedulerCommitOutcome::SchedulerCommitOK);
  rpc.wait_for_block_commit(first.proposal.header.block_height)();
  EXPECT_TRUE(server.db_context().is_snapshot_read_stale(ok.block().block_id));
  EXPECT_EQ(rpc.schedulercoord_commit_block(winner.block().block_id,
                                            consensus_value(parent,
                                                            proposal))(),
            SchedulerCommitOutcome::SchedulerCommitOK);
}

TEST(Mempool, ExtendsValidatedParentBeforeCommit)
{
  MempoolTestInfra server;
  auto &rpc = server.mempool_coord_rpc();
  const auto txs = threshold_change_txs(server);
  const auto base = rpc.schedcoord_get_tip()().db_tip();
  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  const auto proposed = propose_block(server, base, {.block_timepoint = 10});
  ASSERT_EQ(proposed.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  const auto &root = proposed.proposed_block();
  const auto validated = validate_block(rpc, base.id, root.proposal);
  ASSERT_EQ(validated.outcome(),
            SchedulerValidationOutcome::SchedulerValidationOK);
  const DbTip peer{.id = validated.block().block_id,
                   .value = consensus_value(base, root.proposal)};
  // Keep only the validation, as on a node taking over leadership.
  rpc.schedulercoord_discard_block(root.block_id)();
  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[1], txs[2]})())();
  ASSERT_EQ(rpc.scheduler()->size(), 3UL);
  EXPECT_EQ(propose_block(server, peer, {.block_timepoint = 9}).outcome(),
            SchedulerProposalOutcome::SchedulerProposalError);
  EXPECT_EQ(rpc.scheduler()->size(), 3UL);

  const ProposalContext ctx{.block_timepoint = 11};
  server.auth_checks().truncate_next_reply = true;
  EXPECT_EQ(propose_block(server, peer, ctx).outcome(),
            SchedulerProposalOutcome::SchedulerProposalError);
  EXPECT_EQ(rpc.scheduler()->size(), 3UL);
  const auto child = propose_block(server, peer, ctx);
  ASSERT_EQ(child.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_EQ(nominated_hashes(child.proposed_block().proposal),
            SignedTransactionHashBatch{sha256(txs[2])});
  EXPECT_EQ(rpc.scheduler()->size(), 1UL);
  EXPECT_EQ(rpc.schedcoord_get_tip()().db_tip(), base);
  EXPECT_EQ(propose_block(server, peer, ctx), child);
  EXPECT_EQ(propose_block(server, base, {.block_timepoint = 10}).outcome(),
            SchedulerProposalOutcome::SchedulerProposalError);

  rpc.schedulercoord_discard_block(child.proposed_block().block_id)();
  ASSERT_EQ(rpc.scheduler()->size(), 3UL);
  const auto replacement = propose_block(server, peer, ctx);
  ASSERT_EQ(replacement.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  const auto &next = replacement.proposed_block();
  EXPECT_NE(next.block_id, child.proposed_block().block_id);
  EXPECT_EQ(next.proposal, child.proposed_block().proposal);
  ASSERT_EQ(rpc.schedulercoord_commit_block(peer.id, peer.value)(),
            SchedulerCommitOutcome::SchedulerCommitOK);
  EXPECT_EQ(propose_block(server, peer, ctx), replacement);
  ASSERT_EQ(commit_block(server, peer, next),
            SchedulerCommitOutcome::SchedulerCommitOK);
  EXPECT_EQ(rpc.schedcoord_get_tip()().db_tip().value,
            consensus_value(peer, next.proposal));
  const auto outcomes = rpc.schedcoord_lookup_transaction_outcomes(
      {sha256(txs[0].tx), sha256(txs[2].tx)});
  ASSERT_EQ(outcomes.size(), 2UL);
  EXPECT_EQ(outcomes[0].height, peer.value.proposal_header.block_height);
  EXPECT_EQ(outcomes[1].height, next.proposal.header.block_height);
}

TEST(Mempool, FailedParentAuthLookupKeepsParentAndRestoresChild)
{
  MempoolTestInfra server;
  auto &rpc = server.mempool_coord_rpc();
  const auto txs = threshold_change_txs(server);
  const auto base = rpc.schedcoord_get_tip()().db_tip();
  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  auto root = propose_block(server, base);
  ASSERT_EQ(root.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  const BlockID id = root.proposed_block().block_id;
  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[1], txs[2]})())();
  ASSERT_EQ(rpc.scheduler()->size(), 2UL);

  // A partial reply must fail the whole proposal and preserve both signings.
  server.auth_checks().truncate_next_reply = true;
  auto failed = rpc.schedulercoord_propose_block(id, {})();
  EXPECT_EQ(failed.outcome(), SchedulerProposalOutcome::SchedulerProposalError);
  EXPECT_EQ(rpc.scheduler()->size(), 2UL);
  EXPECT_EQ(server.db_context().get_tip().id, base.id);

  auto retry = rpc.schedulercoord_propose_block(id, {})();
  ASSERT_EQ(retry.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_EQ(nominated_hashes(retry.proposed_block().proposal),
            SignedTransactionHashBatch{sha256(txs[2])});
  rpc.schedulercoord_discard_block(id)();
  const auto stale = server.auth_server().verify_snapshot_transactions(
      base.value.proposal_header.block_height, base.id, id,
      std::span(&txs[2], 1))();
  EXPECT_EQ(stale, AuthErrorCodeBatch{AuthErrorCode::kAuthInternal});
}

TEST(Mempool, ExpiredOnChildSkipsPendingAuthUntilCommitMakesExpiryFinal)
{
  using enum SchedulerProposalOutcome;
  using enum SchedulerTransactionStatus;
  MempoolTestInfra server;
  auto client = server.mempool_coord_client();
  const auto base = client.schedcoord_get_tip()().db_tip();
  const auto expiry = base.value.proposal_header.block_height + 1;
  const auto txs = threshold_change_txs(server, expiry);
  client.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  const auto root = client.schedulercoord_propose_block(base.id, {})();
  ASSERT_EQ(root.outcome(), SchedulerProposalOK);
  const auto &parent = root.proposed_block();
  ASSERT_EQ(nominated_hashes(parent.proposal),
            SignedTransactionHashBatch{sha256(txs[0])});

  // The signing would meet the raised threshold, but is too late on this path.
  client.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[2]})())();
  const auto child = client.schedulercoord_propose_block(parent.block_id, {})();
  ASSERT_EQ(child.outcome(), SchedulerProposalOK);
  EXPECT_TRUE(nominated_hashes(child.proposed_block().proposal).empty());
  EXPECT_EQ(server.auth_checks().speculative.load(), 0UL);
  const TransactionHashBatch hashes{sha256(txs[2].tx)};
  const auto pending = client.schedcoord_lookup_transaction_outcomes(hashes)();
  ASSERT_EQ(pending.size(), 1UL);
  EXPECT_EQ(pending.front().status, SchedulerTransactionPending);

  client.schedulercoord_discard_block(child.proposed_block().block_id)();
  ASSERT_EQ(commit_block(server, base, parent),
            SchedulerCommitOutcome::SchedulerCommitOK);
  const auto next = client.schedulercoord_propose_block(parent.block_id, {})();
  ASSERT_EQ(next.outcome(), SchedulerProposalOK);
  EXPECT_TRUE(nominated_hashes(next.proposed_block().proposal).empty());
  const auto dropped = client.schedcoord_lookup_transaction_outcomes(hashes)();
  ASSERT_EQ(dropped.size(), 1UL);
  EXPECT_EQ(dropped.front().status, SchedulerTransactionDropped);
  EXPECT_EQ(
      dropped.front().error_source,
      SchedulerTransactionErrorSource::SchedulerTransactionErrorScheduler);
  EXPECT_EQ(dropped.front().error_code,
            static_cast<int32_t>(SchedulerErrorCode::SchedulerErrorExpired));
  EXPECT_EQ(server.mempool_coord_rpc().scheduler()->tx_cache_size(), 0UL);
}

TEST(Mempool, SpeculativeAuthWaitsOnlyForAffectedAccounts)
{
  MempoolTestInfra server;
  auto &rpc = server.mempool_coord_rpc();
  const auto txs = threshold_change_txs(server);
  const auto base = rpc.schedcoord_get_tip()().db_tip();
  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

  // Withhold the new signing threshold through two successful closes.
  auto &paused = server.pause_snapshot_delivery();
  paused.store(true);
  auto ready = std::async(std::launch::async, [&] {
    auto root = propose_block(server, base);
    if (root.outcome() != SchedulerProposalOutcome::SchedulerProposalOK)
      return root;
    fib_client_t other(MempoolTestInfra::kAccountAddresses[1]);
    rpc.schedulercoord_submit_unvetted(
        t_to_parallel_batch(generate_unsigned_txs(other, 1))())();
    return rpc.schedulercoord_propose_block(root.proposed_block().block_id,
                                            {})();
  });
  auto resume = [&] {
    paused.store(false);
    paused.broadcast(&default_threadpool());
  };
  x23::Defer release(resume);
  ASSERT_EQ(ready.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  const auto child = ready.get();
  ASSERT_EQ(child.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_EQ(nominated_hashes(child.proposed_block().proposal).size(), 1UL);
  EXPECT_EQ(server.auth_checks().speculative.load(), 0UL);

  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[1], txs[2]})())();
  auto pending = std::async(std::launch::async, [&] {
    return rpc.schedulercoord_propose_block(child.proposed_block().block_id,
                                            {})();
  });
  EXPECT_TRUE(server.auth_checks().snapshot_requests.try_acquire_for(
      std::chrono::seconds(3)));
  EXPECT_EQ(pending.wait_for(std::chrono::milliseconds(50)),
            std::future_status::timeout);
  resume();
  release.release();
  const auto result = pending.get();
  ASSERT_EQ(result.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_EQ(nominated_hashes(result.proposed_block().proposal),
            SignedTransactionHashBatch{sha256(txs[2])});
  EXPECT_EQ(server.auth_checks().speculative.load(), 2UL);
  EXPECT_EQ(server.db_context().get_tip().id, base.id);
}

TEST(Mempool, SpeculativeAuthUsesClosedParentAndRollsBack)
{
  MempoolTestInfra server;
  auto &rpc = server.mempool_coord_rpc();
  auto txs = threshold_change_txs(server);
  const auto base = rpc.schedcoord_get_tip()().db_tip();
  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  auto root = propose_block(server, base);
  ASSERT_EQ(root.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  ASSERT_EQ(nominated_hashes(root.proposed_block().proposal).size(), 1UL);
  fib_client_t other(MempoolTestInfra::kAccountAddresses[1]);
  const auto unrelated = generate_unsigned_txs(other, 1);
  rpc.schedulercoord_submit_unvetted(t_to_parallel_batch(
      SignedTransactionBatch{txs[1], txs[2], unrelated[0]})())();
  ASSERT_EQ(rpc.scheduler()->size(), 3UL);
  const auto root_id = root.proposed_block().block_id;
  auto child = rpc.schedulercoord_propose_block(root_id, {})();
  ASSERT_EQ(child.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  const auto included = nominated_hashes(child.proposed_block().proposal);
  ASSERT_EQ(included.size(), 2UL);
  EXPECT_TRUE(std::ranges::contains(included, sha256(txs[2])));
  EXPECT_TRUE(std::ranges::contains(included, sha256(unrelated[0])));
  EXPECT_EQ(server.auth_checks().speculative.load(), 2UL);
  auto grandchild =
      rpc.schedulercoord_propose_block(child.proposed_block().block_id, {})();
  ASSERT_EQ(grandchild.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_TRUE(nominated_hashes(grandchild.proposed_block().proposal).empty());
  EXPECT_EQ(server.auth_checks().speculative.load(), 3UL);
  ASSERT_EQ(server
                .read_address_auth_data(MempoolTestInfra::kAccountAddresses[0])
                ->required_weight,
            1U);
  EXPECT_EQ(rpc.scheduler()->size(), 1UL);
  rpc.schedulercoord_discard_block(root_id)();
  EXPECT_EQ(rpc.scheduler()->size(), 4UL);
  auto retry = propose_block(server, base);
  ASSERT_EQ(retry.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_EQ(nominated_hashes(retry.proposed_block().proposal).size(), 4UL);
}

TEST(Mempool, SpeculativeAuthRetainsRepeatedWritesAcrossDiscardAndCommit)
{
  MempoolTestInfra server;
  auto &rpc = server.mempool_coord_rpc();
  const auto txs = threshold_change_txs(server);
  const auto base = rpc.schedcoord_get_tip()().db_tip();
  auto submit = [&](size_t i) {
    rpc.schedulercoord_submit_unvetted(
        t_to_parallel_batch(SignedTransactionBatch{txs[i]})())();
  };

  // Close two blocks that first raise and then lower the same threshold.
  submit(0);
  auto root = propose_block(server, base);
  ASSERT_EQ(root.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  const BlockID id = root.proposed_block().block_id;
  submit(3);
  auto child = rpc.schedulercoord_propose_block(id, {})();
  ASSERT_EQ(child.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  ASSERT_EQ(nominated_hashes(child.proposed_block().proposal),
            SignedTransactionHashBatch{sha256(txs[3])});
  submit(1);
  auto tail =
      rpc.schedulercoord_propose_block(child.proposed_block().block_id, {})();
  ASSERT_EQ(tail.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_EQ(nominated_hashes(tail.proposed_block().proposal),
            SignedTransactionHashBatch{sha256(txs[1])});

  // Discarding the second write leaves the first in force. The weak
  // signing must wait until the new child closes again.
  rpc.schedulercoord_discard_block(child.proposed_block().block_id)();
  auto retry = rpc.schedulercoord_propose_block(id, {})();
  ASSERT_EQ(retry.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  ASSERT_EQ(nominated_hashes(retry.proposed_block().proposal),
            SignedTransactionHashBatch{sha256(txs[3])});

  // Promoting the first write leaves the second speculative.
  ASSERT_EQ(commit_block(server, base, root.proposed_block()),
            SchedulerCommitOutcome::SchedulerCommitOK);
  rpc.wait_for_block_commit(
      root.proposed_block().proposal.header.block_height)();
  ASSERT_EQ(rpc.scheduler()->size(), 0UL);
  const auto before = server.auth_checks().speculative.load();
  submit(2);
  auto next =
      rpc.schedulercoord_propose_block(retry.proposed_block().block_id, {})();
  ASSERT_EQ(next.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_EQ(nominated_hashes(next.proposed_block().proposal),
            SignedTransactionHashBatch{sha256(txs[2])});
  EXPECT_EQ(server.auth_checks().speculative.load() - before, 1UL);
}

TEST(Mempool, CommittedChangeRechecksQueuedSigningsOnlyOnce)
{
  MempoolTestInfra server;
  auto &rpc = server.mempool_coord_rpc();
  const auto txs = threshold_change_txs(server);
  const auto base = rpc.schedcoord_get_tip()().db_tip();
  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  auto root = propose_block(server, base);
  ASSERT_EQ(root.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[1], txs[2]})())();
  ASSERT_EQ(rpc.scheduler()->size(), 2UL);
  const auto before = server.auth_checks().committed.load();
  ASSERT_EQ(commit_block(server, base, root.proposed_block()),
            SchedulerCommitOutcome::SchedulerCommitOK);
  rpc.wait_for_block_commit(
      root.proposed_block().proposal.header.block_height)();
  ASSERT_EQ(rpc.scheduler()->size(), 1UL);
  const auto id = root.proposed_block().block_id;
  auto child = rpc.schedulercoord_propose_block(id, {})();
  ASSERT_EQ(child.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_EQ(nominated_hashes(child.proposed_block().proposal),
            SignedTransactionHashBatch{sha256(txs[2])});
  EXPECT_EQ(validate_block(rpc, id, child.proposed_block().proposal).outcome(),
            SchedulerValidationOutcome::SchedulerValidationOK);
  EXPECT_EQ(server.auth_checks().committed.load() - before, 2UL);
  EXPECT_EQ(server.auth_checks().speculative.load(), 0UL);
}

TEST(Mempool, CommittedChangeInvalidatesReservedSignedVariants)
{
  MempoolTestInfra server;
  auto &rpc = server.mempool_coord_rpc();
  const auto txs = threshold_change_txs(server);
  const auto base = rpc.schedcoord_get_tip()().db_tip();
  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();
  auto root = propose_block(server, base);
  ASSERT_EQ(root.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  const auto id = root.proposed_block().block_id;
  rpc.schedulercoord_submit_unvetted(
      t_to_parallel_batch(SignedTransactionBatch{txs[2]})())();
  auto child = rpc.schedulercoord_propose_block(id, {})();
  ASSERT_EQ(child.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  ASSERT_EQ(nominated_hashes(child.proposed_block().proposal),
            SignedTransactionHashBatch{sha256(txs[2])});

  // A different signing of the reserved body passes committed admission
  // while the threshold is one. The runqueue callback cannot see it.
  auto weak = txs[2];
  weak.signatures.pop_back();
  rpc.schedulercoord_submit_vetted(ValidatorID{},
                                   t_to_parallel_batch(
                                       SignedTransactionBatch{weak})())();
  ASSERT_NE(rpc.scheduler()->find_signed_tx(sha256(weak)), nullptr);
  ASSERT_EQ(rpc.scheduler()->size(), 0UL);
  ASSERT_EQ(commit_block(server, base, root.proposed_block()),
            SchedulerCommitOutcome::SchedulerCommitOK);
  rpc.wait_for_block_commit(
      root.proposed_block().proposal.header.block_height)();
  const auto before = server.auth_checks().committed.load();

  auto proposal = child.proposed_block().proposal;
  proposal.transactions.signed_hash =
      t_to_parallel_batch(SignedTransactionHashBatch{sha256(weak)})();
  auto validation = validate_block(rpc, id, proposal);
  ASSERT_EQ(validation.outcome(),
            SchedulerValidationOutcome::SchedulerValidationMissingTxs);
  EXPECT_EQ(validation.missing_signed_tx_hashes(),
            SignedTransactionHashBatch{sha256(weak)});

  rpc.schedulercoord_discard_block(child.proposed_block().block_id)();
  auto retry = rpc.schedulercoord_propose_block(id, {})();
  ASSERT_EQ(retry.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_TRUE(nominated_hashes(retry.proposed_block().proposal).empty());
  EXPECT_EQ(server.auth_checks().committed.load() - before, 2UL);
  EXPECT_EQ(rpc.scheduler()->size(), 0UL);
  EXPECT_EQ(rpc.scheduler()->find_signed_tx(sha256(weak)), nullptr);
}

// #3844: proposer and validator may hold different-sized wrappers for one hash.
// The proposal names the proposer's wrapper by [SignedTransactionHash], so a
// validator holding the other one fetches it before validating.
TEST(Mempool, SignatureVariantsOfOneHashValidateIdentically)
{
  const SignatureVariants variants =
      make_signature_variants(kMaxBytesTransaction);
  ASSERT_EQ(x23::xdr_size(variants.thin.tx), kMaxBytesTransaction);
  ASSERT_LT(x23::xdr_size(variants.thin), kMaxBytesSignedTransaction);
  ASSERT_LE(x23::xdr_size(variants.fat), kMaxBytesSignedTransaction);
  ASSERT_NE(sha256(variants.thin), sha256(variants.fat));

  Proposal proposal;
  {
    MempoolTestInfra proposer;
    proposer.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                                   variants.auth_data);
    std::shared_ptr<Scheduler> scheduler =
        proposer.mempool_coord_rpc().scheduler();

    EXPECT_EQ(submit_through_gateway(proposer, variants.thin),
              SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
    submit_through_gateway(proposer, variants.fat);
    ASSERT_EQ(scheduler->size(), 1UL);
    const std::shared_ptr<const SignedTransaction> retained =
        scheduler->find_tx(variants.tx_hash);
    ASSERT_NE(retained, nullptr);
    EXPECT_EQ(x23::xdr_size(*retained), x23::xdr_size(variants.thin));

    const SchedulerGetTipResult tip =
        proposer.mempool_coord_rpc().schedcoord_get_tip()();
    ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
    const SchedulerProposalResult proposed =
        propose_block(proposer, tip.db_tip());
    ASSERT_EQ(proposed.outcome(),
              SchedulerProposalOutcome::SchedulerProposalOK);
    proposal = proposed.proposed_block().proposal;
    const SignedTransactionHashBatch nominated = nominated_hashes(proposal);
    ASSERT_EQ(nominated.size(), 1UL);
    EXPECT_EQ(nominated[0], sha256(variants.thin));
  }

  {
    MempoolTestInfra validator;
    validator.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                                    variants.auth_data);
    std::shared_ptr<Scheduler> scheduler =
        validator.mempool_coord_rpc().scheduler();

    // The fat wrapper arrives first and is what this node retains.
    EXPECT_EQ(submit_through_gateway(validator, variants.fat),
              SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
    submit_through_gateway(validator, variants.thin);
    ASSERT_EQ(scheduler->size(), 1UL);
    const std::shared_ptr<const SignedTransaction> retained =
        scheduler->find_tx(variants.tx_hash);
    ASSERT_NE(retained, nullptr);
    EXPECT_EQ(x23::xdr_size(*retained), x23::xdr_size(variants.fat));

    const SchedulerGetTipResult tip =
        validator.mempool_coord_rpc().schedcoord_get_tip()();
    ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);

    // The proposal names the thin wrapper, which this node does not hold, so
    // validation asks for it rather than executing the fat one.
    const SchedulerValidationResult missing =
        validate_block(validator.mempool_coord_rpc(), tip.db_tip().id,
                       proposal);
    ASSERT_EQ(missing.outcome(),
              SchedulerValidationOutcome::SchedulerValidationMissingTxs);
    ASSERT_EQ(missing.missing_signed_tx_hashes().size(), 1UL);
    EXPECT_EQ(missing.missing_signed_tx_hashes()[0], sha256(variants.thin));

    // The coordinator supplies the proposer's wrapper, which replaces the one
    // this node held.
    validator.mempool_coord_rpc().schedulercoord_submit_vetted(
        ValidatorID{},
        t_to_parallel_batch(SignedTransactionBatch{variants.thin})())();
    ASSERT_EQ(scheduler->size(), 1UL);
    const std::shared_ptr<const SignedTransaction> replaced =
        scheduler->find_tx(variants.tx_hash);
    ASSERT_NE(replaced, nullptr);
    EXPECT_EQ(*replaced, variants.thin);

    const SchedulerValidationResult validated =
        validate_block(validator.mempool_coord_rpc(), tip.db_tip().id,
                       proposal);
    EXPECT_EQ(validated.outcome(),
              SchedulerValidationOutcome::SchedulerValidationOK);
  }
}

// This test submits multiple signed txs that each have the same underlying
// base tx. The test only submits one of the signed txs initially and then
// attempts to validate a block that has several of the signed txs. The test
// checks that first the mempool returns a missing tx error, and then after the
// test provides the missing txs, the test checks that the block is rejected
// altogether by the mempool.
TEST(Mempool, ProposalNamingSigningsOfOneBodyResolvesToInvalid)
{
  const SignatureVariants variants =
      make_signature_variants(kMaxBytesTransaction);
  // A third signing: all but the last of the fat wrapper's signatures.
  SignedTransaction mid = variants.fat;
  mid.signatures.pop_back();
  ASSERT_NE(sha256(mid), sha256(variants.thin));
  ASSERT_NE(sha256(mid), sha256(variants.fat));

  for (const SignedTransactionBatch &missing_signings :
       {SignedTransactionBatch{mid},
        SignedTransactionBatch{variants.thin, mid}}) {
    SCOPED_TRACE(missing_signings.size());
    MempoolTestInfra validator;
    validator.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                                    variants.auth_data);
    // The validator holds the fat wrapper, which the proposal names last.
    EXPECT_EQ(submit_through_gateway(validator, variants.fat),
              SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);

    const SchedulerGetTipResult tip =
        validator.mempool_coord_rpc().schedcoord_get_tip()();
    ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);

    SignedTransactionHashBatch named;
    x23::XdrVec<NondeterministicProposalData> nondeterministic_data;
    for (const SignedTransaction &signing : missing_signings) {
      named.push_back(sha256(signing));
      nondeterministic_data.push_back(NondeterministicProposalData{});
    }
    const SignedTransactionHashBatch expected_missing_hashes = named;
    named.push_back(sha256(variants.fat));
    nondeterministic_data.push_back(NondeterministicProposalData{});
    const Proposal proposal{
        .header = {.ext = {},
                   .network_hash = MempoolTestInfra::kNetworkHash,
                   .block_height =
                       tip.db_tip().value.proposal_header.block_height + 1},
        .transactions = {.ext = {},
                         .signed_hash = t_to_parallel_batch(named)(),
                         .nondeterministic_data =
                             t_to_parallel_batch(nondeterministic_data)()}};

    // First validation asks for the signings other than the cached fat one.
    const SchedulerValidationResult missing =
        validate_block(validator.mempool_coord_rpc(), tip.db_tip().id,
                       proposal);
    ASSERT_EQ(missing.outcome(),
              SchedulerValidationOutcome::SchedulerValidationMissingTxs);
    ASSERT_EQ(missing.missing_signed_tx_hashes(), expected_missing_hashes);

    // Supply the missing signings in one batch.
    validator.mempool_coord_rpc().schedulercoord_submit_vetted(
        ValidatorID{}, t_to_parallel_batch(missing_signings)())();
    ASSERT_EQ(validator.mempool_coord_rpc().scheduler()->size(), 1UL);

    // With every signing available, validation rejects the repeated body.
    const SchedulerValidationResult validated =
        validate_block(validator.mempool_coord_rpc(), tip.db_tip().id,
                       proposal);
    EXPECT_EQ(validated.outcome(),
              SchedulerValidationOutcome::SchedulerValidationInvalid);
  }
}

// The coordinator's lookup serves repair, so it resolves only the exact
// encoding asked for. The gateway's lookup is by [TransactionHash] and returns
// whichever signing of the body is cached.
TEST(Mempool, CoordinatorLookupIsBySignedEncodingAndGatewayLookupByBody)
{
  const SignatureVariants variants =
      make_signature_variants(kMaxBytesTransaction);
  ASSERT_NE(sha256(variants.thin), sha256(variants.fat));

  MempoolTestInfra server;
  server.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                               variants.auth_data);
  EXPECT_EQ(submit_through_gateway(server, variants.thin),
            SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);

  auto by_signed_hash =
      server.mempool_coord_rpc().schedcoord_lookup_transactions(
          {sha256(variants.thin), sha256(variants.fat)});
  ASSERT_EQ(by_signed_hash.size(), 2UL);
  ASSERT_TRUE(by_signed_hash[0]);
  EXPECT_EQ(*by_signed_hash[0], variants.thin);
  EXPECT_FALSE(by_signed_hash[1]);

  MempoolGatewayRpc gateway(&server.mempool_coord_rpc());
  auto by_body = gateway.schedgateway_lookup_tx({variants.tx_hash});
  ASSERT_EQ(by_body.size(), 1UL);
  ASSERT_TRUE(by_body[0]);
  EXPECT_EQ(*by_body[0], variants.thin);
}

// An authenticated wrapper whose body is over kMaxBytesTransaction is dropped
// from the proposal by the executor.
TEST(Mempool, OverCapBodyIsDroppedFromProposal)
{
  const SignatureVariants variants =
      make_signature_variants(kMaxBytesTransaction + 4);
  ASSERT_GT(x23::xdr_size(variants.thin.tx), kMaxBytesTransaction);
  ASSERT_LT(x23::xdr_size(variants.thin), kMaxBytesSignedTransaction);

  MempoolTestInfra server;
  server.set_address_auth_data(MempoolTestInfra::kAccountAddresses[0],
                               variants.auth_data);
  EXPECT_EQ(submit_through_gateway(server, variants.thin),
            SchedGatewaySubmitOutcome::SchedGatewaySubmitAdmitted);
  ASSERT_EQ(server.mempool_coord_rpc().scheduler()->size(), 1UL);

  const SchedulerGetTipResult tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  const SchedulerProposalResult proposed = propose_block(server, tip.db_tip());
  ASSERT_EQ(proposed.outcome(), SchedulerProposalOutcome::SchedulerProposalOK);
  EXPECT_TRUE(nominated_hashes(proposed.proposed_block().proposal).empty());
}

} // namespace hogd

int
main(int argc, char *argv[])
{
  auto ret = hogd::hogd_init(argc, argv, false);
  if (ret != 0)
    return ret;
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

// A nomination that repeats a transaction hash decodes cleanly and keeps the
// hash and nondeterministic-data counts equal, so it reaches txset hashing.
// Building the txset is a set insertion, and the repeat is the one input that
// fails it -- which used to abort the validator instead of voting the block
// down. See https://github.com/thruputchain/hogd/issues/2661.
TEST(Mempool, TxsetHashRejectsDuplicateHashes)
{
  TransactionHashBatch tx_hashes{sha256(uint64_t{1}), sha256(uint64_t{1})};

  EXPECT_FALSE(
      MempoolCoordinatorRpc::try_get_txset_hash(tx_hashes).has_value());
}

TEST(Mempool, TxsetHashAcceptsDistinctHashes)
{
  TransactionHashBatch tx_hashes{sha256(uint64_t{1}), sha256(uint64_t{2})};

  std::optional<SHA256Hash> txset_hash =
      MempoolCoordinatorRpc::try_get_txset_hash(tx_hashes);
  ASSERT_TRUE(txset_hash.has_value());
  EXPECT_EQ(txset_hash, MempoolCoordinatorRpc::get_txset_hash(tx_hashes));
}

TEST(Mempool, ValidateDuplicateProposalHashesIsRejected)
{
  fib_client_t fib_client(MempoolTestInfra::kAccountAddresses[0]);
  const SignedTransactionBatch txs = generate_unsigned_txs(fib_client, kNumTxs);

  MempoolTestInfra server;

  ValidatorID validator_id{};
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

  SchedulerGetTipResult get_tip =
      server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  DbTip db_tip = get_tip.db_tip();
  SchedulerProposalResult res_nominate = propose_block(server, db_tip);
  ASSERT_EQ(res_nominate.outcome(),
            SchedulerProposalOutcome::SchedulerProposalOK);

  // We reuse the proposed [Proposal] so the nomination names a transaction
  // this node actually holds -- a nomination of unknown hashes is rejected as
  // [SchedulerValidationMissingTxs] before the txset hash is ever compared.
  Proposal proposal = res_nominate.proposed_block().proposal;
  SignedTransactionHashBatch signed_tx_hashes;
  ASSERT_TRUE(parallel_batch_to_t(proposal.transactions.signed_hash,
                                  signed_tx_hashes, kNoBatchSizeLimit)());
  ASSERT_EQ(signed_tx_hashes.size(), 1UL);
  x23::XdrVec<NondeterministicProposalData> tx_nominations;
  ASSERT_TRUE(parallel_batch_to_t(proposal.transactions.nondeterministic_data,
                                  tx_nominations, kNoBatchSizeLimit)());
  ASSERT_EQ(tx_nominations.size(), 1UL);

  // Repeating the sole transaction keeps both batches decodable and keeps
  // their element counts equal, which is every structural property validation
  // checks before it builds the txset.
  proposal.transactions.signed_hash =
      repeated_parallel_batch(signed_tx_hashes, 2);
  proposal.transactions.nondeterministic_data =
      repeated_parallel_batch(tx_nominations, 2);

  get_tip = server.mempool_coord_rpc().schedcoord_get_tip()();
  ASSERT_EQ(get_tip.outcome(), SchedulerGetTipOutcome::SchedulerGetTipOK);
  db_tip = get_tip.db_tip();
  server.mempool_coord_rpc().schedulercoord_submit_vetted(
      validator_id, t_to_parallel_batch(SignedTransactionBatch{txs[0]})())();

  SchedulerValidationResult res_validate =
      validate_block(server.mempool_coord_rpc(), db_tip.id, proposal);
  EXPECT_EQ(res_validate.outcome(),
            SchedulerValidationOutcome::SchedulerValidationInvalid);
}
