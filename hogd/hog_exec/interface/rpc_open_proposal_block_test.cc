#include "hogd/hog_exec/test_main.h"

#include <chrono>
#include <format>
#include <gtest/gtest.h>
#include <limits>
#include <string>
#include <utility>

#include "consensus.hh"
#include "db_sched.hh"
#include "exec_result.hh"
#include "exec_sched.hh"
#include "genesis.hh"
#include "hogd/base/coropoll.h"
#include "hogd/base/rpc_client.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/stall_watchdog.h"
#include "hogd/base/types.h"
#include "hogd/genesis/genesis_configuration.h"
#include "hogd/hog_exec/interface/executor_state_manager.h"
#include "hogd/hog_exec/interface/rpc_from_coord.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "hogd/hog_exec/runtime/test_util/hog_db_wrapper.h"
#include "hogd/hog_mempool/config_hash.h"
#include "hogd/version.h"
#include "rpc_types.hh"
#include "sched_db.hh"
#include "sched_event.hh"
#include "sched_exec.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/cleanup.h"
#include "x23/refcnt.h"
#include "x23/rpc.h"
#include "x23/sockio.h"
#include "x23/srpc.h"
#include "x23/vec.h"

namespace {
// Any consistent context will do, but it must be the same for every open of
// a given block: open_block rejects a reopen whose context disagrees.
constexpr hogd::BlockExecutionContext kTestBlockExecution{
    .block_height = 1,
    .block_timepoint = 1,
};
} // namespace

namespace hogd {

// NOLINTNEXTLINE(misc-use-internal-linkage)
class RpcOpenProposalBlockTest : public ::testing::Test {
public:
  void SetUp() override
  {
    // Start RPC server on a random port
    server_port_ = rpc_server_.start_server(0);

    // Create RPC client connected to the server
    client_ = make_srpc_multiclient<ExecutorSched1>(x23::HostPort{"localhost",
                                                                  server_port_},
                                                    false);

    db_client_ = make_srpc_multiclient<DbSched1>(
        x23::HostPort{"localhost", db_wrapper_.coord_port()}, false);

    ConsensusValue genesis_value{};
    genesis_value.proposal_header.block_height = 0;
    GenesisConfiguration genesis_configuration{
        .network_config = stock_network_config(),
        .root_contract = *load_stock_genesis_root_contract(),
        .default_wallet = native_default_wallet_hash()};
    genesis_value.proposal_header.config_hash =
        compute_config_hash(genesis_configuration);
    auto db_res =
        db_client_.dbsched_load_genesis_configuration(genesis_configuration,
                                                      genesis_value);
    ASSERT_EQ(db_res, DbSchedResult::DbSchedResultOK)
        << "Failed to load genesis configuration";
  }

  // void TearDown() override { rpc_server_.shut_down(); }

protected:
  HogdbWrapper db_wrapper_;
  EventServerWrapper event_wrapper_;

  RpcServer<ExecutorMempoolRpc> rpc_server_{default_coropoll()};
  uint16_t server_port_ = 0;

  ExecutorSched1::client<x23::RefPtr<x23::SRpcMulticlient<x23::RpcLogger>>>
      client_;
  DbSched1::client<x23::RefPtr<x23::SRpcMulticlient<x23::RpcLogger>>>
      db_client_;

  x23::Defer<> force_syscallhandler_commit_ =
      SystemCallHandler::force_commit_or_abort();

  ShardCard make_shard_card()
  {
    return ShardCard{
        .protocol = hogd::version::kHogdProtocol(),
        .upid = {},
        .block_height = 0,
        .address_for_exec =
            std::format("localhost:{}", db_wrapper_.exec_port()).c_str(),
        .address_for_sched =
            std::format("localhost:{}", db_wrapper_.coord_port()).c_str()};
  }
  EventCard make_event_card() { return event_wrapper_.make_event_card(); }
};

//
// Test that open_proposal_block returns SystemError before init().
//
TEST_F(RpcOpenProposalBlockTest, TestOpenProposalBlockBeforeInit)
{
  BlockID test_block_id = 123;

  // Call open_proposal_block before init - should fail
  auto result = client_.executorsched_open_proposal_block(test_block_id,
                                                          kTestBlockExecution);

  // Should return system error since executor is not initialized
  EXPECT_EQ(result, ExecResult::ExecResultSystemError);
}

//
// Test that open_proposal_block returns OK after init().
//
TEST_F(RpcOpenProposalBlockTest, TestOpenProposalBlockAfterInit)
{
  BlockID test_block_id = 456;

  // Create a mock IntroExecResult for initialization
  IntroExecResult exec_result{
      .exec_id = 1,
      .shards = x23::Vec<ShardCard>{make_shard_card()},
      .event = make_event_card(),
  };

  // Initialize the executor with a shard pointing to our mock database server
  rpc_server_->impl()->init(std::move(exec_result));

  // Call open_proposal_block after init - should succeed
  auto result = client_.executorsched_open_proposal_block(test_block_id,
                                                          kTestBlockExecution);

  // Should return OK since executor is now initialized
  EXPECT_EQ(result, ExecResult::ExecResultOK);
}

//
// Test open_proposal_block refcounting and finish_block behavior.
//
TEST_F(RpcOpenProposalBlockTest, TestOpenProposalBlockMultipleCalls)
{
  BlockID test_block_id = 789;

  IntroExecResult exec_result;
  exec_result.exec_id = 1;

  exec_result.shards = x23::Vec<ShardCard>{make_shard_card()};
  exec_result.event = make_event_card();

  // Initialize the executor with a shard pointing to our mock database server
  rpc_server_->impl()->init(std::move(exec_result));

  // Call open_proposal_block multiple times - should all succeed
  auto result1 = client_.executorsched_open_proposal_block(test_block_id,
                                                           kTestBlockExecution);
  auto result2 = client_.executorsched_open_proposal_block(test_block_id,
                                                           kTestBlockExecution);
  auto result3 = client_.executorsched_open_proposal_block(test_block_id,
                                                           kTestBlockExecution);

  // open corresponding db block
  // Without this, the executor's calls to lookup deployed contracts will fail
  // (with bad block id, instead of the expected "contract not found")
  auto db_res = db_client_.dbsched_create_snapshot(
      0, test_block_id, BlockExecutionMode::kBlockExecutionModeProposal);
  ASSERT_EQ(db_res, DbSchedResult::DbSchedResultOK)
      << "Failed to open db block";

  // All calls should return OK
  EXPECT_EQ(result1, ExecResult::ExecResultOK);
  EXPECT_EQ(result2, ExecResult::ExecResultOK);
  EXPECT_EQ(result3, ExecResult::ExecResultOK);

  ASSERT_EQ(client_.executorsched_finish_block(test_block_id),
            ExecResult::ExecResultOK);
  ASSERT_EQ(client_.executorsched_finish_block(test_block_id),
            ExecResult::ExecResultOK);

  // A transaction rooted at the undeployed zero address is never included:
  //   - with a non-expired uniquifier the body faults (no contract at the zero
  //     address) and is recorded as a deterministic fault;
  EXPECT_EQ(
      client_
          .executorsched_propose_transaction(
              test_block_id,
              SignedTransaction{
                  .tx = Transaction{.uniquifier = {.block_expiry_height =
                                                       std::numeric_limits<
                                                           BlockHeight>::max(),
                                                   .nonce = 1}}})
          .result(),
      ExecResult::ExecResultTxDeterministicError);

  //   - with the default {0,0} (expired) uniquifier the pre-body expiry check
  //     rejects it before the body even runs, as an
  //     ExecResultTxValidationFailure (the scheduler should not have proposed
  //     it), so it is not included
  //     (#2568).
  EXPECT_EQ(client_
                .executorsched_propose_transaction(test_block_id,
                                                   SignedTransaction{})
                .result(),
            ExecResult::ExecResultTxValidationFailure);

  client_.executorsched_finish_block(test_block_id);

  EXPECT_EQ(client_
                .executorsched_propose_transaction(test_block_id,
                                                   SignedTransaction{})
                .result(),
            ExecResult::ExecResultSystemError);
}

//
// Test open_proposal_block refcounting and finish_block behavior.
//
TEST_F(RpcOpenProposalBlockTest, TestProposeBatch)
{
  BlockID test_block_id = 789;

  IntroExecResult exec_result;
  exec_result.exec_id = 1;

  exec_result.shards = x23::Vec<ShardCard>{make_shard_card()};
  exec_result.event = make_event_card();

  // Initialize the executor with a shard pointing to our mock database server
  rpc_server_->impl()->init(std::move(exec_result));

  EXPECT_EQ(client_.executorsched_open_proposal_block(test_block_id,
                                                      kTestBlockExecution),
            ExecResult::ExecResultOK);

  SignedTransactionBatch txs = {SignedTransaction{}, SignedTransaction{},
                                SignedTransaction{}};
  auto result = client_.executorsched_propose_batch(test_block_id, txs);
  ASSERT_EQ(result.size(), 3);
  for (auto &res : result) {
    ASSERT_NE(res.result(), ExecResult::ExecResultOK);
  }

  client_.executorsched_finish_block(test_block_id);
}

//
// A block open past the stall threshold reports the whole executor, and stops
// once the block is finished.
//
TEST_F(RpcOpenProposalBlockTest, StallReportCoversTheExecutor)
{
  const BlockID test_block_id = 4242;
  rpc_server_->impl()->init(IntroExecResult{
      .exec_id = 1,
      .shards = x23::Vec<ShardCard>{make_shard_card()},
      .event = make_event_card(),
  });
  ASSERT_EQ(client_.executorsched_open_proposal_block(test_block_id,
                                                      kTestBlockExecution),
            ExecResult::ExecResultOK);
  ASSERT_EQ(client_.executorsched_open_proposal_block(test_block_id,
                                                      kTestBlockExecution),
            ExecResult::ExecResultOK);

  // Returns the report for [test_block_id] from a scan at [now], if any.
  auto block_report = [&](StallWatchdog::Clock::time_point now) {
    std::string report;
    StallWatchdog::scan_for_test(now, [&](std::string warning) {
      if (warning.starts_with(
              std::format("stall: executor block {} (proposal at height 1) "
                          "still running after ",
                          test_block_id))) {
        report = std::move(warning);
      }
    });
    return report;
  };
  const StallWatchdog::Clock::time_point start = StallWatchdog::Clock::now();
  const std::string report =
      block_report(start + ExecutorStateManager::kBlockStallThreshold +
                   std::chrono::seconds(1));
  ASSERT_FALSE(report.empty());
  for (const std::string &expected : {
           std::format("\n  blocks: {} (proposal at height 1) open ",
                       test_block_id),
           std::string(", 2 opens outstanding, 0 event emits pending"),
           std::string("\n  active_blocks_lock_: free"),
           std::string("\n  outgoing calls: hog_db "),
           std::string("; hog-event open/close 0 running, 1 finished, "),
           std::string("; hog-event emit_event 0 running, 0 finished"),
           std::string("\n  calls from the mempool: open_proposal_block 0 "
                       "running, 2 finished; "),
           std::string("; finish_block 0 running, 0 finished"),
           std::string("\n  batch and transaction calls: getting the block "
                       "context 0 running, 0 finished; "),
           std::string("\n  thread pool: "),
       }) {
    EXPECT_NE(report.find(expected), std::string::npos)
        << "missing \"" << expected << "\" in:\n"
        << report;
  }

  ASSERT_EQ(client_.executorsched_finish_block(test_block_id),
            ExecResult::ExecResultOK);
  ASSERT_EQ(client_.executorsched_finish_block(test_block_id),
            ExecResult::ExecResultOK);
  EXPECT_EQ(block_report(start +
                         4 * ExecutorStateManager::kBlockStallThreshold),
            "");
}

} // namespace hogd

int
main(int argc, char *argv[]) // NOLINT(bugprone-exception-escape)
{
  return hogd::run_hog_exec_tests(argc, argv);
}
