#include "hogd/hog_db/rpc_from_auth.h"

#include <utility>

#include "address_auth.hh"
#include "auth_rpc.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/status.h"
#include "rpc_types.hh"
#include "types.hh"

namespace hogd {

BlockHeight
HogDbAuthRpc::get_expected_query_height()
{
  // We want to make sure we don't answer stale queries incorrectly.
  return ctx_.get_height_threadsafe();
}

DBAuthResult
HogDbAuthRpc::authdb_get_auth_data(BlockHeight height, ContractAddress address)
{
  if (height != get_expected_query_height()) {
    info("Auth data is stale at height {}, expected height {}, returning stale "
         "block height error",
         height, get_expected_query_height());
    return DBAuthResult(DBAuthError::kDBAuthStaleBlockHeight);
  }

  HogDbDAO &db = ctx_.get_db();
  HogDbStatus<AddressAuthData> status = db.read_address_auth_data(address);
  if (!status.has_value()) {
    if (status.error().code() == HogDbCode::kNotFound) {
      return DBAuthResult(DBAuthError::kDBAuthNotFound);
    }
    return DBAuthResult(DBAuthError::kDBAuthInternal);
  }

  // The height check above is against current_committed_height_, which the
  // scheduler advances only after BlockTX::commit() has applied the block to
  // the live DAO. In that window the row read here can already belong to
  // height+1, even though the query was accepted for [height]. Reject rather
  // than return a not-yet-published auth row (issue #1725).
  if (status->last_written_height > height) {
    return DBAuthResult(DBAuthError::kDBAuthStaleBlockHeight);
  }

  DBAuthResult result(DBAuthError::kDBAuthSuccess);
  result.auth_data() = std::move(*status);
  return result;
}

DBAuthResultBatch
HogDbAuthRpc::snapshot_auth_rows(BlockID parent,
                                 const ContractAddressBatch &addresses)
{
  auto view = ctx_.closed_view(parent);
  if (!view)
    return {};
  DBAuthResultBatch result;
  result.reserve(addresses.size());
  for (const auto &address : addresses) {
    auto row = view->db->read_address_auth_data(address);
    if (!row) {
      result.emplace_back(row.error() == HogDbCode::kNotFound
                              ? DBAuthError::kDBAuthNotFound
                              : DBAuthError::kDBAuthInternal);
    }
    else if (row->last_written_height < 0 ||
             row->last_written_height > view->height) {
      result.emplace_back(DBAuthError::kDBAuthStaleBlockHeight);
    }
    else {
      result.emplace_back(DBAuthError::kDBAuthSuccess);
      result.back().auth_data() = std::move(*row);
    }
  }
  if (ctx_.is_snapshot_read_stale(parent))
    return {};
  return result;
}

DBAuthResultBatch
HogDbAuthRpc::authdb_get_auth_data_batch(BlockHeight height,
                                         const ContractAddressBatch &addresses)
{
  DBAuthResultBatch result;
  result.reserve(addresses.size());

  if (height != get_expected_query_height()) {
    for (size_t i = 0; i < addresses.size(); i++) {
      result.emplace_back(DBAuthError::kDBAuthStaleBlockHeight);
    }
    return result;
  }

  auto &db = ctx_.get_db();
  for (const ContractAddress &address : addresses) {
    result.emplace_back(DBAuthError::kDBAuthSuccess);
    HogDbStatus<AddressAuthData> status = db.read_address_auth_data(address);
    if (!status.has_value()) {
      if (status.error().code() == HogDbCode::kNotFound) {
        result.back().error(DBAuthError::kDBAuthNotFound);
        continue;
      }
      result.back().error(DBAuthError::kDBAuthInternal);
      continue;
    }
    // Reject any row already written by a height newer than the accepted query
    // height; see authdb_get_auth_data above and issue #1725.
    if (status->last_written_height > height) {
      result.back().error(DBAuthError::kDBAuthStaleBlockHeight);
      continue;
    }
    result.back().auth_data() = std::move(*status);
  }
  return result;
}

} // namespace hogd
