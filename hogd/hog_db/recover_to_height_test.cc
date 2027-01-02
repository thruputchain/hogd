#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <utility>

#include "hogd/base/io.h"
#include "hogd/base/status.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/ramdb_test_support.h"
#include "hogd/hog_db/recover_to_height.h"
#include "hogd/hog_db/rust_ramdb.h"
#include "hogd/hog_db/status.h"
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

class RecoverToHeightTest : public testing::TestWithParam<RamdbBackend> {
protected:
  void SetUp() override
  {
    ErrnoStatus<Directory> dir = Directory::open_temporary();
    ASSERT_TRUE(dir.has_value());
    dir_ = std::move(*dir);
  }

  void TearDown() override
  {
    if (!dir_.get_path().empty())
      std::filesystem::remove_all(dir_.get_path());
  }

  HogDbDAO open_dao()
  {
    return HogDbDAO(TestRamdb::open(dir_.get_path(), kHeapSize, GetParam()));
  }

  // commit_blocks commits the blocks at heights first to last in one ramdb
  // commit each, as commit_block does. With snapshot_height, the commit of
  // that block also starts a snapshot.
  void commit_blocks(BlockHeight first, BlockHeight last, BlockTXID id_base,
                     std::optional<BlockHeight> snapshot_height = std::nullopt)
  {
    HogDbDAO dao = open_dao();
    for (BlockHeight h = first; h <= last; ++h) {
      DbTip tip{};
      tip.id = id_base + h;
      tip.value.proposal_header.block_height = h;
      ASSERT_TRUE(
          dao.write_address_balance(make_address(1), tip.id).has_value());
      ASSERT_TRUE(dao.write_dbtip(tip).has_value());
      HogDbStatus<std::uint64_t> lsn =
          h == snapshot_height ? dao.commit_and_snapshot() : dao.commit();
      ASSERT_TRUE(lsn.has_value());
      ASSERT_EQ(*lsn, static_cast<std::uint64_t>(h) + 1);
    }
  }

  // Reopen normally and check that state and tip came from the same block.
  void expect_block(BlockTXID id_base, BlockHeight height)
  {
    HogDbDAO dao = open_dao();
    auto tip = dao.read_dbtip();
    ASSERT_TRUE(tip.has_value());
    EXPECT_EQ(tip->value.proposal_header.block_height, height);
    EXPECT_EQ(tip->id, id_base + height);
    auto balance = dao.read_address_balance(make_address(1));
    ASSERT_TRUE(balance.has_value());
    EXPECT_EQ(*balance, id_base + height);
  }

  bool recover(BlockHeight height)
  {
    return recover_to_height(dir_.get_path(), kHeapSize, height, GetParam());
  }

  Directory dir_;
};

} // namespace

TEST_P(RecoverToHeightTest, NewBlocksReplaceTheRecoveredOnes)
{
  commit_blocks(0, 3, kBeforeRecoveryBlock);
  ASSERT_TRUE(recover(1));
  expect_block(kBeforeRecoveryBlock, 1);

  commit_blocks(2, 3, kAfterRecoveryBlock);
  expect_block(kAfterRecoveryBlock, 3);
}

TEST_P(RecoverToHeightTest, RecoverBelowSnapshot)
{
  commit_blocks(0, 3, kBeforeRecoveryBlock, /*snapshot_height=*/2);
  ASSERT_TRUE(recover(1));
  expect_block(kBeforeRecoveryBlock, 1);

  commit_blocks(2, 3, kAfterRecoveryBlock);
  expect_block(kAfterRecoveryBlock, 3);
}

TEST_P(RecoverToHeightTest, RecoverToGenesis)
{
  commit_blocks(0, 3, kBeforeRecoveryBlock);
  ASSERT_TRUE(recover(0));
  expect_block(kBeforeRecoveryBlock, 0);
}

TEST_P(RecoverToHeightTest, RecoverToTipChangesNothing)
{
  commit_blocks(0, 3, kBeforeRecoveryBlock);
  ASSERT_TRUE(recover(3));
  expect_block(kBeforeRecoveryBlock, 3);
}

TEST_P(RecoverToHeightTest, FailsAboveTip)
{
  commit_blocks(0, 3, kBeforeRecoveryBlock);
  EXPECT_FALSE(recover(4));
  expect_block(kBeforeRecoveryBlock, 3);
}

TEST_P(RecoverToHeightTest, FailsOnFreshDatabase)
{
  EXPECT_FALSE(recover(0));
}

// A commit that is not a block breaks the map from height to LSN, so the
// recovery must refuse before it deletes anything.
TEST_P(RecoverToHeightTest, FailsWithoutDeletingIfCommitsDoNotMatchHeights)
{
  commit_blocks(0, 3, kBeforeRecoveryBlock);
  std::uint64_t extra_lsn;
  {
    HogDbDAO dao = open_dao();
    auto lsn = dao.commit();
    ASSERT_TRUE(lsn.has_value());
    extra_lsn = *lsn;
  }
  EXPECT_FALSE(recover(1));
  auto lsn = RAMDB::verify(dir_.get_path(), kHeapSize, GetParam());
  ASSERT_TRUE(lsn.has_value());
  EXPECT_EQ(*lsn, extra_lsn);
  expect_block(kBeforeRecoveryBlock, 3);
}

INSTANTIATE_TEST_SUITE_P(Backends, RecoverToHeightTest,
                         testing::ValuesIn(TestRamdb::kBackends),
                         TestRamdb::param_name);

} // namespace hogd
