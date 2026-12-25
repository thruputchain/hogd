#include "hogd/devnode/block_driver.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <mutex>
#include <stop_token>
#include <string>
#include <utility>

#include "consensus.hh"
#include "header.hh"
#include "hogd/base/log.h"
#include "hogd/base/xdr_util.h"
#include "hogd/crypto/crypto.h"
#include "proposal.hh"
#include "proposal_hash.h"
#include "sched_coord.hh"
#include "transaction.hh"
#include "types.hh"

namespace hogd {
namespace {
// TimePoint is Unix nanoseconds; system_clock's epoch is the Unix epoch on
// every platform this builds for. Never behind [parent]: the scheduler refuses
// a block older than the committed tip, which a wall-clock step back would
// otherwise produce.
TimePoint
next_block_timepoint(TimePoint parent)
{
  const auto now = static_cast<TimePoint>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  return std::max(now, parent);
}
} // namespace

std::expected<std::size_t, std::string>
BlockDriver::produce_block()
{
  auto tip = scheduler_.schedcoord_get_tip()();
  if (tip.outcome() != SchedulerGetTipOutcome::SchedulerGetTipOK) {
    return std::unexpected<std::string>("cannot read chain tip");
  }
  auto proposal = scheduler_.schedulercoord_propose_block(
      tip.db_tip().id,
      ProposalContext{
          .block_timepoint = next_block_timepoint(
              tip.db_tip().value.proposal_header.block_timepoint)})();
  if (proposal.outcome() != SchedulerProposalOutcome::SchedulerProposalOK) {
    return std::unexpected<std::string>("block proposal failed");
  }
  const auto &block = proposal.proposed_block();
  SignedTransactionBatch txs;
  const bool decoded = parallel_batch_to_t(block.txs, txs, kNoBatchSizeLimit)();
  CHECK(decoded);
  ConsensusValue value{};
  value.prev_hash = sha256(tip.db_tip().value);
  value.proposal_header = block.proposal.header;
  value.proposal_txs_hash =
      proposal_txs_compatibility_hash(block.proposal.transactions);
  if (scheduler_.schedulercoord_commit_block(block.block_id, value)() !=
      SchedulerCommitOutcome::SchedulerCommitOK) {
    return std::unexpected<std::string>("block commit failed");
  }
  ++blocks_;
  transactions_ += txs.size();
  return txs.size();
}

std::expected<void, std::string>
BlockDriver::run(std::chrono::steady_clock::time_point epoch,
                 std::chrono::milliseconds interval,
                 const std::stop_token &stop)
{
  CHECK_GT(interval.count(), 0);
  auto tick = epoch + interval;
  std::mutex mutex;
  std::unique_lock lock(mutex);
  std::condition_variable_any wake;
  while (!stop.stop_requested()) {
    wake.wait_until(lock, stop, tick, [] { return false; });
    if (stop.stop_requested())
      break;
    if (auto produced = produce_block(); !produced) {
      return std::unexpected(std::move(produced.error()));
    }
    // Keep the requested cadence; skip missed ticks without bursts.
    tick += interval;
    const auto now = std::chrono::steady_clock::now();
    if (tick <= now)
      tick += interval * ((now - tick) / interval + 1);
  }
  return {};
}

} // namespace hogd
