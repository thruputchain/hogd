// Visibility and durability boundary tests across commit/sync paths.

#include <gtest/gtest.h>
// NOLINTNEXTLINE(modernize-deprecated-headers)
#include <stdlib.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <ios>
#include <latch>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "address_auth.hh"
#include "auth_card.hh"
#include "auth_claim.hh"
#include "auth_rpc.hh"
#include "consensus.hh"
#include "db_gateway.hh"
#include "db_sched.hh"
#include "executor_to_db_rpc.hh"
#include "rpc_types.hh"
#include "storage_item.hh"
#include "types.hh"

#include "hogd/base/coropoll.h"
#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/base/xdr_util.h"
#include "hogd/hog_db/change_set.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/invoke_tx.h"
#include "hogd/hog_db/materialized_change.h"
#include "hogd/hog_db/mock_authdb_rpc.h"
#include "hogd/hog_db/recover_to_height.h"
#include "hogd/hog_db/rpc_context.h"
#include "hogd/hog_db/rpc_from_auth.h"
#include "hogd/hog_db/rpc_from_exec.h"
#include "hogd/hog_db/rpc_from_gateway.h"
#include "hogd/hog_db/rpc_from_sched.h"
#include "hogd/hog_db/rust_ramdb.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/constants.h"
#include "hogd/ramdb/db.h"
#include "hogd/rust/ramdb_ffi/bindings.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/corosync.h"
#include "x23/serialize.h"
#include "x23/tests/death_test.h"
#include "x23/vec.h"
#include "x23/x23.h"

namespace hogd {
namespace {

constexpr std::size_t kTestRamBytes = 64UL * 1024 * 1024;

ContractAddress
make_addr(uint8_t seed)
{
  ContractAddress addr{};
  addr[0] = seed;
  addr[31] = static_cast<uint8_t>(seed ^ 0x5A);
  return addr;
}

AddressAndKey
make_balance_query(ContractAddress const &addr)
{
  AddressAndKey q;
  q.address = addr;
  q.key.key_type(StorageKeyType::FreeNativeTokenBalance);
  return q;
}

AddressAndKey
make_auth_query(ContractAddress const &addr)
{
  AddressAndKey q;
  q.address = addr;
  q.key.key_type(StorageKeyType::AuthData);
  return q;
}

DbGatewayResult
decode_gateway(const DbGatewayItemsReply &reply)
{
  x23::Buf wire = x23::serialize(reply);
  DbGatewayResult result;
  x23::deserialize(&result, x23::BufViewEnd(wire));
  return result;
}

ConsensusValue
make_consensus_value(BlockHeight height)
{
  ConsensusValue v{};
  v.proposal_header.block_height = height;
  v.proposal_header.block_timepoint = static_cast<uint64_t>(height + 1) * 1000;
  v.proposal_header.network_hash[0] = 0x42;
  return v;
}

struct CommitHarness {
  RamdbBackend backend;
  std::filesystem::path dir_path;
  bool owns_dir{true};
  std::unique_ptr<RPCContext> ctx;
  std::unique_ptr<HogDbSchedRpc> sched;
  std::unique_ptr<HogDbGatewayRpc> gateway;
  std::unique_ptr<HogDbAuthRpc> auth;
  std::unique_ptr<HogDbExecutorRpc> exec;

  explicit CommitHarness(
      RamdbBackend b,
      std::optional<std::filesystem::path> existing_dir = std::nullopt)
    : backend(b)
  {
    if (existing_dir.has_value()) {
      dir_path = *existing_dir;
      owns_dir = false;
    }
    else {
      auto dir = Directory::open_temporary();
      CHECK(dir.has_value());
      dir_path = dir->get_path();
    }
    auto db = RAMDB::open(dir_path.string(),
                          Database::estimate_heap_size(kTestRamBytes), 0,
                          kDiskLogFileThreshold, backend);
    CHECK(db.has_value());
    CHECK(db->is_rust() == (backend == RamdbBackend::kRust));
    HogDbDAO dao(std::move(*db));
    auto cost_model = StorageCostModel::default_cost_model();
    CHECK(dao.write_cost_model(cost_model).has_value());
    ctx = std::make_unique<RPCContext>(std::move(dao), nullptr);
    ctx->initialize_cost_model(cost_model);
    sched = std::make_unique<HogDbSchedRpc>(*ctx);
    gateway = std::make_unique<HogDbGatewayRpc>(*ctx);
    auth = std::make_unique<HogDbAuthRpc>(*ctx);
    exec = std::make_unique<HogDbExecutorRpc>(*ctx);
  }

  // Close the open Database and RPC services cleanly while keeping dir_path
  // intact for restart/recovery verification (avoids live double-open).
  void close()
  {
    exec.reset();
    auth.reset();
    gateway.reset();
    sched.reset();
    ctx.reset();
  }

  ~CommitHarness()
  {
    close();
    if (owns_dir) {
      std::error_code ec;
      std::filesystem::remove_all(dir_path, ec);
    }
  }

  static ContractAddress treasury_addr() { return make_addr(0xFE); }

  void fund_genesis_account(ContractAddress const &acct, int128_t balance) const
  {
    CHECK(ctx->get_db().write_address_balance(acct, balance).has_value());
    AddressAuthData auth_data{};
    auth_data.last_written_height = 0;
    CHECK(ctx->get_db().write_address_auth_data(acct, auth_data).has_value());
    NativeTokenAge age{};
    age.address = acct;
    age.num_native_tokens[kNativeTokenAgeGroupToSchedule] =
        to_xdr(static_cast<uint128_t>(balance));
    age.average_ages[kNativeTokenAgeGroupToSchedule] = 0;
    CHECK(
        ctx->get_db().write_address_average_native_token_age(age).has_value());
  }

  void commit_genesis(ContractAddress const &addr,
                      int128_t initial_balance) const
  {
    fund_genesis_account(addr, initial_balance);
    fund_genesis_account(treasury_addr(), int128_t{10'000'000});

    const BlockID genesis_id = 100;
    auto btx =
        ctx->open_block_tx(genesis_id,
                           BlockExecutionMode::kBlockExecutionModeProposal);
    CHECK(btx.has_value());
    auto close_res = sched->dbsched_close_snapshot(genesis_id);
    CHECK(close_res.result() == DbSchedResult::DbSchedResultOK);
    auto commit_res =
        sched->dbsched_commit_snapshot(genesis_id, make_consensus_value(0))();
    CHECK(commit_res.result() == DbSchedResult::DbSchedResultOK);
  }

  // Open block 1 (height 1, block id 101) updating addr's balance/auth AND
  // optionally funding a brand-new address newly_funded (so BalanceLock creates
  // its height-1 native-token age row in block 1).
  BlockID prepare_block1(
      ContractAddress const &addr, int128_t add_balance,
      std::optional<ContractAddress> newly_funded = std::nullopt) const
  {
    const BlockID parent_id = 100;
    const BlockID block1_id = 101;
    auto create_res = sched->dbsched_create_snapshot(
        parent_id, block1_id,
        BlockExecutionMode::kBlockExecutionModeProposal)();
    CHECK(create_res == DbSchedResult::DbSchedResultOK);

    InvokeTX *itx = ctx->get_invoke_tx(block1_id, 1);
    CHECK_PTR(itx);
    int128_t total_out = add_balance;
    CHECK(itx->request_nnint128(make_address_balance_item_key(addr),
                                add_balance, 0)
              .has_value());
    if (newly_funded.has_value()) {
      total_out += int128_t{100'000};
      CHECK(itx->request_nnint128(make_address_balance_item_key(*newly_funded),
                                  int128_t{100'000}, 0)
                .has_value());
    }
    CHECK(itx->request_nnint128(make_address_balance_item_key(treasury_addr()),
                                -total_out, 0)
              .has_value());
    AuthDataChangeArgs auth_change{};
    auth_change.new_required_weight = Weight{1};
    CHECK(itx->request_auth_data(addr, auth_change, 0).has_value());
    CHECK(itx->sync_balance_locks().has_value());
    CHECK(itx->commit().has_value());
    ctx->close_invoke_tx(block1_id, 1, itx);

    auto close_res = sched->dbsched_close_snapshot_with_auth(block1_id);
    CHECK(close_res.closed.result() == DbSchedResult::DbSchedResultOK);
    EXPECT_EQ(close_res.accounts, ContractAddressBatch{addr});
    return block1_id;
  }
};

// Checks live visibility while commit_block() has published tip_ but sync() is
// paused.
class CommitSyncBoundaryTest : public ::testing::TestWithParam<RamdbBackend> {};

std::string
backend_param_name(const ::testing::TestParamInfo<RamdbBackend> &info)
{
  return info.param == RamdbBackend::kRust ? "Rust" : "Cpp";
}

TEST_P(CommitSyncBoundaryTest, DenseLayerPreservesDistinctKeysAndBaseMisses)
{
  CommitHarness h(GetParam());
  const auto original = make_addr(200);
  h.commit_genesis(original, 1000);
  auto &base = h.ctx->get_db();
  auto changes = std::make_shared<ChangeSet>(base, /*compute_hash=*/false);
  constexpr uint8_t kRows = 170;
  for (uint8_t i = 1; i <= kRows; ++i) {
    AddressAuthData row{};
    row.last_written_height = i;
    changes->stage_auth(
        {.address = make_addr(i), .auth_data = x23::Ptr<AddressAuthData>(row)});
  }

  HogDbDAO parent(RAMDB(base.get_ramdb(), {RAMDB::index(changes)}));
  auto empty = std::make_shared<ChangeSet>(parent, /*compute_hash=*/false);
  HogDbDAO child(RAMDB(parent.get_ramdb(), {RAMDB::index(empty)}));
  for (uint8_t i = 1; i <= kRows; ++i) {
    auto row = child.read_address_auth_data(make_addr(i));
    ASSERT_TRUE(row);
    EXPECT_EQ(row->last_written_height, i);
  }
  auto untouched = child.read_address_auth_data(original);
  ASSERT_TRUE(untouched);
  EXPECT_EQ(untouched->last_written_height, 0);
  const auto key = make_address_key(original, Prefix::kAddressAuthData);
  const auto expected = base.get_ramdb().get(key);
  ASSERT_TRUE(expected);
  auto &db = child.get_ramdb();
  const auto item = db.get(key);
  ASSERT_TRUE(item);
  EXPECT_EQ(item->type, expected->type);
  EXPECT_TRUE(std::ranges::equal(item->value, expected->value));
  EXPECT_EQ(db.get_type(key), expected->type);
  EXPECT_EQ(db.get_size(key), expected->value.size());
  const auto typed = db.get_if_type(key, expected->type);
  ASSERT_TRUE(typed);
  EXPECT_TRUE(std::ranges::equal(*typed, expected->value));
  std::vector<std::byte> copy(expected->value.size());
  ASSERT_TRUE(db.get_if_type(key, expected->type, copy));
  EXPECT_TRUE(std::ranges::equal(copy, expected->value));
  EXPECT_FALSE(db.get_if_type(key, expected->type ^ 1U, copy));
  auto missing = child.read_address_auth_data(make_addr(201));
  ASSERT_FALSE(missing);
  EXPECT_EQ(missing.error(), HogDbCode::kNotFound);
}

TEST_P(CommitSyncBoundaryTest, ParallelCloseIndexesPutsAndTombstones)
{
  CommitHarness h(GetParam());
  auto &base = h.ctx->get_db();
  WorkerPool pool(4);
  for (size_t n : {8U, 9U, 1024U, 1025U, 8193U}) {
    SCOPED_TRACE(n);
    auto writes = std::make_shared<ChangeSet>(base, /*compute_hash=*/true);
    auto keys = std::views::iota(size_t{0}, n);
    auto key = [](size_t i) {
      return make_address_key(make_address(i), Prefix::kBalance);
    };
    pool.for_each_parallel(
        keys,
        [&](size_t i) {
          writes->put(key(i), kNNInt128, int128_to_xdr_bytes(i + 1));
        },
        32);
    writes->close();
    HogDbDAO parent(RAMDB(base.get_ramdb(), {RAMDB::index(writes, pool)}));

    auto deletes = std::make_shared<ChangeSet>(parent, /*compute_hash=*/true);
    pool.for_each_parallel(
        keys,
        [&](size_t i) {
          if (i % 2 == 0)
            deletes->remove(key(i));
        },
        32);
    deletes->close();
    HogDbDAO child(RAMDB(parent.get_ramdb(), {RAMDB::index(deletes, pool)}));

    for (auto i : keys) {
      const auto address = make_address(i);
      const auto original = parent.read_address_balance(address);
      ASSERT_TRUE(original);
      EXPECT_EQ(*original, static_cast<int128_t>(i + 1));
      const auto inherited = child.read_address_balance(address);
      if (i % 2 == 0) {
        ASSERT_FALSE(inherited);
        EXPECT_EQ(inherited.error(), HogDbCode::kNotFound);
      }
      else {
        ASSERT_TRUE(inherited);
        EXPECT_EQ(*inherited, *original);
      }
    }
  }
}

TEST_P(CommitSyncBoundaryTest, EmptyAndLargeLayerValuesRetainTypeAndLength)
{
  CommitHarness h(GetParam());
  const auto original = make_addr(200);
  h.commit_genesis(original, 1000);
  auto &base = h.ctx->get_db();
  auto changes = std::make_shared<ChangeSet>(base, /*compute_hash=*/false);
  const auto empty_key = make_address_key(original, Prefix::kBalance);
  const auto large_key = make_address_key(make_addr(201), Prefix::kBalance);
  std::vector<std::byte> large(kBigItemThreshold, std::byte{0xa7});
  changes->put(empty_key, 0, std::span<const std::byte>{});
  // Staged values can exceed the backend limit before apply validates them.
  changes->put(large_key, 255, large);
  HogDbDAO view(RAMDB(base.get_ramdb(), {RAMDB::index(changes)}));
  auto &db = view.get_ramdb();
  auto empty = db.get_if_type(empty_key, 0);
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty->empty());
  EXPECT_EQ(db.get_size(empty_key), 0U);
  EXPECT_EQ(db.get_type(large_key), 255U);
  EXPECT_EQ(db.get_size(large_key), large.size());
  auto item = db.get_if_type(large_key, 255);
  ASSERT_TRUE(item);
  EXPECT_TRUE(std::ranges::equal(*item, large));
}

TEST_P(CommitSyncBoundaryTest, ClosedLayersShadowOlderWritesAndPinStorage)
{
  CommitHarness h(GetParam());
  const auto addr = make_addr(1);
  h.commit_genesis(addr, 1000);
  auto &base = h.ctx->get_db();
  AddressAuthData row{};
  row.last_written_height = 1;
  auto changes = std::make_shared<ChangeSet>(base, /*compute_hash=*/false);
  changes->stage_auth(
      {.address = addr, .auth_data = x23::Ptr<AddressAuthData>(row)});
  auto layer = RAMDB::index(changes);
  auto deleted = std::make_shared<ChangeSet>(base, /*compute_hash=*/false);
  deleted->stage_auth({.address = addr, .auth_data = nullptr});

  const auto puts = changes->snapshot_key_changes();
  const auto removals = deleted->snapshot_key_changes();
  ASSERT_EQ(puts.size(), 1U);
  EXPECT_EQ(puts.front().address, addr);
  ASSERT_TRUE(puts.front().auth_data);
  EXPECT_EQ(*puts.front().auth_data, row);
  ASSERT_EQ(removals.size(), 1U);
  EXPECT_EQ(removals.front().address, addr);
  EXPECT_FALSE(removals.front().auth_data);

  HogDbDAO first(RAMDB(base.get_ramdb(), {layer}));
  HogDbDAO second(RAMDB(base.get_ramdb(), {RAMDB::index(deleted), layer}));
  const auto key = make_address_key(addr, Prefix::kAddressAuthData);
  const auto wire = x23::serialize(row);
  auto &db = first.get_ramdb();
  auto size = db.get_size(key);
  ASSERT_TRUE(size);
  EXPECT_EQ(*size, wire.size());
  auto type = db.get_type(key);
  ASSERT_TRUE(type);
  EXPECT_EQ(*type, 0);
  std::vector<std::byte> buffer(wire.size());
  ASSERT_TRUE(db.get_if_type(key, 0, buffer));
  EXPECT_TRUE(std::ranges::equal(buffer, std::as_bytes(std::span(wire))));
  EXPECT_FALSE(db.get_if_type(key, 1, buffer));
  EXPECT_FALSE(db.get_if_type(key, 0, std::span(buffer).first(1)));
  EXPECT_FALSE(second.get_ramdb().get_size(key));
  EXPECT_FALSE(second.get_ramdb().get_type(key));
  EXPECT_FALSE(second.get_ramdb().get_if_type(key, 0, buffer));
  auto read = first.read_address_auth_data(addr);
  ASSERT_TRUE(read);
  EXPECT_EQ(read->last_written_height, 1);
  auto missing = second.read_address_auth_data(addr);
  ASSERT_FALSE(missing);
  EXPECT_EQ(missing.error(), HogDbCode::kNotFound);

  // Applying consumes the change vectors. Only the views retain the arenas.
  ASSERT_TRUE(base.apply(*changes));
  auto committed = changes->take_key_changes();
  EXPECT_EQ(*committed, puts);
  changes.reset();
  deleted.reset();
  layer.reset();
  ASSERT_TRUE(base.write_address_auth_data(addr, AddressAuthData{}));
  auto pinned = first.read_address_auth_data(addr);
  ASSERT_TRUE(pinned);
  EXPECT_EQ(pinned->last_written_height, 1);
  EXPECT_FALSE(second.read_address_auth_data(addr));
}

struct HeldSnapshotRpc : MockAuthDBRpc {
  std::promise<void> started;
  x23::CoroFutex<bool> released{false};

  x23::Async<bool> authdb_stage_snapshot_auth(BlockID id, BlockID parent,
                                              KeyChangeChunk chunk)
  {
    EXPECT_EQ(id, 101U);
    EXPECT_EQ(parent, 100U);
    EXPECT_TRUE(chunk.changes.empty());
    started.set_value();
    co_await released.wait(false);
    co_return false;
  }
};

TEST_P(CommitSyncBoundaryTest, CloseAndCommitDoNotWaitForSnapshotDelivery)
{
  RpcServer<HeldSnapshotRpc> slow;
  CommitHarness h(GetParam());
  h.commit_genesis(make_addr(1), 1000);
  const auto port = slow.start_server(0);
  const auto endpoint = std::format("127.0.0.1:{}", port);
  AuthCard card{.address_for_db = endpoint.c_str()};
  auto &subscribers = h.ctx->get_auth_change_subscription_manager();
  ASSERT_TRUE(subscribers.add_full_auth_change_subscriber(card)());

  const auto mode = BlockExecutionMode::kBlockExecutionModeProposal;
  const auto ok = DbSchedResult::DbSchedResultOK;
  ASSERT_EQ(h.sched->dbsched_create_snapshot(100, 101, mode)(), ok);
  auto started = slow.impl()->started.get_future();
  auto close = std::async(std::launch::async, [&] {
    return h.sched->dbsched_close_snapshot_with_auth(101);
  });
  x23::Defer release([&] {
    slow.impl()->released.store(true);
    slow.impl()->released.broadcast(&default_threadpool());
  });
  ASSERT_EQ(started.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
  ASSERT_EQ(close.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  auto result = close.get();
  ASSERT_EQ(result.closed.result(), ok);
  EXPECT_TRUE(result.accounts.empty());
  ASSERT_EQ(h.sched->dbsched_create_snapshot(101, 102, mode)(), ok);
  ASSERT_EQ(
      h.sched->dbsched_commit_snapshot(101, make_consensus_value(1))().result(),
      ok);
  EXPECT_EQ(h.ctx->get_tip().id, 101U);
  EXPECT_EQ(h.sched->dbsched_abandon_snapshot(102)(), ok);
}

TEST_P(CommitSyncBoundaryTest, SpeculativeReadsFollowParentAndSurvivePromotion)
{
  CommitHarness h(GetParam());
  const auto addr = make_addr(1);
  h.commit_genesis(addr, 1000);
  const auto first = h.prepare_block1(addr, 1500);
  auto *closed = h.ctx->get_block_tx(first, /*acquire_reference=*/false);
  ASSERT_NE(closed, nullptr);
  ASSERT_TRUE(closed->get().layer());
  const auto mode = BlockExecutionMode::kBlockExecutionModeProposal;
  const auto ok = DbSchedResult::DbSchedResultOK;
  ASSERT_EQ(h.sched->dbsched_create_snapshot(100, 110, mode)(), ok);
  EXPECT_EQ(h.sched->dbsched_create_snapshot(110, 111, mode)(),
            DbSchedResult::DbSchedResultInvalidParentId);
  auto sibling = h.sched->dbsched_close_snapshot_with_auth(110);
  ASSERT_EQ(sibling.closed.result(), ok);
  EXPECT_TRUE(sibling.accounts.empty());
  ASSERT_EQ(h.sched->dbsched_create_snapshot(110, 111, mode)(), ok);
  ASSERT_EQ(h.sched->dbsched_create_snapshot(first, 102, mode)(), ok);

  auto parent = h.exec->get_db_tip(102, 2)();
  ASSERT_EQ(parent.error(), RPCError::kRPCNone);
  EXPECT_EQ(parent.db_tip().id, first);
  EXPECT_EQ(parent.db_tip().value.proposal_header.block_height, 1);
  EXPECT_EQ(parent.db_tip().value.proposal_header.network_hash,
            h.ctx->get_tip().value.proposal_header.network_hash);
  const auto parent_hash = h.ctx->closed_db_hash(first);
  if (!parent_hash) {
    FAIL() << "missing closed parent hash";
  }
  EXPECT_EQ(parent.db_tip().storage_long_hash, *parent_hash);

  // Two branches at the same height see different balances and auth rows.
  auto balance = [&](BlockID id) {
    auto reply = h.exec->get_snapshot_item(id, make_balance_query(addr));
    x23::Buf wire = x23::serialize(reply);
    ExpectedStorageItem item;
    x23::deserialize(&item, x23::BufViewEnd(wire));
    CHECK_EQ(item.error(), RPCError::kRPCNone);
    return from_xdr(item.item().nnint());
  };
  EXPECT_EQ(balance(111), int128_t{1000});
  EXPECT_EQ(balance(102), int128_t{2500});
  const ContractAddressBatch accounts{addr, make_addr(22)};
  auto left = h.ctx->closed_view(first);
  auto right = h.ctx->closed_view(110);
  if (!left || !right) {
    FAIL() << "missing closed sibling view";
  }
  auto row = left->db->read_address_auth_data(addr);
  auto sibling_row = right->db->read_address_auth_data(addr);
  ASSERT_TRUE(row);
  ASSERT_TRUE(sibling_row);
  EXPECT_EQ(row->last_written_height, 1);
  EXPECT_EQ(sibling_row->last_written_height, 0);
  auto missing = left->db->read_address_auth_data(accounts[1]);
  ASSERT_FALSE(missing);
  EXPECT_EQ(missing.error(), HogDbCode::kNotFound);
  EXPECT_NE(h.sched->dbsched_get_address_auth_data(first, accounts).result(),
            ok);
  EXPECT_EQ(
      h.auth->authdb_get_auth_data(0, addr).auth_data().last_written_height, 0);
  EXPECT_EQ(h.ctx->get_tip().id, 100U);
  EXPECT_EQ(*h.ctx->get_db().read_address_balance(addr), int128_t{1000});

  // Spend more than genesis could cover. This also exercises the old-value
  // read during hashing and the layer's lifetime across commit.
  auto *tx = h.ctx->get_invoke_tx(102, 1);
  ASSERT_NE(tx, nullptr);
  ASSERT_TRUE(
      tx->request_nnint128(make_address_balance_item_key(addr), -2000, 0));
  ASSERT_TRUE(tx->request_nnint128(
      make_address_balance_item_key(CommitHarness::treasury_addr()), 2000, 0));
  ASSERT_TRUE(tx->sync_balance_locks());
  ASSERT_TRUE(tx->commit());
  h.ctx->close_invoke_tx(102, 1, tx);
  auto second = h.sched->dbsched_close_snapshot_with_auth(102);
  ASSERT_EQ(second.closed.result(), ok);
  EXPECT_TRUE(second.accounts.empty());
  ASSERT_EQ(h.sched->dbsched_create_snapshot(102, 103, mode)(), ok);
  EXPECT_EQ(balance(103), int128_t{500});
  EXPECT_NE(
      h.sched->dbsched_commit_snapshot(102, make_consensus_value(2))().result(),
      ok);
  ASSERT_EQ(h.sched->dbsched_commit_snapshot(first, make_consensus_value(1))()
                .result(),
            ok);
  EXPECT_TRUE(h.ctx->is_snapshot_read_stale(111));
  EXPECT_FALSE(h.ctx->closed_view(110));
  EXPECT_EQ(h.sched->dbsched_abandon_snapshot(111)(), ok);
  EXPECT_EQ(h.sched->dbsched_abandon_snapshot(110)(), ok);
  EXPECT_EQ(balance(103), int128_t{500});
  ASSERT_EQ(
      h.sched->dbsched_commit_snapshot(102, make_consensus_value(2))().result(),
      ok);
  EXPECT_EQ(balance(103), int128_t{500});
  EXPECT_EQ(*h.ctx->get_db().read_address_balance(addr), int128_t{500});
  EXPECT_EQ(h.ctx->get_tip().storage_long_hash,
            second.closed.block().storage_long_hash);
  EXPECT_EQ(h.sched->dbsched_abandon_snapshot(103)(), ok);
}

TEST_P(CommitSyncBoundaryTest, PausedSyncServesPublishedHeightAndLiveRows)
{
  CommitHarness h(GetParam());
  const ContractAddress addr = make_addr(1);
  const ContractAddress funded_in_b1 = make_addr(11);
  h.commit_genesis(addr, 1000);
  // Before block 1 commits, funded_in_b1 has no age row (Unfunded).
  {
    auto pre = h.sched->dbsched_get_native_token_ages(
        ContractAddressBatch{funded_in_b1});
    ASSERT_EQ(pre.size(), 1U);
    EXPECT_EQ(pre[0].result(), DbSchedResult::DbSchedResultUnfunded);
  }
  const BlockID block1_id = h.prepare_block1(addr, 1500, funded_in_b1);

  std::latch sync_entered(1);
  std::latch release_sync(1);
  bool sync_released = false;
  h.ctx->get_db().get_ramdb().set_sync_hook_for_test(
      [&]() -> std::optional<HogDbStatus<uint64_t>> {
        sync_entered.count_down();
        release_sync.wait();
        return std::nullopt;
      });

  DbBlockResult commit_res;
  std::thread committer([&] {
    commit_res =
        h.sched->dbsched_commit_snapshot(block1_id, make_consensus_value(1))();
  });
  x23::Defer join_committer([&] {
    if (!sync_released) {
      sync_released = true;
      release_sync.count_down();
    }
    if (committer.joinable()) {
      committer.join();
    }
  });

  sync_entered.wait();

  // 1. Gateway: observes tip height 1 AND live height-1 balance (2500).
  {
    AddressAndKeyBatch batch{make_balance_query(addr), make_auth_query(addr)};
    DbGatewayResult gw =
        decode_gateway(h.gateway->dbgateway_get_items(batch)());
    ASSERT_EQ(gw.error(), RPCError::kRPCNone);
    EXPECT_EQ(gw.payload().block_height, 1);
    ASSERT_EQ(gw.payload().items.size(), 2U);
    ASSERT_EQ(gw.payload().items[0].error(), RPCError::kRPCNone);
    EXPECT_EQ(from_xdr(gw.payload().items[0].item().nnint()), int128_t{2500});
    ASSERT_EQ(gw.payload().items[1].error(), RPCError::kRPCNone);
    EXPECT_EQ(gw.payload().items[1].item().auth_data().last_written_height, 1);
  }

  // 2. Auth: height 0 is stale; height 1 sees the height-1 auth row.
  {
    auto stale = h.auth->authdb_get_auth_data(0, addr);
    EXPECT_EQ(stale.error(), DBAuthError::kDBAuthStaleBlockHeight);

    auto fresh = h.auth->authdb_get_auth_data(1, addr);
    ASSERT_EQ(fresh.error(), DBAuthError::kDBAuthSuccess);
    EXPECT_EQ(fresh.auth_data().last_written_height, 1);
  }

  // 3. Executor: get_db_tip for height 2 sees height-1 tip; viewing snapshot
  // sees height 1 and live height-1 balance (2500).
  {
    auto tip_res = h.exec->get_db_tip(BlockID{999}, 2)();
    ASSERT_EQ(tip_res.error(), RPCError::kRPCNone);
    EXPECT_EQ(tip_res.db_tip().id, block1_id);
    EXPECT_EQ(tip_res.db_tip().value.proposal_header.block_height, 1);

    auto view = h.exec->open_viewing_snapshot()();
    ASSERT_EQ(view.error(), RPCError::kRPCNone);
    EXPECT_EQ(view.snapshot().tip.value.proposal_header.block_height, 1);
    auto item_reply =
        h.exec->get_snapshot_item(view.snapshot().viewing_block_id,
                                  make_balance_query(addr));
    x23::Buf wire = x23::serialize(item_reply);
    ExpectedStorageItem decoded;
    x23::deserialize(&decoded, x23::BufViewEnd(wire));
    ASSERT_EQ(decoded.error(), RPCError::kRPCNone);
    EXPECT_EQ(from_xdr(decoded.item().nnint()), int128_t{2500});
    EXPECT_EQ(h.exec->close_viewing_snapshot(view.snapshot().viewing_block_id),
              RPCError::kRPCNone);
  }

  // 4. Scheduler: dbsched_get_tip, dbsched_get_address_auth_data, newly
  // created height-1 age row, and opening child block 2 all work during sync.
  {
    auto tip = h.sched->dbsched_get_tip();
    ASSERT_EQ(tip.result(), DbSchedResult::DbSchedResultOK);
    EXPECT_EQ(tip.db_tip().id, block1_id);
    EXPECT_EQ(tip.db_tip().value.proposal_header.block_height, 1);

    ContractAddressBatch addrs{addr};
    auto auth_batch = h.sched->dbsched_get_address_auth_data(block1_id, addrs);
    ASSERT_EQ(auth_batch.result(), DbSchedResult::DbSchedResultOK);
    ASSERT_EQ(auth_batch.address_auth_data_batch().size(), 1U);
    EXPECT_EQ(auth_batch.address_auth_data_batch()[0].last_written_height, 1);

    ContractAddressBatch new_age_addrs{funded_in_b1};
    auto ages = h.sched->dbsched_get_native_token_ages(new_age_addrs);
    ASSERT_EQ(ages.size(), 1U);
    ASSERT_EQ(ages[0].result(), DbSchedResult::DbSchedResultOK);
    EXPECT_EQ(ages[0].native_token_age().address, funded_in_b1);

    // Dispatch an age write while sync owns RAMDB. The RPC handler must
    // yield so the same worker can still open and abandon a child.
    auto update = ages.front().native_token_age();
    ++update.average_ages[kNativeTokenAgeGroupToSchedule];
    auto dispatch = std::async(std::launch::async, [&] {
      return h.sched->dbsched_write_native_token_ages(
          NativeTokenAgeBatch{update});
    });
    EXPECT_EQ(dispatch.wait_for(std::chrono::seconds(2)),
              std::future_status::ready);
    EXPECT_EQ(h.sched->dbsched_get_native_token_ages(new_age_addrs), ages);

    const BlockID block2_id = 102;
    auto create_b2 = h.sched->dbsched_create_snapshot(
        block1_id, block2_id,
        BlockExecutionMode::kBlockExecutionModeProposal)();
    EXPECT_EQ(create_b2, DbSchedResult::DbSchedResultOK);
    EXPECT_EQ(h.sched->dbsched_abandon_snapshot(block2_id)(),
              DbSchedResult::DbSchedResultOK);

    sync_released = true;
    release_sync.count_down();
    committer.join();
    EXPECT_EQ(dispatch.get()(), DbSchedResult::DbSchedResultOK);
    const auto written = h.sched->dbsched_get_native_token_ages(new_age_addrs);
    ASSERT_EQ(written.size(), 1U);
    ASSERT_EQ(written.front().result(), DbSchedResult::DbSchedResultOK);
    EXPECT_EQ(written.front().native_token_age(), update);
  }
  EXPECT_EQ(commit_res.result(), DbSchedResult::DbSchedResultOK);
}

// Failed sync() fail-stops the process so live readers cannot serve
// non-durable state; restart recovers the prior committed height.
TEST_P(CommitSyncBoundaryTest, FailedSyncFailStopsAndRestartRecoversPriorHeight)
{
  GTEST_FLAG_SET(death_test_style, "threadsafe");

  const ContractAddress addr = make_addr(2);
  const RamdbBackend backend = GetParam();

  // Pass the temp directory across threadsafe death-test re-exec so the parent
  // can verify on-disk recovery of the directory where the child died.
  static constexpr const char *kDirEnv = "HOGD_TEST_SYNC_FAIL_DIR";
  std::optional<Directory> owned_dir;
  std::filesystem::path dir_path;
  const char *env_dir = std::getenv(kDirEnv);
  if (env_dir != nullptr && env_dir[0] != '\0') {
    dir_path = env_dir;
  }
  else {
    auto dir = Directory::open_temporary();
    ASSERT_TRUE(dir.has_value());
    dir_path = dir->get_path();
    owned_dir = std::move(*dir);
    ASSERT_EQ(::setenv(kDirEnv, dir_path.c_str(), /*overwrite=*/1), 0);
  }
  x23::Defer clear_env([&] {
    if (owned_dir.has_value()) {
      ::unsetenv(kDirEnv);
    }
  });

  X23_EXPECT_DEATH(
      {
        CommitHarness h(backend, dir_path);
        h.commit_genesis(addr, 1000);
        const BlockID block1_id = h.prepare_block1(addr, 1500);
        h.ctx->get_db().get_ramdb().set_sync_hook_for_test(
            []() -> std::optional<HogDbStatus<uint64_t>> {
              return HogDbError(HogDbCode::kIO);
            });
        (void)h.sched->dbsched_commit_snapshot(block1_id,
                                               make_consensus_value(1))();
      },
      "failed to sync committed block");

  auto reopened =
      RAMDB::open_writable(dir_path.string(),
                           Database::estimate_heap_size(kTestRamBytes), 0,
                           kDiskLogFileThreshold, backend);
  ASSERT_TRUE(reopened.has_value());
  HogDbDAO recovered(std::move(*reopened));
  auto rec_tip = recovered.read_dbtip();
  ASSERT_TRUE(rec_tip.has_value());
  EXPECT_EQ(rec_tip->value.proposal_header.block_height, 0);
  auto rec_bal = recovered.read_address_balance(addr);
  ASSERT_TRUE(rec_bal.has_value());
  EXPECT_EQ(*rec_bal, int128_t{1000});
}

// Native-token age writes are visible live immediately and persist with the
// next block commit.
TEST_P(CommitSyncBoundaryTest, UnsyncedAgeWritesVisibleImmediatelyWithoutCommit)
{
  const ContractAddress addr = make_addr(3);
  NativeTokenAge updated{};
  updated.address = addr;
  updated.num_native_tokens[kNativeTokenAgeGroupToSchedule] =
      to_xdr(uint128_t{400});
  updated.num_native_tokens[kNativeTokenAgeGroupAlreadyScheduled] =
      to_xdr(uint128_t{600});
  updated.average_ages[kNativeTokenAgeGroupToSchedule] = 5;
  updated.average_ages[kNativeTokenAgeGroupAlreadyScheduled] = 7;

  // Part 1: write age without commit -> visible live, absent after restart.
  {
    CommitHarness h(GetParam());
    h.commit_genesis(addr, 1000);
    EXPECT_EQ(h.sched->dbsched_write_native_token_ages(
                  NativeTokenAgeBatch{updated})(),
              DbSchedResult::DbSchedResultOK);

    auto ages =
        h.sched->dbsched_get_native_token_ages(ContractAddressBatch{addr});
    ASSERT_EQ(ages.size(), 1U);
    ASSERT_EQ(ages[0].result(), DbSchedResult::DbSchedResultOK);
    EXPECT_EQ(ages[0].native_token_age(), updated);

    h.close();

    auto check_lsn =
        RAMDB::verify(h.dir_path.string(),
                      Database::estimate_heap_size(kTestRamBytes), GetParam());
    ASSERT_TRUE(check_lsn.has_value());
    EXPECT_EQ(*check_lsn, 1U);

    auto reopened =
        RAMDB::open_read_only_at_lsn(h.dir_path.string(), *check_lsn,
                                     Database::estimate_heap_size(
                                         kTestRamBytes),
                                     0, kDiskLogFileThreshold, GetParam());
    ASSERT_TRUE(reopened.has_value());
    HogDbDAO recovered(std::move(*reopened));
    auto rec_age = recovered.read_address_average_native_token_age(addr);
    ASSERT_TRUE(rec_age.has_value());
    EXPECT_EQ(rec_age->average_ages[kNativeTokenAgeGroupToSchedule], 0);
  }

  // Part 2: write age, then commit block 1 -> persists at LSN 2 (no extra LSN).
  {
    CommitHarness h(GetParam());
    h.commit_genesis(addr, 1000);
    EXPECT_EQ(h.sched->dbsched_write_native_token_ages(
                  NativeTokenAgeBatch{updated})(),
              DbSchedResult::DbSchedResultOK);
    const BlockID block1_id = h.prepare_block1(addr, 1500);
    auto commit_res =
        h.sched->dbsched_commit_snapshot(block1_id, make_consensus_value(1))();
    ASSERT_EQ(commit_res.result(), DbSchedResult::DbSchedResultOK);

    h.close();

    auto check_lsn =
        RAMDB::verify(h.dir_path.string(),
                      Database::estimate_heap_size(kTestRamBytes), GetParam());
    ASSERT_TRUE(check_lsn.has_value());
    EXPECT_EQ(*check_lsn, 2U);

    auto reopened =
        RAMDB::open_read_only_at_lsn(h.dir_path.string(), *check_lsn,
                                     Database::estimate_heap_size(
                                         kTestRamBytes),
                                     0, kDiskLogFileThreshold, GetParam());
    ASSERT_TRUE(reopened.has_value());
    HogDbDAO recovered(std::move(*reopened));
    auto rec_age = recovered.read_address_average_native_token_age(addr);
    ASSERT_TRUE(rec_age.has_value());
    EXPECT_EQ(*rec_age, updated);
  }
}

TEST_P(CommitSyncBoundaryTest, LargestValidRecordsRoundtripAcrossBackends)
{
  auto make_pattern = [](size_t len, uint8_t salt) {
    std::vector<std::byte> out(len);
    for (size_t i = 0; i < len; ++i) {
      out[i] = static_cast<std::byte>((i * 31 + salt) & 0xFF);
    }
    return out;
  };

  SHA256Hash inline_hash{};
  inline_hash[0] = 0x11;
  SHA256Hash chunked_hash{};
  chunked_hash[0] = 0x22;

  const size_t code_key_len = make_contract_code_key(inline_hash).size();
  size_t max_inline_len = kBigItemThreshold;
  while (max_inline_len > 0 &&
         !Database::item_fits(code_key_len, max_inline_len)) {
    --max_inline_len;
  }
  ASSERT_GT(max_inline_len, 0U);
  ASSERT_TRUE(Database::item_fits(code_key_len, max_inline_len));
  ASSERT_FALSE(Database::item_fits(code_key_len, max_inline_len + 1));
  EXPECT_TRUE(ramdb_ffi_item_fits(code_key_len, max_inline_len));

  const std::vector<std::byte> inline_code = make_pattern(max_inline_len, 0x3A);
  const std::vector<std::byte> chunked_code =
      make_pattern(max_inline_len + 1, 0x7C);
  const std::vector<std::byte> max_bytestring =
      make_pattern(static_cast<size_t>(kBytestringCeilingLen), 0xB5);
  const ItemKey data_key = make_item_key(Address(make_addr(9)), uint64_t{1});

  auto dir = Directory::open_temporary();
  ASSERT_TRUE(dir.has_value());
  const std::filesystem::path dir_path = dir->get_path();
  x23::Defer cleanup([&dir_path] {
    std::error_code ec;
    std::filesystem::remove_all(dir_path, ec);
  });

  {
    auto db = RAMDB::open(dir_path.string(),
                          Database::estimate_heap_size(kTestRamBytes), 0,
                          kDiskLogFileThreshold, GetParam());
    ASSERT_TRUE(db.has_value());
    HogDbDAO dao(std::move(*db));

    ASSERT_TRUE(dao.write_contract_code(inline_hash, inline_code).has_value());
    ASSERT_TRUE(
        dao.write_contract_code(chunked_hash, chunked_code).has_value());
    ASSERT_TRUE(dao.write_bytes(data_key, max_bytestring).has_value());

    auto live_inline = dao.read_contract_code(inline_hash);
    ASSERT_TRUE(live_inline.has_value());
    EXPECT_EQ(std::vector<std::byte>(live_inline->begin(), live_inline->end()),
              inline_code);

    auto live_chunked = dao.read_contract_code(chunked_hash);
    ASSERT_TRUE(live_chunked.has_value());
    EXPECT_EQ(std::vector<std::byte>(live_chunked->begin(),
                                     live_chunked->end()),
              chunked_code);

    auto live_bytes = dao.read_bytes(data_key);
    ASSERT_TRUE(live_bytes.has_value());
    EXPECT_EQ(std::vector<std::byte>(live_bytes->begin(), live_bytes->end()),
              max_bytestring);

    auto lsn = dao.commit();
    ASSERT_TRUE(lsn.has_value());
    EXPECT_EQ(*lsn, 1U);
  }

  auto reopened =
      RAMDB::open_read_only_at_lsn(dir_path.string(), 1,
                                   Database::estimate_heap_size(kTestRamBytes),
                                   0, kDiskLogFileThreshold, GetParam());
  ASSERT_TRUE(reopened.has_value());
  HogDbDAO recovered(std::move(*reopened));

  auto rec_inline = recovered.read_contract_code(inline_hash);
  ASSERT_TRUE(rec_inline.has_value());
  EXPECT_EQ(std::vector<std::byte>(rec_inline->begin(), rec_inline->end()),
            inline_code);

  auto rec_chunked = recovered.read_contract_code(chunked_hash);
  ASSERT_TRUE(rec_chunked.has_value());
  EXPECT_EQ(std::vector<std::byte>(rec_chunked->begin(), rec_chunked->end()),
            chunked_code);

  auto rec_bytes = recovered.read_bytes(data_key);
  ASSERT_TRUE(rec_bytes.has_value());
  EXPECT_EQ(std::vector<std::byte>(rec_bytes->begin(), rec_bytes->end()),
            max_bytestring);
}

INSTANTIATE_TEST_SUITE_P(Backends, CommitSyncBoundaryTest,
                         ::testing::Values(RamdbBackend::kCpp,
                                           RamdbBackend::kRust),
                         backend_param_name);

// A partial-batch failure inside apply_partitions() poisons the Rust handle so
// partial writes cannot commit; reopen recovers the prior height.
TEST(CommitSyncBoundaryRustTest, MidApplyPartialBatchFailurePoisonsRustBackend)
{
  const ContractAddress addr = make_addr(4);
  CommitHarness h(RamdbBackend::kRust);
  h.commit_genesis(addr, 1000);

  // Build one partition with a valid put followed by an oversized put (>64 KiB)
  // so apply_partitions mutates state before failing with kTooBig.
  std::vector<std::byte> good_item;
  const std::string good_key = "<PARTIAL_TEST";
  const std::string good_val = "leaked-in-mem";
  good_item.reserve(good_key.size() + 1 + good_val.size());
  for (char c : good_key)
    good_item.push_back(static_cast<std::byte>(c));
  good_item.push_back(static_cast<std::byte>(0));
  for (char c : good_val)
    good_item.push_back(static_cast<std::byte>(c));

  std::vector<std::byte> huge_item;
  const std::string huge_key = "<HUGE_TEST";
  const size_t huge_val_len = 65536;
  huge_item.reserve(huge_key.size() + 1 + huge_val_len);
  for (char c : huge_key)
    huge_item.push_back(static_cast<std::byte>(c));
  huge_item.push_back(static_cast<std::byte>(0));
  huge_item.resize(huge_key.size() + 1 + huge_val_len, std::byte{0x5A});

  std::vector<std::vector<MaterializedChange>> vecs(1);
  vecs[0].push_back(MaterializedChange{
      .op = MaterializedChange::Op::kPut,
      .type = 7,
      .key_len = good_key.size(),
      .item = good_item,
  });
  vecs[0].push_back(MaterializedChange{
      .op = MaterializedChange::Op::kPut,
      .type = 7,
      .key_len = huge_key.size(),
      .item = huge_item,
  });

  auto &ramdb = h.ctx->get_db().get_ramdb();
  ASSERT_TRUE(ramdb.is_rust());
  auto apply_res = ramdb.apply_partitions(vecs);
  ASSERT_FALSE(apply_res.has_value());
  EXPECT_EQ(apply_res.error().code(), HogDbCode::kTooBig);

  // Database must now be poisoned: commit() cannot persist the partial batch.
  auto commit_res = ramdb.commit();
  ASSERT_FALSE(commit_res.has_value());
  EXPECT_EQ(commit_res.error().code(), HogDbCode::kInternal);

  h.close();

  // Reopen recovers cleanly to genesis (LSN 1, height 0) without good_key.
  auto check_lsn = RAMDB::verify(h.dir_path.string(),
                                 Database::estimate_heap_size(kTestRamBytes),
                                 RamdbBackend::kRust);
  ASSERT_TRUE(check_lsn.has_value());
  EXPECT_EQ(*check_lsn, 1U);

  auto reopened =
      RAMDB::open_read_only_at_lsn(h.dir_path.string(), *check_lsn,
                                   Database::estimate_heap_size(kTestRamBytes),
                                   0, kDiskLogFileThreshold,
                                   RamdbBackend::kRust);
  ASSERT_TRUE(reopened.has_value());
  EXPECT_FALSE(reopened->get(std::as_bytes(std::span(good_key))).has_value());
  HogDbDAO recovered(std::move(*reopened));
  auto rec_tip = recovered.read_dbtip();
  ASSERT_TRUE(rec_tip.has_value());
  EXPECT_EQ(rec_tip->value.proposal_header.block_height, 0);
  auto rec_bal = recovered.read_address_balance(addr);
  ASSERT_TRUE(rec_bal.has_value());
  EXPECT_EQ(*rec_bal, int128_t{1000});
}

// Startup verification, torn-tail recovery, and rollback on the Rust backend.
TEST(CommitSyncBoundaryRustTest,
     VerifyRecoverableHandlesFreshDirTornTailMismatchAndRollback)
{
  EXPECT_EQ(RustRamdb::parse_backend("cpp"), RamdbBackend::kCpp);
  EXPECT_EQ(RustRamdb::parse_backend("rust"), RamdbBackend::kRust);
  EXPECT_FALSE(RustRamdb::parse_backend("invalid").has_value());
  EXPECT_EQ(RustRamdb::resolve_backend(RamdbBackend::kCpp), RamdbBackend::kCpp);
  EXPECT_EQ(RustRamdb::resolve_backend(RamdbBackend::kRust),
            RamdbBackend::kRust);
  EXPECT_EQ(RustRamdb::backend_name(RamdbBackend::kCpp), "cpp");
  EXPECT_EQ(RustRamdb::backend_name(RamdbBackend::kRust), "rust");

  // 1. Fresh non-existent directory -> verify_recoverable returns LSN 0.
  auto tmp_root = Directory::open_temporary();
  ASSERT_TRUE(tmp_root.has_value());
  const std::filesystem::path fresh_dir =
      std::filesystem::path(tmp_root->get_path()) / "nested_fresh_db";
  uint64_t torn = 99;
  auto fresh_lsn =
      RAMDB::verify_recoverable(fresh_dir.string(),
                                Database::estimate_heap_size(kTestRamBytes),
                                &torn, RamdbBackend::kRust);
  ASSERT_TRUE(fresh_lsn.has_value());
  EXPECT_EQ(*fresh_lsn, 0U);
  EXPECT_EQ(torn, 0U);
  {
    auto db = RAMDB::open_writable_at_verified_lsn(
        fresh_dir.string(), 0, Database::estimate_heap_size(kTestRamBytes), 0,
        kDiskLogFileThreshold, RamdbBackend::kRust);
    ASSERT_TRUE(db.has_value());
    EXPECT_TRUE(db->is_rust());
  }

  // 2. Commit height 0 (LSN 1) and height 1 (LSN 2), close, append 24 bytes
  //    of torn WAL tail, and verify torn-tail reporting + TOCTOU mismatch +
  //    recover_to_height(0) rollback.
  const ContractAddress addr = make_addr(6);
  CommitHarness h(RamdbBackend::kRust);
  h.commit_genesis(addr, 1000);
  const BlockID block1_id = h.prepare_block1(addr, 500);
  auto commit_res =
      h.sched->dbsched_commit_snapshot(block1_id, make_consensus_value(1))();
  ASSERT_EQ(commit_res.result(), DbSchedResult::DbSchedResultOK);
  h.close();

  const std::filesystem::path wal0 = h.dir_path / "0.log";
  ASSERT_TRUE(std::filesystem::exists(wal0));
  {
    std::ofstream out(wal0, std::ios::binary | std::ios::app);
    ASSERT_TRUE(out);
    const std::string garbage(24, '\xAB');
    out.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
    ASSERT_TRUE(out.good());
  }

  torn = 0;
  auto verified =
      RAMDB::verify_recoverable(h.dir_path.string(),
                                Database::estimate_heap_size(kTestRamBytes),
                                &torn, RamdbBackend::kRust);
  ASSERT_TRUE(verified.has_value());
  EXPECT_EQ(*verified, 2U);
  EXPECT_EQ(torn, 24U);

  // TOCTOU LSN mismatch fails with kCorruption (without hiding the mismatch).
  auto bad_open = RAMDB::open_writable_at_verified_lsn(
      h.dir_path.string(), 99, Database::estimate_heap_size(kTestRamBytes), 0,
      kDiskLogFileThreshold, RamdbBackend::kRust);
  ASSERT_FALSE(bad_open.has_value());
  EXPECT_EQ(bad_open.error().code(), HogDbCode::kCorruption);

  // recover_to_height rolls back cleanly to height 0 (LSN 1) despite the tail.
  ASSERT_TRUE(recover_to_height(h.dir_path.string(),
                                Database::estimate_heap_size(kTestRamBytes), 0,
                                RamdbBackend::kRust));

  torn = 99;
  auto post_lsn =
      RAMDB::verify_recoverable(h.dir_path.string(),
                                Database::estimate_heap_size(kTestRamBytes),
                                &torn, RamdbBackend::kRust);
  ASSERT_TRUE(post_lsn.has_value());
  EXPECT_EQ(*post_lsn, 1U);
  EXPECT_EQ(torn, 0U);

  auto ro =
      RAMDB::open_read_only_at_lsn(h.dir_path.string(), 1,
                                   Database::estimate_heap_size(kTestRamBytes),
                                   0, kDiskLogFileThreshold,
                                   RamdbBackend::kRust);
  ASSERT_TRUE(ro.has_value());
  HogDbDAO recovered(std::move(*ro));
  auto rec_tip = recovered.read_dbtip();
  ASSERT_TRUE(rec_tip.has_value());
  EXPECT_EQ(rec_tip->value.proposal_header.block_height, 0);
  auto rec_bal = recovered.read_address_balance(addr);
  ASSERT_TRUE(rec_bal.has_value());
  EXPECT_EQ(*rec_bal, int128_t{1000});
}

TEST(CommitSyncBoundaryRustTest,
     RustApplyPartitionsCoversEmptySingleParallelAndPartialPoison)
{
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() /
      std::format("hogd_rust_apply_part_{}_{}", ::getpid(),
                  std::chrono::steady_clock::now().time_since_epoch().count());
  std::filesystem::create_directories(dir);
  struct DirCleanup {
    std::filesystem::path path;
    ~DirCleanup()
    {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  } cleanup{dir};

  auto make_put = [](std::vector<std::byte> &buf, std::string_view key,
                     uint8_t type, std::string_view val) -> MaterializedChange {
    buf.clear();
    buf.reserve(key.size() + 1 + val.size());
    for (char c : key)
      buf.push_back(static_cast<std::byte>(c));
    buf.push_back(static_cast<std::byte>(type));
    for (char c : val)
      buf.push_back(static_cast<std::byte>(c));
    return MaterializedChange{
        .op = MaterializedChange::Op::kPut,
        .type = type,
        .key_len = key.size(),
        .item = buf,
    };
  };
  auto make_remove = [](std::vector<std::byte> &buf,
                        std::string_view key) -> MaterializedChange {
    buf.clear();
    buf.reserve(key.size());
    for (char c : key)
      buf.push_back(static_cast<std::byte>(c));
    return MaterializedChange{
        .op = MaterializedChange::Op::kRemove,
        .type = 0,
        .key_len = key.size(),
        .item = buf,
    };
  };

  WorkerPool pool(4);
  const size_t heap_size = Database::estimate_heap_size(kTestRamBytes);
  auto opened = RAMDB::open(dir.string(), heap_size, 0, kDiskLogFileThreshold,
                            RamdbBackend::kRust);
  ASSERT_TRUE(opened.has_value());
  RAMDB db = std::move(*opened);

  // non_empty == 0 (only empty partitions).
  std::vector<std::vector<MaterializedChange>> empty_vecs(3);
  ASSERT_TRUE(db.apply_partitions(empty_vecs, pool).has_value());

  // non_empty == 1 (inline path).
  std::vector<std::byte> seed_buf;
  std::vector<std::vector<MaterializedChange>> single_vecs(3);
  single_vecs[1].push_back(make_put(seed_buf, "seed", 1, "v0"));
  ASSERT_TRUE(db.apply_partitions(single_vecs, pool).has_value());

  // non_empty > 1 (parallel JobScope path: puts + remove across partitions).
  std::vector<std::byte> b0, b1, b2;
  std::vector<std::vector<MaterializedChange>> par_vecs(4);
  par_vecs[0].push_back(make_put(b0, "k0", 2, "val0"));
  par_vecs[2].push_back(make_put(b1, "k1", 3, "val1"));
  par_vecs[3].push_back(make_remove(b2, "seed"));
  ASSERT_TRUE(db.apply_partitions(par_vecs, pool).has_value());

  auto lsn = db.commit();
  ASSERT_TRUE(lsn.has_value());
  EXPECT_EQ(*lsn, 1U);

  // Put a valid op ahead of the oversized op in fail_vecs[0] so at least one
  // mutation enters the epoch before kTooBig, poisoning the handle.
  std::vector<std::byte> good_buf, huge_buf, peer_buf;
  const std::string huge_val(16U * 1024U * 1024U, 'X');
  std::vector<std::vector<MaterializedChange>> fail_vecs(2);
  fail_vecs[0].push_back(make_put(good_buf, "good-after-lsn1", 4, "no"));
  fail_vecs[0].push_back(make_put(huge_buf, "too-big", 4, huge_val));
  fail_vecs[1].push_back(make_put(peer_buf, "peer-after-lsn1", 4, "no"));
  auto fail_res = db.apply_partitions(fail_vecs, pool);
  ASSERT_FALSE(fail_res.has_value());
  EXPECT_EQ(fail_res.error().code(), HogDbCode::kTooBig);

  EXPECT_FALSE(db.commit().has_value());
  EXPECT_FALSE(db.apply_partitions(empty_vecs, pool).has_value());
  db = RAMDB{};

  // Reopen and verify LSN 1 persisted while poisoned batch was discarded.
  auto reopened = RAMDB::open(dir.string(), heap_size, 0, kDiskLogFileThreshold,
                              RamdbBackend::kRust);
  ASSERT_TRUE(reopened.has_value());
  std::array<std::byte, 2> k0_key{std::byte{'k'}, std::byte{'0'}};
  auto r0 = reopened->get_if_type(k0_key, 2);
  ASSERT_TRUE(r0.has_value());
  EXPECT_EQ(r0->size(), 4U);

  std::array<std::byte, 2> k1_key{std::byte{'k'}, std::byte{'1'}};
  auto r1 = reopened->get_if_type(k1_key, 3);
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1->size(), 4U);

  std::array<std::byte, 4> seed_key{std::byte{'s'}, std::byte{'e'},
                                    std::byte{'e'}, std::byte{'d'}};
  auto rs = reopened->get_if_type(seed_key, 1);
  ASSERT_FALSE(rs.has_value());
  EXPECT_EQ(rs.error().code(), HogDbCode::kNotFound);

  std::string_view partial_key = "good-after-lsn1";
  auto rp = reopened->get_if_type(
      std::span<const std::byte>(reinterpret_cast<const std::byte *>(
                                     partial_key.data()),
                                 partial_key.size()),
      4);
  ASSERT_FALSE(rp.has_value());
  EXPECT_EQ(rp.error().code(), HogDbCode::kNotFound);
}

// Rejects non-empty directories without recognized Rust ramdb files (such as a
// C++ snapshot-only directory) so Rust cannot silently open them as LSN 0.
TEST(CommitSyncBoundaryRustTest,
     RustBackendRejectsAmbiguousNonEmptyDirectoriesAndOpensSinglePass)
{
  auto tmp_root = Directory::open_temporary();
  ASSERT_TRUE(tmp_root.has_value());
  const std::filesystem::path root_path(tmp_root->get_path());

  // C++ snapshot-only directory ({begin}-{end}.snap) must fail closed.
  const std::filesystem::path cpp_snap_dir = root_path / "cpp_snap_only";
  std::filesystem::create_directories(cpp_snap_dir);
  {
    std::ofstream out(cpp_snap_dir / "0-5.snap", std::ios::binary);
    ASSERT_TRUE(out);
    out << "not-a-rust-db";
  }
  auto cpp_snap_open =
      RAMDB::open_writable(cpp_snap_dir.string(),
                           Database::estimate_heap_size(kTestRamBytes), 0,
                           kDiskLogFileThreshold, RamdbBackend::kRust);
  ASSERT_FALSE(cpp_snap_open.has_value());
  EXPECT_EQ(cpp_snap_open.error().code(), HogDbCode::kCorruption);

  // Arbitrary non-empty directory must also fail closed.
  const std::filesystem::path stray_dir = root_path / "stray_files";
  std::filesystem::create_directories(stray_dir);
  {
    std::ofstream out(stray_dir / "notes.txt");
    ASSERT_TRUE(out);
    out << "unrelated";
  }
  auto stray_open =
      RAMDB::open_writable(stray_dir.string(),
                           Database::estimate_heap_size(kTestRamBytes), 0,
                           kDiskLogFileThreshold, RamdbBackend::kRust);
  ASSERT_FALSE(stray_open.has_value());
  EXPECT_EQ(stray_open.error().code(), HogDbCode::kCorruption);

  // Empty directory opens cleanly in a single pass, and reopening a LOCK-only
  // empty directory also succeeds.
  const std::filesystem::path empty_dir = root_path / "empty_rust_dir";
  std::filesystem::create_directories(empty_dir);
  {
    auto db =
        RAMDB::open_writable(empty_dir.string(),
                             Database::estimate_heap_size(kTestRamBytes), 0,
                             kDiskLogFileThreshold, RamdbBackend::kRust);
    ASSERT_TRUE(db.has_value());
    EXPECT_TRUE(db->is_rust());
  }
  {
    auto reopened =
        RAMDB::open_writable(empty_dir.string(),
                             Database::estimate_heap_size(kTestRamBytes), 0,
                             kDiskLogFileThreshold, RamdbBackend::kRust);
    ASSERT_TRUE(reopened.has_value());
    EXPECT_TRUE(reopened->is_rust());
  }
}

} // namespace
} // namespace hogd
