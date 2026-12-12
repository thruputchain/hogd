#include "hogd/hog_exec/interface/rpc_from_coord.h"

#include <cassert>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "exec_result.hh"
#include "exec_sched.hh"
#include "hogd/base/inflight_calls.h"
#include "hogd/base/log.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/stall_watchdog.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/execution_mode.h"
#include "hogd/hog_exec/interface/executor_context.h"
#include "rpc_types.hh"
#include "transaction.hh"
#include "x23/async.h"

namespace hogd {

x23::Async<SystemStatus<PerThreadARC<ExecutorContext> *>>
ExecutorMempoolRpc::try_get_context(BlockID block_id, ExecutionMode mode)
{
  if (!initialize_check()) [[unlikely]] {
    warn("ExecutorMempoolRpc: accessing context before initialization");
    co_return nullptr;
  }

  auto *ctx = co_await executor_states_->get_executor_context(block_id);
  if (!ctx) {
    co_return nullptr;
  }
  if (ctx->get().mode() != mode) {
    warn("Expected executor context for block {} to be in {} mode, but found "
         "in {} mode",
         block_id, mode, ctx->get().mode());
    if (auto rel = co_await release_context(block_id, ctx); !rel.has_value())
        [[unlikely]] {
      co_return rel.error();
    }
    co_return nullptr;
  }

  co_return ctx;
}

x23::Async<ExecProposeResult>
ExecutorMempoolRpc::executorsched_propose_transaction(
    BlockID block_id, SignedTransaction signed_tx)
{
  const InflightCounter::Call call(propose_tx_calls_);
  std::optional<InflightCounter::Call> stage(std::in_place, getting_context_);
  auto ctx_status =
      co_await try_get_context(block_id, ExecutionMode::kProposing);
  stage.reset();
  if (!ctx_status.has_value()) [[unlikely]] {
    co_return ExecProposeResult(ExecResult::ExecResultUnrecoverable);
  }
  auto *ctx = *ctx_status;
  if (!ctx) {
    co_return ExecProposeResult(ExecResult::ExecResultSystemError);
  }

  stage.emplace(executing_);
  auto r = co_await ctx->get().propose_transaction(std::move(signed_tx),
                                                   allocate_tx_ids(1));
  stage.emplace(releasing_context_);
  if (auto rel = co_await release_context(block_id, ctx); !rel.has_value())
      [[unlikely]] {
    co_return ExecProposeResult(ExecResult::ExecResultUnrecoverable);
  }
  co_return r;
}

x23::Async<ExecResult>
ExecutorMempoolRpc::executorsched_validate_transaction(
    BlockID block_id, ProposedTransaction proposed_tx)
{
  const InflightCounter::Call call(validate_tx_calls_);
  std::optional<InflightCounter::Call> stage(std::in_place, getting_context_);
  auto ctx_status =
      co_await try_get_context(block_id, ExecutionMode::kValidating);
  stage.reset();
  if (!ctx_status.has_value()) [[unlikely]] {
    co_return ExecResult::ExecResultUnrecoverable;
  }
  auto *ctx = *ctx_status;
  if (!ctx) {
    co_return ExecResult::ExecResultSystemError;
  }

  stage.emplace(executing_);
  auto r = co_await ctx->get().validate_transaction(std::move(proposed_tx),
                                                    allocate_tx_ids(1));
  stage.emplace(releasing_context_);
  if (auto rel = co_await release_context(block_id, ctx); !rel.has_value())
      [[unlikely]] {
    co_return ExecResult::ExecResultUnrecoverable;
  }
  co_return r;
}

x23::Async<ExecProposeBatchResult>
ExecutorMempoolRpc::executorsched_propose_batch(
    BlockID block_id, SignedTransactionBatch signed_txs)
{
  const InflightCalls::Call call(propose_batch_calls_);
  std::optional<InflightCounter::Call> stage(std::in_place, getting_context_);
  auto ctx_status =
      co_await try_get_context(block_id, ExecutionMode::kProposing);
  stage.reset();
  if (!ctx_status.has_value()) [[unlikely]] {
    co_return ExecProposeBatchResult(signed_txs.size(),
                                     ExecProposeResult(
                                         ExecResult::ExecResultUnrecoverable));
  }
  auto *ctx = *ctx_status;
  if (!ctx) {
    co_return ExecProposeBatchResult(signed_txs.size(),
                                     ExecProposeResult(
                                         ExecResult::ExecResultSystemError));
  }

  CHECK(signed_txs.size() <= std::numeric_limits<uint32_t>::max());
  // Preserve the error shape after transferring ownership into execution.
  const auto batch_size = signed_txs.size();
  auto first_tx_id = allocate_tx_ids(batch_size);
  stage.emplace(executing_);
  auto r = co_await ctx->get().propose_transaction_batch(std::move(signed_txs),
                                                         first_tx_id);
  stage.emplace(releasing_context_);
  if (auto rel = co_await release_context(block_id, ctx); !rel.has_value())
      [[unlikely]] {
    co_return ExecProposeBatchResult(batch_size,
                                     ExecProposeResult(
                                         ExecResult::ExecResultUnrecoverable));
  }
  co_return r;
}

x23::Async<ExecValidateBatchResult>
ExecutorMempoolRpc::executorsched_validate_batch(
    BlockID block_id, ProposedTransactionBatch proposed_txs)
{
  const InflightCalls::Call call(validate_batch_calls_);
  std::optional<InflightCounter::Call> stage(std::in_place, getting_context_);
  auto ctx_status =
      co_await try_get_context(block_id, ExecutionMode::kValidating);
  stage.reset();
  if (!ctx_status.has_value()) [[unlikely]] {
    co_return ExecValidateBatchResult(proposed_txs.size(),
                                      ExecResult::ExecResultUnrecoverable);
  }
  auto *ctx = *ctx_status;
  if (!ctx) {
    co_return ExecValidateBatchResult(proposed_txs.size(),
                                      ExecResult::ExecResultSystemError);
  }

  CHECK(proposed_txs.size() <= std::numeric_limits<uint32_t>::max());
  const auto batch_size = proposed_txs.size();
  const auto first_tx_id = allocate_tx_ids(batch_size);
  stage.emplace(executing_);
  auto r =
      co_await ctx->get().validate_transaction_batch(std::move(proposed_txs),
                                                     first_tx_id);
  stage.emplace(releasing_context_);
  if (auto rel = co_await release_context(block_id, ctx); !rel.has_value())
      [[unlikely]] {
    co_return ExecValidateBatchResult(batch_size,
                                      ExecResult::ExecResultUnrecoverable);
  }
  co_return r;
}

x23::Async<ExecResult>
ExecutorMempoolRpc::executorsched_open_proposal_block(
    BlockID id, BlockExecutionContext block_execution)
{
  const InflightCalls::Call call(open_proposal_calls_);
  if (!initialize_check()) [[unlikely]] {
    co_return ExecResult::ExecResultSystemError;
  }
  StallWatchdog watchdog(std::format("open_proposal_block for block {}", id),
                         [this, id] {
                           return executor_states_->describe_block(id);
                         });
  co_return co_await executor_states_->open_proposal(id, block_execution,
                                                     &watchdog);
}

x23::Async<ExecResult>
ExecutorMempoolRpc::executorsched_open_validation_block(
    BlockID id, BlockExecutionContext block_execution)
{
  const InflightCalls::Call call(open_validation_calls_);
  if (!initialize_check()) [[unlikely]] {
    co_return ExecResult::ExecResultSystemError;
  }
  StallWatchdog watchdog(std::format("open_validation_block for block {}", id),
                         [this, id] {
                           return executor_states_->describe_block(id);
                         });
  co_return co_await executor_states_->open_validation(id, block_execution,
                                                       &watchdog);
}

x23::Async<ExecResult>
ExecutorMempoolRpc::executorsched_finish_block(BlockID id)
{
  const InflightCalls::Call call(finish_block_calls_);
  if (!initialize_check()) [[unlikely]] {
    co_return ExecResult::ExecResultSystemError;
  }
  StallWatchdog watchdog(std::format("finish_block for block {}", id),
                         [this, id] {
                           return executor_states_->describe_block(id);
                         });
  co_return co_await executor_states_->remove_block(id, &watchdog);
}

TransactionID
ExecutorMempoolRpc::allocate_tx_ids(uint32_t count)
{
  auto &allocator = *tx_id_allocator_;
  if (allocator.base_pool_ == nullptr) [[unlikely]] {
    allocator.base_pool_ = &base_alloc_pool_;
  }
  uint64_t base = allocator.allocate(count);
  CHECK(base + count <= uint64_t{1} << 48); // another executor's id block
  return TransactionID{base + (uint64_t{self_executor_id_} << 48)};
}

std::string
ExecutorMempoolRpc::describe()
{
  return std::format("{}"
                     "\n  calls from the mempool: {}; {}; {}; {}; {}; {}; {}"
                     "\n  batch and transaction calls: {}; {}; {}"
                     "\n  thread pool: {}",
                     executor_states_ ? executor_states_->describe()
                                      : std::string("\n  not initialized"),
                     open_proposal_calls_.describe("open_proposal_block"),
                     open_validation_calls_.describe("open_validation_block"),
                     propose_batch_calls_.describe("propose_batch"),
                     validate_batch_calls_.describe("validate_batch"),
                     propose_tx_calls_.describe("propose_transaction"),
                     validate_tx_calls_.describe("validate_transaction"),
                     finish_block_calls_.describe("finish_block"),
                     getting_context_.describe("getting the block context"),
                     executing_.describe("executing"),
                     releasing_context_.describe("releasing the block context"),
                     thread_pool_probe_.describe());
}

x23::Async<void>
ExecutorMempoolRpc::executorsched_shutdown()
{
  shut_down();
  co_return;
}

x23::MaybeAsync<SystemStatus<void>>
ExecutorMempoolRpc::release_context(BlockID block_id,
                                    PerThreadARC<ExecutorContext> *ctx)
{
  if (ctx->release_reference()) {
    // We dropped the last reference, so the deferred gc runs here. Its drain
    // can surface a late event-server error from a straggler callback; return
    // it so the caller can fold it into the in-flight transaction's result.
    return executor_states_->gc_executor_context(block_id);
  }
  return SystemStatus<void>{};
}

} // namespace hogd
