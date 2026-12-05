#pragma once

#include <atomic>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "db_sched.hh"
#include "hogd/base/chunk_position.h"
#include "hogd/base/log.h"
#include "hogd/base/rpc_message_size.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/stall_watchdog.h"
#include "hogd/base/time.h"
#include "hogd/base/xdr_util.h" // IWYU pragma: keep
#include "hogd/hog_mempool/block_transfers.h"
#include "hogd/hog_mempool/registration.h"
#include "hogd/hog_mempool/scheduler.h"
#include "hogd/hog_mempool/shared.h"
#include "hogd/loadgen/ingestion_diagnostics.h"
#include "sched_db.hh"
#include "x23/async.h"
#include "x23/corosync.h"
#include "x23/format.h"
#include "x23/threadpool.h"
#include "x23/vec.h"

namespace hogd {

class MempoolDbRpc {
public:
  using rpc_service = SchedDb1;

  MempoolDbRpc() = default;

  // Disable copy and move.
  MempoolDbRpc(const MempoolDbRpc &) = delete;
  MempoolDbRpc &operator=(const MempoolDbRpc &) = delete;
  MempoolDbRpc(MempoolDbRpc &&) = delete;
  MempoolDbRpc &operator=(MempoolDbRpc &&) = delete;

  static x23::Async<void> scheddb_intro_shard(ShardCard card)
  {
    // We add 1 because we print this before we actually add the shard below.
    info("db shard with card {} connected. {} total shards connected.",
         x23::show(card),
         Registration::registration().shards_registered(/*cards=*/nullptr) + 1);
    Registration::registration().register_shard(card);
    co_return;
  }

  // Collects the run of chunks hog_db sends for a committed block and hands
  // the scheduler the whole block once, so it keeps seeing one update per
  // height. The chunks may arrive in any order; scheduler_lock_, held through
  // [cg] until handle_transfer is done, serializes the assembler.
  //
  // hog_db counts a chunk as delivered once this returns, which is before
  // its block's transfers are applied, so the receipt is recorded for stall
  // reports (describe_transfer_receipt()).
  x23::Async<void>
  scheddb_native_tokens_transferred_chunk(NativeTokensTransferredChunk chunk)
  {
    auto cg = std::make_unique<TracedCoroGuard>(
        scheduler_lock_trace_, "scheddb_native_tokens_transferred_chunk");
    {
      // A chunk waits here while the previous block's transfers are applied.
      StallWatchdog lock_watchdog(
          std::format("transfer chunk {} of {} for block {} waiting for "
                      "scheduler_lock_",
                      chunk.chunk_index + 1, chunk.chunk_count, chunk.block),
          [this] {
            return std::format("scheduler_lock_ {}",
                               scheduler_lock_trace_.describe());
          });
      co_await (*cg)(scheduler_lock_);
    }
    last_chunk_block_.store(chunk.block, std::memory_order_relaxed);
    last_chunk_index_.store(chunk.chunk_index, std::memory_order_relaxed);
    last_chunk_count_.store(chunk.chunk_count, std::memory_order_relaxed);

    if (scheduler_) {
      std::optional<TransferRunAssembler::Run> run =
          run_assembler_.push(chunk.block,
                              ChunkPosition{.index = chunk.chunk_index,
                                            .count = chunk.chunk_count},
                              std::move(chunk.deltas));
      if (run.has_value()) {
        last_complete_run_block_.store(run->key, std::memory_order_relaxed);
        cg->relabel("handle_transfer");
        // See the comment above if you change this.
        handle_transfer(BlockTransfers{.block = run->key,
                                       .deltas = std::move(run->parts)},
                        std::move(cg));
      }
    }
    else {
      info("[MempoolDbRpc::scheddb_native_tokens_transferred_chunk] failed. "
           "This is ok "
           "and expected if the mempool is shutting down, so only ignore this "
           "issue in that case.");
    }
    co_return;
  }

  x23::Detached handle_transfer(BlockTransfers transfers,
                                std::unique_ptr<TracedCoroGuard> cg)
  {
    co_await x23::ThreadPool::get_thread_pool()->bg();

    CHECK_PTR(scheduler_.get());
    ElapsedTimer timer;
    Scheduler::ProcessTransfersTimings timings;
    {
      Scheduler *scheduler = scheduler_.get();
      StallWatchdog watchdog(std::format("applying the transfers of block {}",
                                         transfers.block),
                             [scheduler] {
                               return scheduler->describe_transfer_locks();
                             });
      co_await scheduler_->process_transfers(transfers, &watchdog, &timings);
    }

    // The ages [process_transfers()] changed reach hog_db through the
    // scheduler's background writer (#4384), not here.

    scheduler_->transfer_finished_.store(transfers.block);
    scheduler_->transfer_finished_.broadcast(&default_threadpool());
    info("applied the transfers of block {}: {} deltas, {:.1f} ms (waits: "
         "pending_native_token_age_update_lock_ {:.1f} ms, global_lock_ "
         "{:.1f} ms; native-token age reads {:.1f} ms, with global_lock_ held "
         "across the hog_db reads; apply {:.1f} ms)",
         transfers.block, transfers.deltas.size(), timer.elapsed() * 1e3,
         timings.age_lock_wait_seconds * 1e3,
         timings.global_lock_wait_seconds * 1e3,
         timings.read_ages_seconds * 1e3, timings.apply_seconds * 1e3);
    // @geoff to @jhumphri: Do we need the cg = nullptr here? The cg gets
    // dropped automatically by going out of scope at the end of the function
    // body
    cg = nullptr; // cg.reset(); but CoroGuard also has a reset() method
  }

  x23::Async<void> register_scheduler(std::shared_ptr<Scheduler> scheduler)
  {
    TracedCoroGuard cg(scheduler_lock_trace_, "register_scheduler");
    co_await cg(scheduler_lock_);

    CHECK_PTR(scheduler.get());
    scheduler_ = std::move(scheduler);
  }

  x23::Async<void> reset_scheduler()
  {
    TracedCoroGuard cg(scheduler_lock_trace_, "reset_scheduler");
    co_await cg(scheduler_lock_);

    CHECK_PTR(scheduler_.get());
    scheduler_.reset();
  }

  static x23::Async<x23::Vec<db_sched_client_t>> get_clients()
  {
    x23::XdrVec<ShardCard> cards;
    Registration::registration().shards_registered(&cards);

    x23::Vec<db_sched_client_t> ret;
    ret.reserve(cards.size());

    for (const ShardCard &card : cards) {
      auto client = co_await create_client<DbSched1>(
          server_address_to_sockaddr(card.address_for_sched),
          /*retry=*/false,
          /*max_message_size=*/kBulkRpcMaxMessageSize);
      if (!client)
        panic("rpc_from_db get_clients connect failed: {}",
              client.error().error_code().message());
      ret.push_back(std::move(*client));
    }
    co_return ret;
  }

  // For stall reports: the latest transfer chunk received from hog_db, the
  // latest block whose chunks are all in, and who holds scheduler_lock_.
  std::string describe_transfer_receipt() const
  {
    const int64_t chunk_block =
        last_chunk_block_.load(std::memory_order_relaxed);
    if (chunk_block < 0) {
      return std::format("no transfer chunk received from hog_db; "
                         "scheduler_lock_ {}",
                         scheduler_lock_trace_.describe());
    }
    return std::format(
        "latest transfer chunk received: chunk {} of {} for block {}; latest "
        "complete block: {}; scheduler_lock_ {}",
        last_chunk_index_.load(std::memory_order_relaxed) + 1,
        last_chunk_count_.load(std::memory_order_relaxed), chunk_block,
        last_complete_run_block_.load(std::memory_order_relaxed),
        scheduler_lock_trace_.describe());
  }

  void shut_down()
  {
    // TODO(jhumphri): Implement.
  }

private:
  x23::CoroLock scheduler_lock_;
  // Who holds [scheduler_lock_], for stall reports.
  LockOwnerTrace scheduler_lock_trace_;
  std::shared_ptr<Scheduler> scheduler_;
  TransferRunAssembler run_assembler_;
  // Transfer receipt, for stall reports (describe_transfer_receipt()).
  std::atomic<int64_t> last_chunk_block_{-1};
  std::atomic<std::uint32_t> last_chunk_index_{0};
  std::atomic<std::uint32_t> last_chunk_count_{0};
  std::atomic<int64_t> last_complete_run_block_{-1};
};
static_assert(is_SchedDb1<MempoolDbRpc *, x23::Async>);

} // namespace hogd
