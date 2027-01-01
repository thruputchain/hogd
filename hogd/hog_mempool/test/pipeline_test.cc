#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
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
    genesis = tip.value;
    fib_client_t fib(MempoolTestInfra::kAccountAddresses[0]);
    auto txs = generate_unsigned_txs(fib, count);
    for (size_t i = 0; i < count; ++i) {
      SCOPED_TRACE(i);
      // Recovery reconciles the fixture's inflated scheduling credit to the
      // actual balance. Keep the entire window affordable under either view.
      txs[i].tx.invocation.gas_limit = 50'000'000;
      auto &block = chain.emplace_back();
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

  ConsensusValue genesis;
  std::vector<Block> chain;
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
  ASSERT_EQ(tip.value, genesis);
  const auto initial = server.auth_checks().committed.load();
  std::vector<BlockID> ids{tip.id};
  for (size_t step = 0; step < chain.size() + depth; ++step) {
    SCOPED_TRACE(step);
    if (step < chain.size()) {
      const auto &block = chain[step];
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
    const auto &front = chain[step - depth];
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
  EXPECT_EQ(server.auth_checks().committed.load() - initial, chain.size());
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
        t_to_parallel_batch(chain[0].txs)())();
    auto a =
        client.schedulercoord_propose_block(tip.id, chain[0].input.context)();
    ASSERT_EQ(a.outcome(), SchedulerProposalOK);
    first = a.proposed_block().block_id;
    client.schedulercoord_submit_unvetted(
        t_to_parallel_batch(chain[1].txs)())();
    auto b = client.schedulercoord_validate_block(first, chain[1].input)();
    ASSERT_EQ(b.outcome(), SchedulerValidationOK);
    second = b.block().block_id;
    client.schedulercoord_submit_unvetted(
        t_to_parallel_batch(chain[2].txs)())();
    auto c =
        client.schedulercoord_propose_block(second, chain[2].input.context)();
    ASSERT_EQ(c.outcome(), SchedulerProposalOK);
    third = c.proposed_block().block_id;
    ASSERT_EQ(c.proposed_block().proposal.header,
              chain[2].value.proposal_header);
    ASSERT_EQ(client.schedulercoord_commit_block(first, chain[0].value)(),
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
  ASSERT_EQ(recovered.value, chain[0].value);
  EXPECT_EQ(client.schedulercoord_commit_block(first, chain[0].value)(),
            SchedulerCommitOK);
  EXPECT_EQ(client.schedulercoord_commit_block(second, chain[1].value)(),
            SchedulerCommitBlockNotFound);
  EXPECT_EQ(client.schedulercoord_commit_block(third, chain[2].value)(),
            SchedulerCommitBlockNotFound);
  EXPECT_EQ(
      client.schedulercoord_validate_block(second, chain[2].input)().outcome(),
      SchedulerValidationUnknownParentBlock);
  EXPECT_EQ(client
                .schedulercoord_propose_block(second, chain[2].input.context)()
                .outcome(),
            SchedulerProposalError);

  auto missing = client.schedulercoord_validate_block(first, chain[1].input)();
  ASSERT_EQ(missing.outcome(), SchedulerValidationMissingTxs);
  EXPECT_EQ(missing.missing_signed_tx_hashes(),
            SignedTransactionHashBatch{sha256(chain[1].txs.front())});
  client.schedulercoord_submit_vetted(ValidatorID{},
                                      t_to_parallel_batch(chain[1].txs)())();
  const auto peer =
      client.schedulercoord_validate_block(first, chain[1].input)();
  ASSERT_EQ(peer.outcome(), SchedulerValidationOK);
  ASSERT_EQ(peer.block().header, chain[1].value.proposal_header);
  const auto parent = peer.block().block_id;
  client.schedulercoord_submit_unvetted(t_to_parallel_batch(chain[2].txs)())();
  const auto local =
      client.schedulercoord_propose_block(parent, chain[2].input.context)();
  ASSERT_EQ(local.outcome(), SchedulerProposalOK);
  ASSERT_EQ(local.proposed_block().proposal.transactions,
            chain[2].input.transactions);
  ASSERT_EQ(local.proposed_block().proposal.header,
            chain[2].value.proposal_header);
  ASSERT_EQ(client.schedulercoord_commit_block(parent, chain[1].value)(),
            SchedulerCommitOK);
  ASSERT_EQ(client.schedulercoord_commit_block(local.proposed_block().block_id,
                                               chain[2].value)(),
            SchedulerCommitOK);
  EXPECT_EQ(client.schedcoord_get_tip()().db_tip().value, chain[2].value);
}

} // namespace
} // namespace hogd
