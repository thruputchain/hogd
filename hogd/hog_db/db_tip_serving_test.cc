// get_db_tip serving tests. The tip is keyed on the height the caller opened
// its block with, never on per-block snapshot state, so the read cannot race
// the block's own creation -- the scheduler opens executor blocks
// concurrently with dbsched_create_snapshot -- and a commit mid-publication
// suspends the reader instead of parking its worker.
//
// Block ids here are deliberately unrelated to heights: nothing in the
// serving path may assume they coincide.

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <utility>

#include "consensus.hh"
#include "rpc_types.hh"
#include "types.hh"

#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/status.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/rpc_context.h"
#include "hogd/hog_db/rpc_from_exec.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db.h"
#include "hogd/ramdb/db_status.h"
#include "x23/tests/death_test.h"

namespace hogd {
namespace {

constexpr std::size_t kTestRamBytes = 64UL * 1024 * 1024;

HogDbDAO
make_dao()
{
  ErrnoStatus<Directory> dir = Directory::open_temporary();
  CHECK(dir.has_value());
  DBStatus<std::unique_ptr<Database>> db =
      Database::open(dir->get_path(),
                     Database::estimate_heap_size(kTestRamBytes), 0);
  CHECK(db.has_value());
  return HogDbDAO(RAMDB(std::move(*db)));
}

class DbTipServingTest : public ::testing::Test {
protected:
  DbTipServingTest() : ctx_(make_dao(), nullptr), exec_(ctx_) {}

  // CHECKs rather than ASSERTs so it holds on non-test threads too.
  void commit_tip(BlockTXID id, BlockHeight height)
  {
    ConsensusValue value{};
    value.proposal_header.block_height = height;
    CHECK(ctx_.update_dbtip(id, value, StorageLongHash{}).has_value());
  }

  RPCContext ctx_;
  HogDbExecutorRpc exec_;
};

// The core of height-keyed serving: no snapshot has been created for the
// requesting block -- as when the executor's block open outruns
// dbsched_create_snapshot -- and the tip still serves.
TEST_F(DbTipServingTest, ServedWithoutAnyBlockSnapshot)
{
  commit_tip(BlockTXID{700}, 5);

  auto res = exec_.get_db_tip(BlockID{12345}, 6)();
  ASSERT_EQ(res.error(), RPCError::kRPCNone);
  EXPECT_EQ(res.db_tip().id, 700U);
  EXPECT_EQ(res.db_tip().value.proposal_header.block_height, 5);
}

// A block whose slot the chain has already filled (a sibling committed at
// its height), or that sits even further back, is dead: refused, never
// waited for.
TEST_F(DbTipServingTest, RefusedOnceChainMovesPast)
{
  commit_tip(BlockTXID{700}, 5);

  EXPECT_EQ(exec_.get_db_tip(BlockID{12345}, 5)().error(),
            RPCError::kRPCBadBlockID);
  EXPECT_EQ(exec_.get_db_tip(BlockID{12345}, 3)().error(),
            RPCError::kRPCBadBlockID);
}

// A height whose parent never committed is refused promptly rather than
// waited on: with no commit in flight there is nothing to wait for, and a
// block created-then-destroyed before the request arrived must not hang the
// reader.
TEST_F(DbTipServingTest, FutureHeightRefusedNotWaited)
{
  commit_tip(BlockTXID{700}, 5);

  EXPECT_EQ(exec_.get_db_tip(BlockID{12345}, 9)().error(),
            RPCError::kRPCBadBlockID);
}

// Loading a tip for the committed block itself is a caller bug (a view
// opened on the tip's own id); refused server-side to match the
// DatabaseProxy's client-side check.
TEST_F(DbTipServingTest, SelfTipRefused)
{
  commit_tip(BlockTXID{700}, 5);

  EXPECT_EQ(exec_.get_db_tip(BlockID{700}, 6)().error(),
            RPCError::kRPCBadBlockID);
}

// The wait machinery: a reader asking for the tip an in-flight commit is
// about to install suspends through the publication window and serves the
// post-commit tip -- neither the pre-commit tip nor a refusal.
TEST_F(DbTipServingTest, WaitsOutCommitPublication)
{
  commit_tip(BlockTXID{700}, 5);

  auto publication_guard =
      std::make_unique<RPCContext::CommitPublicationGuard>(ctx_,
                                                           BlockTXID{701});
  std::thread releaser([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    // Production's ordering: the tip advances inside the publication window,
    // then the window closes.
    commit_tip(BlockTXID{701}, 6);
    publication_guard.reset(); // finish_commit_publication
  });

  auto res = exec_.get_db_tip(BlockID{999}, 7)();
  releaser.join();

  ASSERT_EQ(res.error(), RPCError::kRPCNone);
  EXPECT_EQ(res.db_tip().id, 701U);
  EXPECT_EQ(res.db_tip().value.proposal_header.block_height, 6);
}

// Adversarial pin for the wake protocol. CoroFutex::wait(old) holds the
// waiter-list mutex from its generation compare through the coroutine's
// registration, and every generation mutation takes the same mutex, so a
// publication cannot finish between a reader's check and its suspension --
// and the reader loads the generation before the publishing flag, so a
// publication completing between the two returns the wait immediately.
// Hammer both windows with no sleeps: a missed wake is a reader suspended
// with no one left to wake it, which shows up here as a hang.
TEST_F(DbTipServingTest, NoWakeIsMissedUnderPublicationChurn)
{
  BlockHeight height = 0;
  commit_tip(BlockTXID{1}, height);

  for (int round = 0; round < 300; ++round) {
    const BlockTXID committer{static_cast<BlockTXID>(round) + 2};
    auto publication_guard =
        std::make_unique<RPCContext::CommitPublicationGuard>(ctx_, committer);
    std::thread releaser([&] {
      commit_tip(committer, height + 1);
      publication_guard.reset();
    });

    // Asks for the tip the in-flight commit installs; every interleaving of
    // the two threads must end in a served tip, never a suspended orphan.
    auto res = exec_.get_db_tip(BlockID{99999}, height + 2)();
    releaser.join();
    ASSERT_EQ(res.error(), RPCError::kRPCNone) << "round " << round;
    ++height;
  }
}

// The other side of the wake: the commit that finishes publication fills the
// waiter's own slot, so the woken reader must refuse rather than serve.
TEST_F(DbTipServingTest, WokenReaderRefusesWhenItsSlotWasTaken)
{
  commit_tip(BlockTXID{700}, 5);

  auto publication_guard =
      std::make_unique<RPCContext::CommitPublicationGuard>(ctx_,
                                                           BlockTXID{701});
  std::thread releaser([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    commit_tip(BlockTXID{701}, 6);
    publication_guard.reset();
  });

  // Asks for height 6 -- the very height the in-flight commit takes.
  auto res = exec_.get_db_tip(BlockID{999}, 6)();
  releaser.join();

  EXPECT_EQ(res.error(), RPCError::kRPCBadBlockID);
}

// A tip write that fails once the tip is published must stop the process
// rather than leave a published tip that is not durable.
TEST(DbTipServingDeathTest, FailedTipWriteStops)
{
  ErrnoStatus<Directory> dir = Directory::open_temporary();
  ASSERT_TRUE(dir.has_value());
  X23_EXPECT_DEATH(
      {
        DBStatus<std::unique_ptr<Database>> db =
            Database::open(dir->get_path(),
                           Database::estimate_heap_size(kTestRamBytes), 0,
                           /*log_file_size_threshold=*/0);
        if (!db.has_value())
          std::_Exit(0);
        RPCContext ctx(HogDbDAO(RAMDB(std::move(*db))), nullptr);
        // The log writer commits, then fails to start 1.log over this.
        if (!Directory::open(dir->get_path() + "/1.log").has_value() ||
            !ctx.get_db().write_dbtip(DbTip{}).has_value())
          std::_Exit(0);
        std::ignore = ctx.get_db().commit();
        if (ctx.get_db().commit().has_value())
          std::_Exit(0);

        ConsensusValue value{};
        value.proposal_header.block_height = 0;
        HogDbStatus<void> ret =
            ctx.update_dbtip(BlockTXID{1}, value, StorageLongHash{});
        std::_Exit(ret.has_value() ? 0 : 1);
      },
      "published tip is not durable");
}

} // namespace
} // namespace hogd
