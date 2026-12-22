#include "hogd/hog_db/recover_to_height.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

#include "hogd/base/log.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db.h"
#include "hogd/ramdb/db_status.h"
#include "rpc_types.hh"
#include "types.hh"

namespace hogd {

namespace {

// committed_height returns the height of the last block that db holds, or -1
// if db holds no block. It closes db.
std::optional<BlockHeight>
committed_height(std::unique_ptr<Database> db)
{
  HogDbDAO dao(RAMDB(std::move(db)));
  HogDbStatus<DbTip> tip = dao.read_dbtip();
  if (tip)
    return tip->value.proposal_header.block_height;
  if (tip.error().code() == HogDbCode::kNotFound)
    return BlockHeight{-1};
  critical("failed to read DbTip: {}", tip.error());
  return std::nullopt;
}

} // namespace

bool
recover_to_height(std::string_view path, std::size_t ram_bytes,
                  BlockHeight height)
{
  if (height < 0) {
    critical("cannot recover to negative height {}", height);
    return false;
  }

  DBStatus<std::uint64_t> next_lsn = Database::check(path, ram_bytes);
  if (!next_lsn) {
    critical("database check failed: path '{}', {}", path, next_lsn.error());
    return false;
  }
  DBStatus<std::unique_ptr<Database>> db =
      Database::open_lsn(path, *next_lsn, ram_bytes);
  if (!db) {
    critical("could not open database: path '{}', {}", path, db.error());
    return false;
  }
  std::optional<BlockHeight> tip = committed_height(std::move(*db));
  if (!tip)
    return false;

  if (*tip < height) {
    critical("cannot recover to height {}: the database is at height {}",
             height, *tip);
    return false;
  }
  if (*tip == height) {
    info("database is already at height {}; nothing to recover", height);
    return true;
  }
  // Block h is the commit with LSN h (see HogDbSchedRpc::commit_block).
  if (*next_lsn != static_cast<std::uint64_t>(*tip) + 1) {
    critical("cannot recover to height {}: the database holds {} commits but "
             "is at height {}",
             height, *next_lsn, *tip);
    return false;
  }

  info("recovering database from height {} to height {}", *tip, height);
  db = Database::open_truncate(path, static_cast<std::uint64_t>(height) + 1,
                               ram_bytes);
  if (!db) {
    critical("could not recover database to height {}: {}. Only the "
             "newest {} block(s) can always be backed out; resync the node "
             "instead.",
             height, db.error(), kRecoverableBlocks);
    return false;
  }
  std::optional<BlockHeight> recovered = committed_height(std::move(*db));
  if (!recovered)
    return false;
  if (*recovered != height) {
    critical("recovered database is at height {}, not height {}", *recovered,
             height);
    return false;
  }
  info("recovered database to height {}", height);
  return true;
}

} // namespace hogd
