#pragma once

#include <string_view>
#include <utility>

#include "hogd/base/log.h"
#include "hogd/hog_indexer/db.h"
#include "hogd/hog_indexer/recent_tx_failure_cache.h"
#include "hogd/hog_indexer/status.h"
#include "hogd/version.h"
#include "indexer.hh"
#include "network.hh"
#include "transaction.hh"
#include "x23/async.h"

namespace hogd {

class IndexerBlockExplorerRpc {
public:
  using rpc_service = IndexerBlockExplorer1;

  IndexerBlockExplorerRpc(IndexDB &db, RecentTxFailureCache &failure_cache)
    : db_(db), failure_cache_(failure_cache)
  {}

  static IndexerBlockExplorerIntroOutcome
  indexer_block_explorer_intro(ProtocolCommit protocol)
  {
    if (protocol != version::kHogdProtocol()) {
      return IndexerBlockExplorerIntroOutcome::IntroMismatchedProtocol;
    }
    return IndexerBlockExplorerIntroOutcome::IntroSuccess;
  }

  TxInfoResult get_transaction_info(const TransactionHash &tx_hash)
  {
    const IndexerStatus<IndexDB::TxRecord> status = db_.get_tx_record(tx_hash);
    if (!status) {
      // No committed record: fall back to the short-lived failure cache so a
      // client can learn why a recently rejected tx never landed. Committed
      // records always win (checked first) -- a conflicted-then-retried tx
      // reports TxInfoFound.
      if (auto diag = failure_cache_.lookup(tx_hash)) {
        TxInfoResult ret(TxInfoOutcome::TxInfoRecentFailure);
        ret.recent_failure() = *diag;
        return ret;
      }
      return TxInfoResult(TxInfoOutcome::TxInfoNotFound);
    }
    const TxInfo info{.height = status->height,
                      .tx = status->tx,
                      .events = status->events};
    TxInfoResult ret(TxInfoOutcome::TxInfoFound);
    ret.info() = info;
    return ret;
  }

  BlockLookupResult get_block_by_height(BlockHeight height)
  {
    auto status = db_.get_block_by_height(height);
    if (!status) {
      if (status.error().code() == IndexerErrorCode::kQueryNotSupported) {
        return BlockLookupResult(BlockLookupOutcome::BlockQueryNotSupported);
      }
      if (status.error().code() == IndexerErrorCode::kDBNotOpen ||
          status.error().code() == IndexerErrorCode::kQueryNotReady) {
        return BlockLookupResult(BlockLookupOutcome::BlockNotReady);
      }
      error("indexer get_block_by_height failed: {}", status.error());
      return BlockLookupResult(BlockLookupOutcome::BlockInternalFailure);
    }
    if (!*status) {
      return BlockLookupResult(BlockLookupOutcome::BlockNotFound);
    }
    BlockLookupResult result(BlockLookupOutcome::BlockFound);
    result.block() = std::move(**status);
    return result;
  }

  EventPageResult get_events(const EventQuery &query)
  {
    auto status = db_.get_events(query);
    if (!status) {
      return query_failure<EventPageResult>("get_events", status.error());
    }
    EventPageResult ret(IndexerQueryOutcome::IndexerQueryOk);
    ret.page() = std::move(*status);
    return ret;
  }

  TransactionPageResult get_transactions(const TransactionQuery &query)
  {
    auto status = db_.get_transactions(query);
    if (!status) {
      return query_failure<TransactionPageResult>("get_transactions",
                                                  status.error());
    }
    TransactionPageResult ret(IndexerQueryOutcome::IndexerQueryOk);
    ret.page() = std::move(*status);
    return ret;
  }

  TransactionRefPageResult
  get_transactions_by_address(const AddressTransactionQuery &query)
  {
    auto status = db_.get_transactions_by_address(query);
    if (!status) {
      return query_failure<TransactionRefPageResult>(
          "get_transactions_by_address", status.error());
    }
    TransactionRefPageResult ret(IndexerQueryOutcome::IndexerQueryOk);
    ret.page() = std::move(*status);
    return ret;
  }

  TransactionRefPageResult
  get_transactions_by_block(const BlockTransactionQuery &query)
  {
    auto status = db_.get_transactions_by_block(query);
    if (!status) {
      return query_failure<TransactionRefPageResult>(
          "get_transactions_by_block", status.error());
    }
    TransactionRefPageResult ret(IndexerQueryOutcome::IndexerQueryOk);
    ret.page() = std::move(*status);
    return ret;
  }

private:
  // query_failure maps a db-level error onto a page-query result union so a
  // broken or not-yet-open index is distinguishable from an empty result set.
  // Cursor failures and unavailable continuation history have distinct
  // outcomes. Startup/catch-up remains NotReady; storage failures remain
  // InternalFailure. None of these outcomes is successful exhaustion.
  template<typename Result>
  static Result query_failure(std::string_view rpc, const IndexerError &err)
  {
    if (err.code() == IndexerErrorCode::kQueryNotSupported) {
      return Result(IndexerQueryOutcome::IndexerQueryNotSupported);
    }
    if (err.code() == IndexerErrorCode::kInvalidCursor) {
      return Result(IndexerQueryOutcome::IndexerQueryInvalidCursor);
    }
    if (err.code() == IndexerErrorCode::kHistoryUnavailable) {
      return Result(IndexerQueryOutcome::IndexerQueryHistoryUnavailable);
    }
    if (err.code() == IndexerErrorCode::kDBNotOpen ||
        err.code() == IndexerErrorCode::kQueryNotReady) {
      // Expected during startup or projection catch-up. Do not emit an error
      // for each public request.
      debug("indexer {} query not ready: {}", rpc, err.error_code().message());
      return Result(IndexerQueryOutcome::IndexerQueryNotReady);
    }
    error("indexer {} query failed: {}", rpc, err.error_code().message());
    return Result(IndexerQueryOutcome::IndexerQueryInternalFailure);
  }

  IndexDB &db_;
  RecentTxFailureCache &failure_cache_;
};
static_assert(
    is_IndexerBlockExplorer1<IndexerBlockExplorerRpc *, x23::MaybeAsync>);

} // namespace hogd
