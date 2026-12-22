#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <optional>
#include <utility>

#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/status.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/recover_to_height.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db.h"
#include "hogd/ramdb/db_status.h"
#include "rpc_types.hh"
#include "types.hh"

namespace hogd {

namespace {

constexpr std::size_t kHeapSize = 1_GiB;

// kBeforeRecoveryBlock and kAfterRecoveryBlock mark the DbTip id of a block
// committed before and after the recovery, so a test can tell the two blocks at
// one height apart.
constexpr BlockTXID kBeforeRecoveryBlock = 100;
constexpr BlockTXID kAfterRecoveryBlock = 200;

class RecoverToHeightTest : public testing::Test {
protected:
  void SetUp() override
  {
    ErrnoStatus<Directory> dir = Directory::open_temporary();
    ASSERT_TRUE(dir.has_value());
    dir_ = std::move(*dir);
  }

  std::unique_ptr<Database> open_db()
  {
    DBStatus<std::unique_ptr<Database>> db =
        Database::open(dir_.get_path(), kHeapSize, 0);
    CHECK(db.has_value());
    return std::move(*db);
  }

  HogDbDAO open_dao() { return HogDbDAO(RAMDB(open_db())); }

  // commit_blocks commits the blocks at heights first to last in one ramdb
  // commit each, as commit_block does. With snapshot_height, the commit of
  // that block also starts a snapshot.
  void commit_blocks(BlockHeight first, BlockHeight last, BlockTXID id_base,
                     std::optional<BlockHeight> snapshot_height = std::nullopt)
  {
    std::unique_ptr<Database> db = open_db();
    Database &ramdb = *db;
    HogDbDAO dao(RAMDB(std::move(db)));
    for (BlockHeight h = first; h <= last; ++h) {
      DbTip tip{};
      tip.id = id_base + h;
      tip.value.proposal_header.block_height = h;
      ASSERT_TRUE(dao.write_dbtip(tip).has_value());
      if (h == snapshot_height) {
        ASSERT_TRUE(ramdb.sync_and_snapshot(0).has_value());
      }
      else {
        ASSERT_TRUE(dao.commit().has_value());
      }
    }
  }

  // tip_id returns the id of the DbTip that a normal open recovers.
  BlockTXID tip_id()
  {
    HogDbDAO dao = open_dao();
    HogDbStatus<DbTip> tip = dao.read_dbtip();
    CHECK(tip.has_value());
    return tip->id;
  }

  bool recover(BlockHeight height)
  {
    return recover_to_height(dir_.get_path(), kHeapSize, height);
  }

  Directory dir_;
};

} // namespace

TEST_F(RecoverToHeightTest, NewBlocksReplaceTheRecoveredOnes)
{
  commit_blocks(0, 3, kBeforeRecoveryBlock);
  ASSERT_TRUE(recover(1));
  EXPECT_EQ(tip_id(), kBeforeRecoveryBlock + 1);

  commit_blocks(2, 3, kAfterRecoveryBlock);
  EXPECT_EQ(tip_id(), kAfterRecoveryBlock + 3);
}

TEST_F(RecoverToHeightTest, RecoverBelowSnapshot)
{
  commit_blocks(0, 3, kBeforeRecoveryBlock, /*snapshot_height=*/2);
  ASSERT_TRUE(recover(1));
  EXPECT_EQ(tip_id(), kBeforeRecoveryBlock + 1);

  commit_blocks(2, 3, kAfterRecoveryBlock);
  EXPECT_EQ(tip_id(), kAfterRecoveryBlock + 3);
}

TEST_F(RecoverToHeightTest, RecoverToGenesis)
{
  commit_blocks(0, 3, kBeforeRecoveryBlock);
  ASSERT_TRUE(recover(0));
  EXPECT_EQ(tip_id(), kBeforeRecoveryBlock);
}

TEST_F(RecoverToHeightTest, RecoverToTipChangesNothing)
{
  commit_blocks(0, 3, kBeforeRecoveryBlock);
  ASSERT_TRUE(recover(3));
  EXPECT_EQ(tip_id(), kBeforeRecoveryBlock + 3);
}

TEST_F(RecoverToHeightTest, FailsAboveTip)
{
  commit_blocks(0, 3, kBeforeRecoveryBlock);
  EXPECT_FALSE(recover(4));
  EXPECT_EQ(tip_id(), kBeforeRecoveryBlock + 3);
}

TEST_F(RecoverToHeightTest, FailsOnFreshDatabase)
{
  EXPECT_FALSE(recover(0));
}

// A commit that is not a block breaks the map from height to LSN, so the
// recovery must refuse before it deletes anything.
TEST_F(RecoverToHeightTest, FailsWithoutDeletingIfCommitsDoNotMatchHeights)
{
  commit_blocks(0, 3, kBeforeRecoveryBlock);
  {
    HogDbDAO dao = open_dao();
    ASSERT_TRUE(dao.commit().has_value());
  }
  EXPECT_FALSE(recover(1));
  EXPECT_EQ(tip_id(), kBeforeRecoveryBlock + 3);
}

} // namespace hogd
