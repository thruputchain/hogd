#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "consensus.hh"
#include "header.hh"
#include "hogd/base/test.h"
#include "hogd/base/test_support/parallel_batch.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_mempool/test/infra.h"
#include "hogd/hog_mempool/test/scheduler_checks.h"
#include "hogd/hog_mempool/test/txs.h"
#include "proposal_hash.h"
#include "rpc_types.hh"
#include "sched_coord.hh"
#include "transaction.hh"
#include "validator.hh"

namespace hogd {
namespace {

using enum SchedulerProposalOutcome;
using enum SchedulerValidationOutcome;
using enum SchedulerCommitOutcome;
using enum SchedulerTransactionStatus;

class Pipeline : public testing::Test {
protected:
  struct Block {
    SignedTransactionBatch txs;
    SchedulerValidationInput input;
    ConsensusValue value;
  };

  // Record a serial producer, then shut it down. The next stack sees only
  // the transactions and wire inputs, never the producer's local block IDs.
  void record(size_t count)
  {
    MempoolTestInfra producer;
    auto client = producer.mempool_coord_client();
    auto tip = client.schedcoord_get_tip()().db_tip();
    genesis_ = tip.value;
    fib_client_t fib(MempoolTestInfra::kAccountAddresses[0]);
    auto txs = generate_unsigned_txs(fib, count);
    for (size_t i = 0; i < count; ++i) {
      SCOPED_TRACE(i);
      // Recovery reconciles the fixture's inflated scheduling credit to the
      // actual balance. Keep the entire window affordable under either view.
      txs[i].tx.invocation.gas_limit = 50'000'000;
      auto &block = chain_.emplace_back();
      block.txs.push_back(txs[i]);
      client.schedulercoord_submit_unvetted(t_to_parallel_batch(block.txs)())();
      ProposalContext context{.block_timepoint = 100 + i};
      context.proposer[0] = static_cast<uint8_t>(i + 1);
      const auto result =
          client.schedulercoord_propose_block(tip.id, context)();
      ASSERT_EQ(result.outcome(), SchedulerProposalOK);
      const auto &proposed = result.proposed_block();
      const auto &proposal = proposed.proposal;
      SignedTransactionHashBatch hashes;
      ASSERT_TRUE(parallel_batch_to_t(proposal.transactions.signed_hash, hashes,
                                      kNoBatchSizeLimit)());
      ASSERT_EQ(hashes, SignedTransactionHashBatch{sha256(txs[i])});
      block.input = {.network_hash = proposal.header.network_hash,
                     .block_height = proposal.header.block_height,
                     .context = context,
                     .transactions = proposal.transactions};
      block.value = {.prev_hash = sha256(tip.value),
                     .proposal_header = proposal.header,
                     .proposal_txs_hash = proposal_txs_compatibility_hash(
                         proposal.transactions)};
      ASSERT_EQ(client.schedulercoord_commit_block(proposed.block_id,
                                                   block.value)(),
                SchedulerCommitOK);
      tip = client.schedcoord_get_tip()().db_tip();
      ASSERT_EQ(tip.value, block.value);
    }
  }

  ConsensusValue genesis_;
  std::vector<Block> chain_;
};

using Window = std::pair<std::string, size_t>;
class PipelineReplay : public Pipeline,
                       public testing::WithParamInterface<Window> {};

TEST_P(PipelineReplay, MatchesSerialProducerWhileAdvancingTip)
{
  const auto &[roles, depth] = GetParam();
  ASSERT_NO_FATAL_FAILURE(record(12));
  MempoolTestInfra server;
  auto client = server.mempool_coord_client();
  auto tip = client.schedcoord_get_tip()().db_tip();
  ASSERT_EQ(tip.value, genesis_);
  const auto initial = server.auth_checks().committed.load();
  std::vector<BlockID> ids{tip.id};
  for (size_t step = 0; step < chain_.size() + depth; ++step) {
    SCOPED_TRACE(step);
    if (step < chain_.size()) {
      const auto &block = chain_[step];
      client.schedulercoord_submit_unvetted(t_to_parallel_batch(block.txs)())();
      SignedTransactionBatch returned;
      if (roles[step % roles.size()] == 'P') {
        const auto result =
            client.schedulercoord_propose_block(ids.back(),
                                                block.input.context)();
        ASSERT_EQ(result.outcome(), SchedulerProposalOK);
        const auto &local = result.proposed_block();
        ASSERT_EQ(local.proposal.header, block.value.proposal_header);
        ASSERT_EQ(local.proposal.transactions, block.input.transactions);
        ASSERT_TRUE(
            parallel_batch_to_t(local.txs, returned, kNoBatchSizeLimit)());
        ids.push_back(local.block_id);
      }
      else {
        const auto result =
            client.schedulercoord_validate_block(ids.back(), block.input)();
        ASSERT_EQ(result.outcome(), SchedulerValidationOK);
        ASSERT_EQ(result.block().header, block.value.proposal_header);
        ASSERT_TRUE(parallel_batch_to_t(result.block().signed_transactions,
                                        returned, kNoBatchSizeLimit)());
        ids.push_back(result.block().block_id);
      }
      ASSERT_EQ(returned, block.txs);
      EXPECT_EQ(client.schedcoord_get_tip()().db_tip(), tip);
      EXPECT_EQ(server.db_context().get_tip().id, tip.id);
      EXPECT_FALSE(server.event_aggregator().get_committed_consensus_value(
          ids.back())());
      const auto pending = client.schedcoord_lookup_transaction_outcomes(
          TransactionHashBatch{sha256(block.txs.front().tx)})();
      ASSERT_EQ(pending.size(), 1UL);
      EXPECT_EQ(pending.front().status, SchedulerTransactionPending);
    }

    if (step < depth)
      continue;
    const auto &front = chain_[step - depth];
    const auto id = ids[step - depth + 1];
    ASSERT_EQ(client.schedulercoord_commit_block(id, front.value)(),
              SchedulerCommitOK);
    tip = client.schedcoord_get_tip()().db_tip();
    ASSERT_EQ(tip.id, id);
    ASSERT_EQ(tip.value, front.value);
    EXPECT_EQ(server.db_context().get_tip().value, front.value);
    EXPECT_EQ(server.event_aggregator().get_committed_consensus_value(id)(),
              front.value);
    const auto outcomes = client.schedcoord_lookup_transaction_outcomes(
        TransactionHashBatch{sha256(front.txs.front().tx)})();
    ASSERT_EQ(outcomes.size(), 1UL);
    EXPECT_EQ(outcomes.front().status, SchedulerTransactionSucceeded);
    EXPECT_EQ(outcomes.front().height, front.input.block_height);
  }
  EXPECT_EQ(server.auth_checks().committed.load() - initial, chain_.size());
  EXPECT_EQ(server.auth_checks().speculative.load(), 0UL);
}

INSTANTIATE_TEST_SUITE_P(Roles, PipelineReplay,
                         testing::Values(Window{"PV", 1}, Window{"P", 2},
                                         Window{"VPPVVP", 4}, Window{"V", 8},
                                         Window{"PVVPPV", 8}),
                         [](const testing::TestParamInfo<Window> &info) {
                           return info.param.first + "Depth" +
                                  std::to_string(info.param.second);
                         });

TEST_F(Pipeline, CommitPrunesOnlyTheLosingSubtrees)
{
  ASSERT_NO_FATAL_FAILURE(record(4));
  MempoolTestInfra server;
  auto client = server.mempool_coord_client();
  const auto tip = client.schedcoord_get_tip()().db_tip();
  auto &scheduler = *server.mempool_coord_rpc().scheduler();
  for (const auto &block : chain_) {
    client.schedulercoord_submit_unvetted(t_to_parallel_batch(block.txs)())();
  }

  // All copies agree on the consensus value. Only the local IDs distinguish
  // three roots, two children per root and a grandchild per child.
  struct Fork {
    BlockID root;
    std::array<BlockID, 2> children;
    std::array<BlockID, 2> leaves;
  };
  std::array<Fork, 3> forks{};
  for (auto &fork : forks) {
    const auto root =
        client.schedulercoord_validate_block(tip.id, chain_[0].input)();
    ASSERT_EQ(root.outcome(), SchedulerValidationOK);
    fork.root = root.block().block_id;
    for (size_t i = 0; i < fork.children.size(); ++i) {
      const auto child =
          client.schedulercoord_validate_block(fork.root, chain_[1].input)();
      ASSERT_EQ(child.outcome(), SchedulerValidationOK);
      fork.children[i] = child.block().block_id;
      const auto leaf = client.schedulercoord_validate_block(fork.children[i],
                                                             chain_[2].input)();
      ASSERT_EQ(leaf.outcome(), SchedulerValidationOK);
      fork.leaves[i] = leaf.block().block_id;
    }
  }

  const auto &context = chain_[3].input.context;
  const auto old =
      client.schedulercoord_propose_block(forks[0].leaves[1], context)();
  ASSERT_EQ(old.outcome(), SchedulerProposalOK);
  ASSERT_EQ(old.proposed_block().proposal.header,
            chain_[3].value.proposal_header);
  ASSERT_EQ(scheduler.size(), 0);
  const auto &winner = forks[1];
  auto wrong = chain_[0].value;
  wrong.proposal_txs_hash[0] ^= 1;
  EXPECT_EQ(client.schedulercoord_commit_block(winner.root, wrong)(),
            SchedulerCommitInvalidConsensusValue);
  EXPECT_EQ(client.schedulercoord_propose_block(forks[0].leaves[1], context)(),
            old);
  EXPECT_EQ(client.schedcoord_get_tip()().db_tip(), tip);
  ASSERT_EQ(client.schedulercoord_commit_block(winner.root, chain_[0].value)(),
            SchedulerCommitOK);
  EXPECT_EQ(scheduler.size(), 3);
  EXPECT_TRUE(cache_matches_runqueue(scheduler, 0));
  auto &db = server.db_context();
  EXPECT_TRUE(db.is_snapshot_read_stale(old.proposed_block().block_id));
  for (const auto &fork : forks) {
    const bool lost = fork.root != winner.root;
    for (const auto child : fork.children)
      EXPECT_EQ(db.is_snapshot_read_stale(child), lost);
    for (const auto leaf : fork.leaves)
      EXPECT_EQ(db.is_snapshot_read_stale(leaf), lost);
  }

  // Switch paths again after extending a surviving grandchild.
  const auto replacement =
      client.schedulercoord_propose_block(winner.leaves[0], context)();
  ASSERT_EQ(replacement.outcome(), SchedulerProposalOK);
  EXPECT_EQ(replacement.proposed_block().proposal,
            old.proposed_block().proposal);
  ASSERT_EQ(client.schedulercoord_commit_block(winner.children[1],
                                               chain_[1].value)(),
            SchedulerCommitOK);
  EXPECT_TRUE(db.is_snapshot_read_stale(replacement.proposed_block().block_id));
  EXPECT_FALSE(db.is_snapshot_read_stale(winner.leaves[1]));
  EXPECT_EQ(scheduler.size(), 2);

  const auto final =
      client.schedulercoord_propose_block(winner.leaves[1], context)();
  ASSERT_EQ(final.outcome(), SchedulerProposalOK);
  ASSERT_EQ(client.schedulercoord_commit_block(winner.leaves[1],
                                               chain_[2].value)(),
            SchedulerCommitOK);
  EXPECT_EQ(client.schedulercoord_commit_block(old.proposed_block().block_id,
                                               chain_[3].value)(),
            SchedulerCommitBlockNotFound);
  ASSERT_EQ(client.schedulercoord_commit_block(final.proposed_block().block_id,
                                               chain_[3].value)(),
            SchedulerCommitOK);
  EXPECT_EQ(scheduler.tx_cache_size(), 0UL);
  EXPECT_EQ(client.schedcoord_get_tip()().db_tip().value, chain_.back().value);
}

TEST_F(Pipeline, ValidationUsesReplayHistoryOfTheNamedParent)
{
  ASSERT_NO_FATAL_FAILURE(record(2));
  MempoolTestInfra server;
  auto client = server.mempool_coord_client();
  const auto base = client.schedcoord_get_tip()().db_tip();
  client.schedulercoord_submit_unvetted(t_to_parallel_batch(chain_[0].txs)())();
  const auto full =
      client.schedulercoord_validate_block(base.id, chain_[0].input)();
  ASSERT_EQ(full.outcome(), SchedulerValidationOK);
  auto empty_input = chain_[0].input;
  empty_input.transactions = {};
  const auto empty =
      client.schedulercoord_validate_block(base.id, empty_input)();
  ASSERT_EQ(empty.outcome(), SchedulerValidationOK);
  const auto parent = full.block().block_id;
  const auto sibling = empty.block().block_id;
  ASSERT_NE(full.block().header.storage_hash,
            empty.block().header.storage_hash);

  // The same signed bytes are already consumed on just one fork.
  auto replay = chain_[1].input;
  replay.transactions = chain_[0].input.transactions;
  EXPECT_EQ(client.schedulercoord_validate_block(parent, replay)().outcome(),
            SchedulerValidationInvalid);
  const auto alternate =
      client.schedulercoord_validate_block(sibling, replay)();
  ASSERT_EQ(alternate.outcome(), SchedulerValidationOK);
  auto wrong_network = chain_[1].input;
  wrong_network.network_hash[0] ^= 1;
  EXPECT_EQ(
      client.schedulercoord_validate_block(parent, wrong_network)().outcome(),
      SchedulerValidationInvalid);
  auto malformed = chain_[1].input;
  ASSERT_FALSE(malformed.transactions.signed_hash.segment_tokens.empty());
  ++malformed.transactions.signed_hash.segment_tokens.front();
  EXPECT_EQ(client.schedulercoord_validate_block(parent, malformed)().outcome(),
            SchedulerValidationMalformed);
  EXPECT_EQ(client.schedcoord_get_tip()().db_tip(), base);

  client.schedulercoord_submit_unvetted(t_to_parallel_batch(chain_[1].txs)())();
  const auto valid =
      client.schedulercoord_validate_block(parent, chain_[1].input)();
  ASSERT_EQ(valid.outcome(), SchedulerValidationOK);
  ASSERT_EQ(valid.block().header, chain_[1].value.proposal_header);
  const auto child = valid.block().block_id;
  EXPECT_EQ(client.schedulercoord_commit_block(child, chain_[1].value)(),
            SchedulerCommitBlockNotFound);
  ASSERT_EQ(client.schedulercoord_commit_block(parent, chain_[0].value)(),
            SchedulerCommitOK);
  EXPECT_EQ(client.schedulercoord_validate_block(sibling, replay)().outcome(),
            SchedulerValidationUnknownParentBlock);
  EXPECT_TRUE(
      server.db_context().is_snapshot_read_stale(alternate.block().block_id));
  auto wrong_parent = chain_[1].value;
  wrong_parent.prev_hash = sha256(genesis_);
  EXPECT_EQ(client.schedulercoord_commit_block(child, wrong_parent)(),
            SchedulerCommitInvalidConsensusValue);
  EXPECT_EQ(client.schedcoord_get_tip()().db_tip().value, chain_[0].value);
  EXPECT_FALSE(
      server.event_aggregator().get_committed_consensus_value(child)());
  ASSERT_EQ(client.schedulercoord_commit_block(child, chain_[1].value)(),
            SchedulerCommitOK);
  EXPECT_EQ(client.schedcoord_get_tip()().db_tip().value, chain_[1].value);
}

TEST_F(Pipeline, FailedExtensionAndDiscardReleasePeerReservations)
{
  ASSERT_NO_FATAL_FAILURE(record(4));
  MempoolTestInfra server;
  auto client = server.mempool_coord_client();
  const auto base = client.schedcoord_get_tip()().db_tip();
  auto &scheduler = *server.mempool_coord_rpc().scheduler();
  client.schedulercoord_submit_unvetted(t_to_parallel_batch(chain_[0].txs)())();
  const auto root =
      client.schedulercoord_propose_block(base.id, chain_[0].input.context)();
  ASSERT_EQ(root.outcome(), SchedulerProposalOK);
  const auto head = root.proposed_block().block_id;
  for (size_t i = 1; i < chain_.size(); ++i) {
    client.schedulercoord_submit_unvetted(
        t_to_parallel_batch(chain_[i].txs)())();
  }
  const auto b = client.schedulercoord_validate_block(head, chain_[1].input)();
  ASSERT_EQ(b.outcome(), SchedulerValidationOK);
  const auto first_peer = b.block().block_id;
  const auto c =
      client.schedulercoord_validate_block(first_peer, chain_[2].input)();
  ASSERT_EQ(c.outcome(), SchedulerValidationOK);
  const auto second_peer = c.block().block_id;
  ASSERT_EQ(scheduler.size(), 3);
  server.event_aggregator().fail_next_open_block();
  const auto &context = chain_[3].input.context;
  EXPECT_EQ(
      client.schedulercoord_propose_block(second_peer, context)().outcome(),
      SchedulerProposalError);
  EXPECT_EQ(scheduler.size(), 3);
  EXPECT_TRUE(cache_matches_runqueue(scheduler, 1));
  const auto retry =
      client.schedulercoord_propose_block(second_peer, context)();
  ASSERT_EQ(retry.outcome(), SchedulerProposalOK);
  ASSERT_EQ(retry.proposed_block().proposal.header,
            chain_[3].value.proposal_header);
  EXPECT_EQ(scheduler.size(), 0);
  EXPECT_TRUE(cache_matches_runqueue(scheduler, 4));

  // Removing C takes its local child with it. B survives as a peer candidate.
  client.schedulercoord_discard_block(second_peer)();
  client.schedulercoord_discard_block(second_peer)();
  EXPECT_EQ(scheduler.size(), 3);
  EXPECT_TRUE(cache_matches_runqueue(scheduler, 1));
  EXPECT_EQ(
      client.schedulercoord_propose_block(second_peer, context)().outcome(),
      SchedulerProposalError);
  EXPECT_EQ(client.schedulercoord_validate_block(second_peer, chain_[3].input)()
                .outcome(),
            SchedulerValidationUnknownParentBlock);
  EXPECT_EQ(client.schedulercoord_propose_block(base.id,
                                                chain_[0].input.context)(),
            root);
  const auto replacement =
      client.schedulercoord_validate_block(first_peer, chain_[2].input)();
  ASSERT_EQ(replacement.outcome(), SchedulerValidationOK);
  const auto new_peer = replacement.block().block_id;
  ASSERT_NE(new_peer, second_peer);
  const auto rebuilt = client.schedulercoord_propose_block(new_peer, context)();
  ASSERT_EQ(rebuilt.outcome(), SchedulerProposalOK);
  ASSERT_EQ(rebuilt.proposed_block().proposal, retry.proposed_block().proposal);
  const std::array ids{head, first_peer, new_peer,
                       rebuilt.proposed_block().block_id};
  for (size_t i = 0; i < ids.size(); ++i) {
    if (i == ids.size() - 1) {
      EXPECT_EQ(client.schedulercoord_commit_block(
                    retry.proposed_block().block_id, chain_[i].value)(),
                SchedulerCommitBlockNotFound);
    }
    ASSERT_EQ(client.schedulercoord_commit_block(ids[i], chain_[i].value)(),
              SchedulerCommitOK);
  }
  EXPECT_EQ(scheduler.tx_cache_size(), 0UL);
}

TEST_F(Pipeline, ExpiryIsRelativeToTheSelectedHeight)
{
  ASSERT_NO_FATAL_FAILURE(record(2));
  MempoolTestInfra server;
  auto client = server.mempool_coord_client();
  const auto base = client.schedcoord_get_tip()().db_tip();
  auto &scheduler = *server.mempool_coord_rpc().scheduler();
  std::array<BlockID, 3> ids{base.id};
  for (size_t i = 0; i < chain_.size(); ++i) {
    auto empty = chain_[i].input;
    empty.transactions = {};
    const auto peer = client.schedulercoord_validate_block(ids[i], empty)();
    ASSERT_EQ(peer.outcome(), SchedulerValidationOK);
    ids[i + 1] = peer.block().block_id;
  }

  fib_client_t fib(MempoolTestInfra::kAccountAddresses[0]);
  auto txs = generate_unsigned_txs(fib, ids.size());
  for (size_t i = 0; i < txs.size(); ++i) {
    txs[i].tx.uniquifier.block_expiry_height = chain_[0].input.block_height + i;
  }
  client.schedulercoord_submit_unvetted(t_to_parallel_batch(txs)())();

  // Each shorter fork can still use a transaction the longer fork skipped.
  for (size_t count = ids.size(); count > 0; --count) {
    const size_t i = count - 1;
    SCOPED_TRACE(i);
    const auto result = client.schedulercoord_propose_block(
        ids[i], ProposalContext{.block_timepoint = 102})();
    ASSERT_EQ(result.outcome(), SchedulerProposalOK);
    const auto &block = result.proposed_block();
    SignedTransactionBatch included;
    ASSERT_TRUE(parallel_batch_to_t(block.txs, included, kNoBatchSizeLimit)());
    ASSERT_EQ(included.size(), txs.size() - i);
    for (size_t j = i; j < txs.size(); ++j)
      EXPECT_EQ(included[j - i], txs[j]);
    EXPECT_EQ(scheduler.size(), i);
    EXPECT_TRUE(cache_matches_runqueue(scheduler, included.size()));
    if (i > 0) {
      client.schedulercoord_discard_block(ids[i])();
      ASSERT_EQ(scheduler.size(), txs.size());
      continue;
    }
    const ConsensusValue value{.prev_hash = sha256(base.value),
                               .proposal_header = block.proposal.header,
                               .proposal_txs_hash =
                                   proposal_txs_compatibility_hash(
                                       block.proposal.transactions)};
    ASSERT_EQ(client.schedulercoord_commit_block(block.block_id, value)(),
              SchedulerCommitOK);
  }
  EXPECT_EQ(scheduler.tx_cache_size(), 0UL);
  for (const auto &tx : txs) {
    const auto statuses = client.schedcoord_lookup_transaction_outcomes(
        TransactionHashBatch{sha256(tx.tx)})();
    ASSERT_EQ(statuses.size(), 1UL);
    EXPECT_EQ(statuses.front().status, SchedulerTransactionSucceeded);
    EXPECT_EQ(statuses.front().height, chain_[0].input.block_height);
  }
}

TEST_F(Pipeline, RestartDropsOnlyUncommittedWork)
{
  ASSERT_NO_FATAL_FAILURE(record(3));
  TmpDir db;
  BlockID first, second, third;
  {
    MempoolTestInfra server(
        MempoolTestInfra::Options{.db_directory = db.directory()});
    auto client = server.mempool_coord_client();
    auto tip = client.schedcoord_get_tip()().db_tip();
    client.schedulercoord_submit_unvetted(
        t_to_parallel_batch(chain_[0].txs)())();
    auto a =
        client.schedulercoord_propose_block(tip.id, chain_[0].input.context)();
    ASSERT_EQ(a.outcome(), SchedulerProposalOK);
    first = a.proposed_block().block_id;
    client.schedulercoord_submit_unvetted(
        t_to_parallel_batch(chain_[1].txs)())();
    auto b = client.schedulercoord_validate_block(first, chain_[1].input)();
    ASSERT_EQ(b.outcome(), SchedulerValidationOK);
    second = b.block().block_id;
    client.schedulercoord_submit_unvetted(
        t_to_parallel_batch(chain_[2].txs)())();
    auto c =
        client.schedulercoord_propose_block(second, chain_[2].input.context)();
    ASSERT_EQ(c.outcome(), SchedulerProposalOK);
    third = c.proposed_block().block_id;
    ASSERT_EQ(c.proposed_block().proposal.header,
              chain_[2].value.proposal_header);
    ASSERT_EQ(client.schedulercoord_commit_block(first, chain_[0].value)(),
              SchedulerCommitOK);
  }
  MempoolTestInfra restarted(
      MempoolTestInfra::Options{.skip_genesis_block = true,
                                .db_directory = db.directory()});
  ASSERT_TRUE(restarted.reconcile_native_token_ages_at_recovered_tip());
  restarted.register_runtime_after_genesis();
  auto client = restarted.mempool_coord_client();
  const auto recovered = client.schedcoord_get_tip()().db_tip();
  ASSERT_EQ(recovered.id, first);
  ASSERT_EQ(recovered.value, chain_[0].value);
  EXPECT_EQ(client.schedulercoord_commit_block(first, chain_[0].value)(),
            SchedulerCommitOK);
  EXPECT_EQ(client.schedulercoord_commit_block(second, chain_[1].value)(),
            SchedulerCommitBlockNotFound);
  EXPECT_EQ(client.schedulercoord_commit_block(third, chain_[2].value)(),
            SchedulerCommitBlockNotFound);
  EXPECT_EQ(
      client.schedulercoord_validate_block(second, chain_[2].input)().outcome(),
      SchedulerValidationUnknownParentBlock);
  EXPECT_EQ(client
                .schedulercoord_propose_block(second, chain_[2].input.context)()
                .outcome(),
            SchedulerProposalError);

  auto missing = client.schedulercoord_validate_block(first, chain_[1].input)();
  ASSERT_EQ(missing.outcome(), SchedulerValidationMissingTxs);
  EXPECT_EQ(missing.missing_signed_tx_hashes(),
            SignedTransactionHashBatch{sha256(chain_[1].txs.front())});
  client.schedulercoord_submit_vetted(ValidatorID{},
                                      t_to_parallel_batch(chain_[1].txs)())();
  const auto peer =
      client.schedulercoord_validate_block(first, chain_[1].input)();
  ASSERT_EQ(peer.outcome(), SchedulerValidationOK);
  ASSERT_EQ(peer.block().header, chain_[1].value.proposal_header);
  const auto parent = peer.block().block_id;
  client.schedulercoord_submit_unvetted(t_to_parallel_batch(chain_[2].txs)())();
  const auto local =
      client.schedulercoord_propose_block(parent, chain_[2].input.context)();
  ASSERT_EQ(local.outcome(), SchedulerProposalOK);
  ASSERT_EQ(local.proposed_block().proposal.transactions,
            chain_[2].input.transactions);
  ASSERT_EQ(local.proposed_block().proposal.header,
            chain_[2].value.proposal_header);
  ASSERT_EQ(client.schedulercoord_commit_block(parent, chain_[1].value)(),
            SchedulerCommitOK);
  ASSERT_EQ(client.schedulercoord_commit_block(local.proposed_block().block_id,
                                               chain_[2].value)(),
            SchedulerCommitOK);
  EXPECT_EQ(client.schedcoord_get_tip()().db_tip().value, chain_[2].value);
}

} // namespace
} // namespace hogd
