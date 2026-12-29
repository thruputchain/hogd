#pragma once

#include "hogd/base/log.h"
#include "hogd/base/xdr_util.h"
#include "hogd/crypto/crypto.h"
#include "parallel.hh"
#include "proposal_hash.h"
#include "sched_coord.hh"

namespace hogd {

class GenesisBlock {
public:
  GenesisBlock() = delete;

  // The segment boundaries enter the commitment. Genesis uses a single
  // segment for each nonempty batch, regardless of the local thread count.
  static SchedulerValidationInput
  validation_input(const DbTip &parent, const SignedTransactionBatch &txs)
  {
    SchedulerValidationInput input{};
    input.network_hash = parent.value.proposal_header.network_hash;
    input.block_height = 1;
    if (txs.empty()) {
      return input;
    }
    auto &hashes = input.transactions.signed_hash;
    auto &records = input.transactions.nondeterministic_data;
    const auto empty = x23::serialize(NondeterministicProposalData{});
    for (const auto &tx : txs) {
      hashes.xdr += x23::serialize(sha256(tx));
      records.xdr += empty;
    }
    for (auto *batch : {&hashes, &records}) {
      batch->segment_tokens.push_back(txs.size());
      batch->segment_bytes.push_back(batch->xdr.size());
    }
    return input;
  }

  // Devnode and the scheduler fixtures act as the local coordinator.
  template<typename Scheduler>
  static void execute_and_commit(Scheduler &scheduler, const DbTip &parent,
                                 const SignedTransactionBatch &txs)
  {
    const auto input = validation_input(parent, txs);
    ParallelBatch batch;
    CHECK(t_to_parallel_batch(txs, batch)().has_value());
    scheduler.schedulercoord_submit_vetted(input.context.proposer, batch)();
    const auto result =
        scheduler.schedulercoord_validate_block(parent.id, input)();
    CHECK_EQ(result.outcome(),
             SchedulerValidationOutcome::SchedulerValidationOK);
    const auto &block = result.block();
    CHECK_EQ(block.header.block_height, input.block_height);
    CHECK_EQ(block.header.network_hash, input.network_hash);
    CHECK_EQ(block.header.proposer, input.context.proposer);
    CHECK_EQ(block.header.block_timepoint, input.context.block_timepoint);
    ConsensusValue value{};
    value.prev_hash = sha256(parent.value);
    value.proposal_header = block.header;
    value.proposal_txs_hash =
        proposal_txs_compatibility_hash(input.transactions);
    CHECK_EQ(scheduler.schedulercoord_commit_block(block.block_id, value)(),
             SchedulerCommitOutcome::SchedulerCommitOK);
  }
};

} // namespace hogd
