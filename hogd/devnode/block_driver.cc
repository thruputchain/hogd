#include "hogd/devnode/block_driver.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <functional>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <tuple>
#include <utility>

#include "consensus.hh"
#include "header.hh"
#include "hogd/base/log.h"
#include "hogd/base/xdr_util.h"
#include "hogd/crypto/crypto.h"
#include "proposal.hh"
#include "proposal_hash.h"
#include "rpc_types.hh"
#include "sched_coord.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/cleanup.h"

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
  const auto before = transactions_;
  return produce_blocks([] { return false; }).transform([&]() -> std::size_t {
    return transactions_ - before;
  });
}

std::expected<void, std::string>
BlockDriver::produce_blocks(const std::function<bool()> &next_tick)
{
  SchedulerCoord1::try_client client{scheduler_.__send_call};
  auto tip = client.schedcoord_get_tip()();
  if (!tip || tip->outcome() != SchedulerGetTipOutcome::SchedulerGetTipOK) {
    return std::unexpected<std::string>("cannot read chain tip");
  }
  BlockID parent_id = tip->db_tip().id;
  ConsensusValue parent = std::move(tip->db_tip().value);
  auto propose = [&]() -> std::optional<std::size_t> {
    const ProposalContext context{.block_timepoint = next_block_timepoint(
                                      parent.proposal_header.block_timepoint)};
    auto proposal = client.schedulercoord_propose_block(parent_id, context)();
    if (!proposal ||
        proposal->outcome() != SchedulerProposalOutcome::SchedulerProposalOK) {
      return std::nullopt;
    }
    const auto &block = proposal->proposed_block();
    SignedTransactionBatch txs;
    CHECK(parallel_batch_to_t(block.txs, txs, kNoBatchSizeLimit)());
    parent_id = block.block_id;
    parent =
        ConsensusValue{.prev_hash = sha256(parent),
                       .proposal_header = block.proposal.header,
                       .proposal_txs_hash = proposal_txs_compatibility_hash(
                           block.proposal.transactions)};
    return txs.size();
  };

  auto proposed = propose();
  while (proposed) {
    const auto count = *proposed;
    auto commit = client.schedulercoord_commit_block(parent_id, parent);
    x23::Defer drain([&] { std::ignore = commit(); });
    const bool more = next_tick();
    if (more) {
      proposed = propose();
    }
    drain.release();
    if (commit() != SchedulerCommitOutcome::SchedulerCommitOK) {
      return std::unexpected<std::string>("block commit failed");
    }
    ++blocks_;
    transactions_ += count;
    if (!more) {
      return {};
    }
  }
  return std::unexpected<std::string>("block proposal failed");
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
  wake.wait_until(lock, stop, tick, [] { return false; });
  if (stop.stop_requested()) {
    return {};
  }
  return produce_blocks([&] {
    // Keep the requested cadence and skip missed ticks without bursts.
    tick += interval;
    const auto now = std::chrono::steady_clock::now();
    if (tick <= now)
      tick += interval * ((now - tick) / interval + 1);
    wake.wait_until(lock, stop, tick, [] { return false; });
    return !stop.stop_requested();
  });
}

} // namespace hogd
