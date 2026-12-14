#include "hogd/hog_exec/interface/rpc_from_coord.h"

#include <cassert>
#include <limits>
#include <memory>
#include <utility>

#include "exec_result.hh"
#include "exec_sched.hh"
#include "hogd/base/log.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/execution_mode.h"
#include "hogd/hog_exec/interface/executor_context.h"
#include "hogd/hog_exec/interface/executor_state_manager.h"
#include "rpc_types.hh"
#include "transaction.hh"
#include "x23/async.h"

namespace hogd {

x23::MaybeAsync<ExecutorMempoolRpc::ContextStatus>
ExecutorMempoolRpc::try_get_context(BlockID block_id, ExecutionMode mode)
{
  if (!initialize_check()) [[unlikely]] {
    warn("ExecutorMempoolRpc: accessing context before initialization");
    return ContextStatus{nullptr};
  }

  using Outcome = ExecutorStateManager::CachedContextLookup::Outcome;
  const auto cached = executor_states_->find_cached_executor_context(block_id);
  if (cached.outcome == Outcome::kMiss) [[unlikely]] {
    // The waiting lookup starts inside the coroutine that awaits it.
    return try_get_context_slow(block_id, mode);
  }
  return check_context_mode(block_id, mode, cached.ctx);
}

x23::MaybeAsync<ExecutorMempoolRpc::ContextStatus>
ExecutorMempoolRpc::check_context_mode(BlockID block_id, ExecutionMode mode,
                                       PerThreadARC<ExecutorContext> *ctx)
{
  if (!ctx) {
    return ContextStatus{nullptr};
  }
  if (ctx->get().mode() != mode) [[unlikely]] {
    warn("Expected executor context for block {} to be in {} mode, but found "
         "in {} mode",
         block_id, mode, ctx->get().mode());
    return release_mismatched_context(block_id, ctx);
  }
  return ContextStatus{ctx};
}

x23::Async<ExecutorMempoolRpc::ContextStatus>
ExecutorMempoolRpc::try_get_context_slow(BlockID block_id, ExecutionMode mode)
{
  auto *ctx = co_await executor_states_->get_executor_context(block_id);
  co_return co_await check_context_mode(block_id, mode, ctx);
}

x23::Async<ExecutorMempoolRpc::ContextStatus>
ExecutorMempoolRpc::release_mismatched_context(
    BlockID block_id, PerThreadARC<ExecutorContext> *ctx)
{
  if (auto rel = co_await release_context(block_id, ctx); !rel.has_value())
      [[unlikely]] {
    co_return rel.error();
  }
  co_return nullptr;
}

x23::Async<ExecProposeResult>
ExecutorMempoolRpc::executorsched_propose_transaction(
    BlockID block_id, SignedTransaction signed_tx)
{
  auto ctx_status =
      co_await try_get_context(block_id, ExecutionMode::kProposing);
  if (!ctx_status.has_value()) [[unlikely]] {
    co_return ExecProposeResult(ExecResult::ExecResultUnrecoverable);
  }
  auto *ctx = *ctx_status;
  if (!ctx) {
    co_return ExecProposeResult(ExecResult::ExecResultSystemError);
  }

  auto r = co_await ctx->get().propose_transaction(std::move(signed_tx),
                                                   allocate_tx_ids(1));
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
  auto ctx_status =
      co_await try_get_context(block_id, ExecutionMode::kValidating);
  if (!ctx_status.has_value()) [[unlikely]] {
    co_return ExecResult::ExecResultUnrecoverable;
  }
  auto *ctx = *ctx_status;
  if (!ctx) {
    co_return ExecResult::ExecResultSystemError;
  }

  auto r = co_await ctx->get().validate_transaction(std::move(proposed_tx),
                                                    allocate_tx_ids(1));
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
  auto ctx_status =
      co_await try_get_context(block_id, ExecutionMode::kProposing);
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
  auto r = co_await ctx->get().propose_transaction_batch(std::move(signed_txs),
                                                         first_tx_id);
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
  auto ctx_status =
      co_await try_get_context(block_id, ExecutionMode::kValidating);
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
  auto r =
      co_await ctx->get().validate_transaction_batch(std::move(proposed_txs),
                                                     first_tx_id);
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
  if (!initialize_check()) [[unlikely]] {
    co_return ExecResult::ExecResultSystemError;
  }
  co_return co_await executor_states_->open_proposal(id, block_execution);
}

x23::Async<ExecResult>
ExecutorMempoolRpc::executorsched_open_validation_block(
    BlockID id, BlockExecutionContext block_execution)
{
  if (!initialize_check()) [[unlikely]] {
    co_return ExecResult::ExecResultSystemError;
  }
  co_return co_await executor_states_->open_validation(id, block_execution);
}

x23::Async<ExecResult>
ExecutorMempoolRpc::executorsched_finish_block(BlockID id)
{
  if (!initialize_check()) [[unlikely]] {
    co_return ExecResult::ExecResultSystemError;
  }
  co_return co_await executor_states_->remove_block(id);
}

TransactionID
ExecutorMempoolRpc::allocate_tx_ids(uint32_t count)
{
  uint64_t base = tx_id_allocator_->allocate(base_alloc_pool_, count);
  CHECK(base + count <= uint64_t{1} << 48); // another executor's id block
  return TransactionID{base + (uint64_t{self_executor_id_} << 48)};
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
