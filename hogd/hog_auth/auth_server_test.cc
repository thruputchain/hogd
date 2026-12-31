#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>

#include "address_auth.hh"
#include "auth_claim.hh"
#include "auth_rpc.hh"
#include "hogd/auth_claim/signature_preimage.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_auth/auth_server_test_framework.h"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"

#include <cstddef>
#include <format>
#include <string>
#include <utility>

#include "auth_card.hh"
#include "hogd/base/chunked_vector.h"
#include "hogd/base/rpc_client.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/types.h"
#include "hogd/hog_auth/auth_server.h"
#include "hogd/hog_auth/dbauth_client.h"
#include "hogd/hog_auth/status.h"
#include "integration.hh"
#include "network.hh"
#include "rpc_types.hh"
#include "x23/serialize.h"
#include "x23/sockio.h"
#include "x23/x23.h"

namespace hogd {

// NOLINTNEXTLINE(misc-use-internal-linkage)
class AuthServerTest : public ::testing::Test, public AuthServerTestFramework {
protected:
private:
};
// NOLINTBEGIN(bugprone-unchecked-optional-access)

TEST_F(AuthServerTest, SnapshotRpcChecksTheSelectedPathAndHonorsDiscard)
{
  auto &auth = auth_server();
  auth.register_auth_data_updates(0, KeyChangeBatch{})();
  AuthDBRpc db;
  db.set_auth_server(auth);
  AuthMempoolRpc mempool;
  mempool.set_auth_server(auth);
  const auto address = make_test_address(4);
  SignedTransaction tx{};
  tx.tx.invocation.invoked_address = address;
  tx.tx.auth_claim = AuthClaim(AuthClaimType::kSourceAddressAuthData);
  tx.tx.auth_claim.source_address_claim().allowed_keys = 1;
  tx.tx.auth_claim.source_address_claim().required_weight = 1;
  auto verify = [&](BlockID tip) {
    return mempool.authmempool_verify_snapshot_transactions(
        {.tip = tip, .parent = 12, .tip_height = 0},
        SignedTransactionBatch{tx});
  };
  auto waiting = verify(11);
  EXPECT_FALSE(waiting.operator co_await().await_ready());
  EXPECT_TRUE(db.authdb_stage_snapshot_auth(
      12, 11,
      {.height = 1, .chunk_count = 1, .changes = {{address, nullptr}}})());
  EXPECT_EQ(waiting(), AuthErrorCodeBatch{AuthErrorCode::kAuthFailed});
  EXPECT_EQ(verify(10)(), AuthErrorCodeBatch{AuthErrorCode::kAuthInternal});
  EXPECT_EQ(verify(11)(), AuthErrorCodeBatch{AuthErrorCode::kAuthFailed});
  db.authdb_discard_snapshot_auth(12, 1)();
  EXPECT_EQ(verify(11)(), AuthErrorCodeBatch{AuthErrorCode::kAuthInternal});
  EXPECT_EQ(mock_db().lookup_count(), 0UL);
}

// Test basic lookup of auth data that exists in the mock DB
TEST_F(AuthServerTest, BasicLookup)
{
  ContractAddress address = make_test_address(1);
  AddressAuthData auth_data = make_test_auth_data(1);

  mock_db().increment_height(); // height 1
  mock_db().set(address, auth_data);
  mock_db().increment_height(); // now at height 2

  BlockHeight height = mock_db().get_current_height();
  ASSERT_EQ(height, 2);

  auth_server().register_auth_data_updates(height,
                                           mock_db().get_key_changes_at_height(
                                               1))();

  auto result = auth_server().lookup_auth_data(height, address)();
  ASSERT_TRUE(result.has_value());
  ASSERT_NE(result.value(), nullptr);
  EXPECT_EQ(result.value()->first, height);
  ASSERT_TRUE(result.value()->second.has_value());
}

// The AuthDB1 handler applies a height once every chunk of its run is in,
// whatever order the chunks arrive in. The run carries auth data the database
// never held, so the lookup can only be served from the cache the run filled:
// a handler that applied the empty chunk alone and dropped the other as stale
// would fall through to the database's version.
TEST_F(AuthServerTest, ChunkedKeyChangesApplyOnceTheRunIsComplete)
{
  ContractAddress address = make_test_address(1);

  mock_db().increment_height(); // height 1
  mock_db().set(address, make_test_auth_data(1));
  mock_db().increment_height(); // now at height 2
  const BlockHeight height = mock_db().get_current_height();
  ASSERT_EQ(height, 2);

  KeyChangeBatch changes;
  x23::Ptr<AddressAuthData> run_auth_data;
  run_auth_data.emplace(make_test_auth_data(2));
  changes.push_back(
      KeyChange{.address = address, .auth_data = std::move(run_auth_data)});

  AuthDBRpc rpc;
  rpc.set_auth_server(auth_server());
  // The empty second chunk arrives first; the run completes on the first.
  rpc.authdb_forward_key_changes_chunk(KeyChangeChunk{
      .height = height, .chunk_index = 1, .chunk_count = 2, .changes = {}})();
  rpc.authdb_forward_key_changes_chunk(KeyChangeChunk{.height = height,
                                                      .chunk_index = 0,
                                                      .chunk_count = 2,
                                                      .changes = changes})();

  auto result = auth_server().lookup_auth_data(height, address)();
  ASSERT_TRUE(result.has_value());
  ASSERT_NE(result.value(), nullptr);
  EXPECT_EQ(result.value()->first, height);
  ASSERT_TRUE(result.value()->second.has_value());
  EXPECT_NE(result.value()->second->public_keys[2], nullptr);
  EXPECT_EQ(result.value()->second->public_keys[1], nullptr);
}

// Test lookup of non-existent auth data
TEST_F(AuthServerTest, LookupNonExistent)
{
  ContractAddress address = make_test_address(2);

  mock_db().increment_height(); // height 1
  mock_db().increment_height(); // height 2
  // initialize the auth server at height 2
  auth_server().register_auth_data_updates(2,
                                           mock_db().get_key_changes_at_height(
                                               1))();

  auto result =
      auth_server().lookup_auth_data(mock_db().get_current_height(), address)();

  ASSERT_TRUE(result.has_value());
  ASSERT_NE(result.value(), nullptr);
  EXPECT_EQ(result.value()->first, mock_db().get_current_height());
  EXPECT_FALSE(result.value()->second.has_value());
}

TEST_F(AuthServerTest, OutOfOrderUpdates)
{
  ContractAddress address = make_test_address(3);
  AddressAuthData auth_data = make_test_auth_data(1);
  AddressAuthData auth_data_2 = make_test_auth_data(2);

  mock_db().increment_height(); // height 1
  mock_db().set(address, auth_data);

  mock_db().increment_height(); // height 2
  mock_db().set(address, auth_data_2);

  mock_db().increment_height(); // height 3

  // make sure the auth server starts initialized at height 1
  auth_server().register_auth_data_updates(1,
                                           mock_db().get_key_changes_at_height(
                                               1))();

  std::jthread thread([&] {
    auth_server().register_auth_data_updates(
        3, mock_db().get_key_changes_at_height(3))();
  });
  // let that thread start running for a bit
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  auth_server().register_auth_data_updates(2,
                                           mock_db().get_key_changes_at_height(
                                               2))();

  thread.join();

  auto result =
      auth_server().lookup_auth_data(mock_db().get_current_height(), address)();
  ASSERT_EQ(mock_db().get_current_height(), 3);

  ASSERT_TRUE(result.has_value());

  ASSERT_NE(result.value(), nullptr);
  EXPECT_EQ(result.value()->first, 2);
  ASSERT_TRUE(result.value()->second.has_value());
  EXPECT_EQ(result.value()->second.value(), auth_data_2);
}

TEST_F(AuthServerTest, StaleBlockHeight)
{
  ContractAddress address = make_test_address(4);
  AddressAuthData auth_data = make_test_auth_data(1);

  mock_db().increment_height(); // height 1

  auto key_changes = mock_db().get_key_changes_at_height(1);
  ASSERT_EQ(key_changes.size(), 0);
  auth_server().register_auth_data_updates(1, key_changes)();

  auto result = auth_server().lookup_auth_data(1, address)();

  ASSERT_TRUE(result.has_value());
  ASSERT_NE(result.value(), nullptr);
  EXPECT_EQ(result.value()->first, 1);
  ASSERT_FALSE(result.value()->second.has_value());

  mock_db().increment_height(); // height 2
  mock_db().set(address, auth_data);
  mock_db().compute_key_changes_for_current_height();

  ASSERT_EQ(mock_db().get_key_changes_at_height(2).size(), 1);

  // it's ok to get cached data if the auth server hasn't gotten the next batch
  // of key changes yet
  result = auth_server().lookup_auth_data(1, address)();
  ASSERT_TRUE(result.has_value());
  ASSERT_NE(result.value(), nullptr);
  EXPECT_EQ(result.value()->first, 1);
  ASSERT_FALSE(result.value()->second.has_value());

  result = auth_server().lookup_auth_data(1, make_test_address(5))();
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), AuthErrorCode::kAuthStaleBlockHeight);

  auth_server().register_auth_data_updates(2,
                                           mock_db().get_key_changes_at_height(
                                               2))();

  // now get the actual data
  result = auth_server().lookup_auth_data(2, address)();
  ASSERT_TRUE(result.has_value());
  ASSERT_NE(result.value(), nullptr);
  EXPECT_EQ(result.value()->first, 2);
  ASSERT_TRUE(result.value()->second.has_value());
  EXPECT_EQ(result.value()->second.value(), auth_data);

  result = auth_server().lookup_auth_data(2, make_test_address(5))();
  ASSERT_TRUE(result.has_value());
  ASSERT_NE(result.value(), nullptr);
  EXPECT_EQ(result.value()->first, 2);
  ASSERT_FALSE(result.value()->second.has_value());
}

// try_cached_auth_data() answers only where lookup_auth_data() would return a
// cache hit without waiting, and returns nullptr everywhere else.
TEST_F(AuthServerTest, TryCachedAuthDataMatchesLookupCacheHits)
{
  ContractAddress address = make_test_address(6);
  AddressAuthData auth_data = make_test_auth_data(1);

  // Before the first block the server has no height, so nothing is cached.
  EXPECT_EQ(auth_server().try_cached_auth_data(1, address), nullptr);

  mock_db().increment_height(); // height 1
  auth_server().register_auth_data_updates(1,
                                           mock_db().get_key_changes_at_height(
                                               1))();

  // Not cached until a lookup reads it from the db.
  EXPECT_EQ(auth_server().try_cached_auth_data(1, address), nullptr);
  auto looked_up = auth_server().lookup_auth_data(1, address)();
  ASSERT_TRUE(looked_up.has_value());
  EXPECT_EQ(auth_server().try_cached_auth_data(1, address), *looked_up);

  // A height the server has not reached needs lookup_auth_data() to wait.
  EXPECT_EQ(auth_server().try_cached_auth_data(2, address), nullptr);

  mock_db().increment_height(); // height 2
  mock_db().set(address, auth_data);
  mock_db().compute_key_changes_for_current_height();
  auth_server().register_auth_data_updates(2,
                                           mock_db().get_key_changes_at_height(
                                               2))();

  // The height-2 key change replaced the entry, so height 1 is stale: no
  // answer here, and lookup_auth_data() reports it.
  EXPECT_EQ(auth_server().try_cached_auth_data(1, address), nullptr);
  auto stale = auth_server().lookup_auth_data(1, address)();
  ASSERT_FALSE(stale.has_value());
  EXPECT_EQ(stale.error(), AuthErrorCode::kAuthStaleBlockHeight);

  AuthCacheEntry cached = auth_server().try_cached_auth_data(2, address);
  ASSERT_NE(cached, nullptr);
  EXPECT_EQ(cached->first, 2);
  ASSERT_TRUE(cached->second.has_value());
  EXPECT_EQ(*cached->second, auth_data);
}

TEST_F(AuthServerTest, StaleHeightUsesUnchangedCachedAuthData)
{
  ContractAddress address = make_test_address(5);
  AddressAuthData auth_data = make_test_auth_data(1);

  mock_db().increment_height(); // height 1
  mock_db().set(address, auth_data);
  mock_db().increment_height(); // height 2

  auth_server().register_auth_data_updates(1,
                                           mock_db().get_key_changes_at_height(
                                               1))();
  auth_server().register_auth_data_updates(2,
                                           mock_db().get_key_changes_at_height(
                                               2))();

  AuthStatus<AuthCacheEntry> result =
      auth_server().lookup_auth_data(1, address)();
  ASSERT_TRUE(result.has_value());
  ASSERT_NE(result.value(), nullptr);
  EXPECT_EQ(result.value()->first, 1);
  ASSERT_TRUE(result.value()->second.has_value());
  EXPECT_EQ(result.value()->second.value(), auth_data);
}

TEST_F(AuthServerTest, StaleHeightRejectsDeletedCachedAuthData)
{
  ContractAddress address = make_test_address(1);

  mock_db().increment_height(); // height 1
  mock_db().set(address, make_test_auth_data(1));
  mock_db().increment_height(); // height 2
  mock_db().delete_address(address);
  mock_db().compute_key_changes_for_current_height();

  auth_server().register_auth_data_updates(1,
                                           mock_db().get_key_changes_at_height(
                                               1))();
  auth_server().register_auth_data_updates(2,
                                           mock_db().get_key_changes_at_height(
                                               2))();

  AuthStatus<AuthCacheEntry> result =
      auth_server().lookup_auth_data(1, address)();
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), AuthErrorCode::kAuthStaleBlockHeight);
}

TEST_F(AuthServerTest, StaleHeightRejectsChangedCachedAuthData)
{
  ContractAddress address = make_test_address(1);

  mock_db().increment_height(); // height 1
  mock_db().set(address, make_test_auth_data(1));
  mock_db().increment_height(); // height 2
  mock_db().set(address, make_test_auth_data(2));
  mock_db().compute_key_changes_for_current_height();

  auth_server().register_auth_data_updates(1,
                                           mock_db().get_key_changes_at_height(
                                               1))();
  auth_server().register_auth_data_updates(2,
                                           mock_db().get_key_changes_at_height(
                                               2))();

  AuthStatus<AuthCacheEntry> result =
      auth_server().lookup_auth_data(1, address)();
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), AuthErrorCode::kAuthStaleBlockHeight);
}

TEST_F(AuthServerTest, QueriesDelayed)
{
  ContractAddress address = make_test_address(6);
  AddressAuthData auth_data = make_test_auth_data(1);

  mock_db().increment_height(); // 1
  mock_db().increment_height(); // 2
  mock_db().increment_height(); // 3
  mock_db().increment_height(); // 4
  mock_db().increment_height(); // 5
  mock_db().compute_key_changes_for_current_height();

  std::atomic<bool> sequence = false;

  std::jthread thread([&] {
    sequence = true;
    sequence.notify_all();
    auto res = auth_server().lookup_auth_data(5, address)();
  });

  // hack to make sure the query thread is actually waiting on the coro futex
  sequence.wait(false);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  auth_server().register_auth_data_updates(1,
                                           mock_db().get_key_changes_at_height(
                                               1))();
  auth_server().register_auth_data_updates(2,
                                           mock_db().get_key_changes_at_height(
                                               2))();
  auth_server().register_auth_data_updates(3,
                                           mock_db().get_key_changes_at_height(
                                               3))();
  auth_server().register_auth_data_updates(4,
                                           mock_db().get_key_changes_at_height(
                                               4))();
  sequence = true;
  auth_server().register_auth_data_updates(5,
                                           mock_db().get_key_changes_at_height(
                                               5))();

  thread.join();
}

TEST_F(AuthServerTest, QueriesDelayedFromInitialized)
{
  ContractAddress address = make_test_address(6);
  AddressAuthData auth_data = make_test_auth_data(1);

  mock_db().increment_height(); // 1
  mock_db().increment_height(); // 2
  mock_db().increment_height(); // 3
  mock_db().increment_height(); // 4
  mock_db().increment_height(); // 5
  mock_db().compute_key_changes_for_current_height();

  // Unlike QueriesDelayed, start with an auth server that's properly
  // initialized, but just missing recent updates.

  auth_server().register_auth_data_updates(1,
                                           mock_db().get_key_changes_at_height(
                                               1))();
  auth_server().register_auth_data_updates(2,
                                           mock_db().get_key_changes_at_height(
                                               2))();

  std::atomic<bool> sequence = false;

  std::jthread thread([&] {
    sequence = true;
    sequence.notify_all();
    auto res = auth_server().lookup_auth_data(5, address)();
  });

  // hack to make sure the query thread is actually waiting on the coro futex
  sequence.wait(false);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  auth_server().register_auth_data_updates(3,
                                           mock_db().get_key_changes_at_height(
                                               3))();
  // make sure that the waiting thread wakes up and then goes back to sleep
  // TODO(geoff): I don't have a good way to test whether the thread actually
  // wakes and goes back to sleep.  That's not required for correct external
  // behavior of the auth server, but I do want to test the logic for when
  // threads decide to stop waiting.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  auth_server().register_auth_data_updates(4,
                                           mock_db().get_key_changes_at_height(
                                               4))();
  sequence = true;
  auth_server().register_auth_data_updates(5,
                                           mock_db().get_key_changes_at_height(
                                               5))();

  thread.join();
}

TEST_F(AuthServerTest, InitializeFromLateBlock)
{
  ContractAddress address = make_test_address(7);
  AddressAuthData auth_data = make_test_auth_data(1);

  mock_db().set(address, auth_data);

  mock_db().increment_height(); // height 1
  mock_db().increment_height(); // height 2
  mock_db().increment_height(); // height 3

  mock_db().delete_address(address);
  mock_db().compute_key_changes_for_current_height();

  auth_server().register_auth_data_updates(3,
                                           mock_db().get_key_changes_at_height(
                                               3))();

  auto result = auth_server().lookup_auth_data(3, address)();
  ASSERT_TRUE(result.has_value());
  ASSERT_NE(result.value(), nullptr);
  EXPECT_EQ(result.value()->first, 3);
  ASSERT_FALSE(result.value()->second.has_value());

  // stale block updates don't break things
  auth_server().register_auth_data_updates(1,
                                           mock_db().get_key_changes_at_height(
                                               1))();

  result = auth_server().lookup_auth_data(3, address)();
  ASSERT_TRUE(result.has_value());
  ASSERT_NE(result.value(), nullptr);
  EXPECT_EQ(result.value()->first, 3);
  ASSERT_FALSE(result.value()->second.has_value());
}

namespace {

class BlockingIntroDBAuthRpc {
public:
  using rpc_service = DBAuth1;

  static x23::Async<DBAuthResult>
  authdb_get_auth_data(BlockHeight /*height*/, ContractAddress /*address*/)
  {
    co_return DBAuthResult(DBAuthError::kDBAuthNotFound);
  }

  static x23::Async<DBAuthResultBatch>
  authdb_get_auth_data_batch(BlockHeight /*height*/,
                             ContractAddressBatch const &addresses)
  {
    DBAuthResultBatch result;
    result.reserve(addresses.size());
    for (size_t i = 0; i < addresses.size(); ++i) {
      result.emplace_back(DBAuthError::kDBAuthNotFound);
    }
    co_return result;
  }

  x23::Async<DBAuthIntroResult> dbauth_intro(AuthCard /*card*/)
  {
    intro_started_.store(true);
    intro_started_.notify_all();
    release_intro_.wait(false);

    DBAuthIntroResult ret(DBAuthIntroOutcome::kIntroSuccess);
    ret.current_height() = return_height_;
    co_return ret;
  }

  void wait_for_intro() { intro_started_.wait(false); }

  void release_intro(BlockHeight return_height)
  {
    return_height_ = return_height;
    release_intro_.store(true);
    release_intro_.notify_all();
  }

private:
  std::atomic<bool> intro_started_ = false;
  std::atomic<bool> release_intro_ = false;
  BlockHeight return_height_ = -1;
};

static_assert(is_DBAuth1<BlockingIntroDBAuthRpc *, x23::Async>);

} // namespace

TEST_F(AuthServerTest, DbAuthIntroUpdateRace)
{
  RpcServer<BlockingIntroDBAuthRpc> db_server;
  const uint16_t db_port = db_server.start_server(0);
  const std::string db_address = std::format("localhost:{}", db_port);
  dbauth_client_t dbauth_client = make_dbauth_client(db_address)().value();
  AuthServer race_auth_server(std::move(dbauth_client), NetworkHash{}, 16);

  AuthCard auth_card{.protocol = {},
                     .upid = {},
                     .address_for_db = "",
                     .address_for_mempool = ""};

  std::jthread subscribe_thread(
      [&] { race_auth_server.subscribe_to_auth_data_changes(auth_card)(); });

  db_server->impl()->wait_for_intro();

  x23::Ptr<AddressAuthData> auth_data_ptr;
  auth_data_ptr.emplace(make_test_auth_data(1));

  KeyChangeBatch key_changes;
  key_changes.push_back(KeyChange{.address = make_test_address(99),
                                  .auth_data = std::move(auth_data_ptr)});
  race_auth_server.register_auth_data_updates(1, std::move(key_changes))();

  db_server->impl()->release_intro(1);
  subscribe_thread.join();

  // The racing update should have won initialization; verify by checking
  // that a lookup at height 1 succeeds (futex is at height 1).
  auto result = race_auth_server.lookup_auth_data(1, make_test_address(99))();
  ASSERT_TRUE(result.has_value());
  ASSERT_NE(result.value(), nullptr);
  EXPECT_EQ(result.value()->first, 1);
  ASSERT_TRUE(result.value()->second.has_value());
}

namespace {

class SimpleDBAuthRpc {
public:
  using rpc_service = DBAuth1;

  explicit SimpleDBAuthRpc(BlockHeight intro_height)
    : intro_height_(intro_height)
  {}

  x23::Async<DBAuthResult>
  authdb_get_auth_data(BlockHeight height, ContractAddress /*address*/) const
  {
    if (height != intro_height_) {
      co_return DBAuthResult(DBAuthError::kDBAuthStaleBlockHeight);
    }
    co_return DBAuthResult(DBAuthError::kDBAuthNotFound);
  }

  x23::Async<DBAuthResultBatch>
  authdb_get_auth_data_batch(BlockHeight height,
                             ContractAddressBatch const &addresses) const
  {
    DBAuthResultBatch result;
    result.reserve(addresses.size());
    for (size_t i = 0; i < addresses.size(); i++) {
      result.emplace_back(height == intro_height_
                              ? DBAuthError::kDBAuthNotFound
                              : DBAuthError::kDBAuthStaleBlockHeight);
    }
    co_return result;
  }

  x23::Async<DBAuthIntroResult> dbauth_intro(AuthCard /*card*/) const
  {
    DBAuthIntroResult ret(DBAuthIntroOutcome::kIntroSuccess);
    ret.current_height() = intro_height_;
    co_return ret;
  }

private:
  BlockHeight intro_height_;
};

static_assert(is_DBAuth1<SimpleDBAuthRpc *, x23::Async>);

class RecordingMempoolAuthRpc {
public:
  using rpc_service = MempoolAuth1;

  x23::Async<IntroAuthResult> mempoolauth_intro_auth(AuthCard /*card*/)
  {
    intro_calls_.fetch_add(1);
    co_return IntroAuthResult(IntroAuthOutcome::kSuccess);
  }

  static x23::Async<IntroAuthResult>
  mempoolauth_get_auth_info(ProtocolCommit /*protocol*/)
  {
    co_return IntroAuthResult(IntroAuthOutcome::kSuccess);
  }

  x23::Async<void> mempoolauth_auth_data_changed_chunk(KeyChangeChunk chunk)
  {
    std::scoped_lock lock(mutex_);
    chunks_.push_back(std::move(chunk));
    co_return;
  }

  // The chunks received so far, in arrival order.
  std::vector<KeyChangeChunk> chunks() const
  {
    std::scoped_lock lock(mutex_);
    return chunks_;
  }

  int intro_calls() const { return intro_calls_.load(); }

private:
  mutable std::mutex mutex_;
  std::vector<KeyChangeChunk> chunks_;
  std::atomic<int> intro_calls_ = 0;
};

static_assert(is_MempoolAuth1<RecordingMempoolAuthRpc *, x23::Async>);

// The changes the mempool received for [height], in chunk order.
KeyChangeBatch
changes_received(const RecordingMempoolAuthRpc &mempool, BlockHeight height)
{
  std::vector<KeyChangeChunk> chunks = mempool.chunks();
  std::erase_if(chunks, [height](const KeyChangeChunk &chunk) {
    return chunk.height != height;
  });
  std::ranges::sort(chunks, {}, &KeyChangeChunk::chunk_index);
  KeyChangeBatch changes;
  for (const KeyChangeChunk &chunk : chunks) {
    for (const KeyChange &change : chunk.changes) {
      changes.push_back(change);
    }
  }
  return changes;
}

} // namespace

// The mempool starts serving the coordinator once auth registers, so auth
// registers only after its db intro has returned. Registering first would let
// a block commit before the subscription, and that block's changes would never
// reach the mempool (issue #1927).
TEST_F(AuthServerTest, RegistersWithMempoolOnlyAfterDbIntro)
{
  RpcServer<BlockingIntroDBAuthRpc> db_server;
  const uint16_t db_port = db_server.start_server(0);
  dbauth_client_t dbauth_client =
      make_dbauth_client(std::format("localhost:{}", db_port))().value();
  AuthServer race_auth_server(std::move(dbauth_client), NetworkHash{}, 16);

  RpcServer<RecordingMempoolAuthRpc> mempool;
  const uint16_t mempool_port = mempool.start_server(0);
  x23::HostPort host_port;
  ASSERT_TRUE(host_port.parse(std::format("localhost:{}", mempool_port)));
  auto client = make_rpc_client<MempoolAuth1>(host_port)();
  ASSERT_TRUE(client.has_value());
  race_auth_server.set_mempool_client(std::move(*client));

  std::jthread subscribe_thread([&] {
    IntroAuthResult intro =
        race_auth_server.subscribe_and_register(AuthCard{})();
    EXPECT_EQ(intro.outcome(), IntroAuthOutcome::kSuccess);
  });
  db_server->impl()->wait_for_intro();
  EXPECT_EQ(mempool->impl()->intro_calls(), 0);

  db_server->impl()->release_intro(1);
  subscribe_thread.join();
  EXPECT_EQ(mempool->impl()->intro_calls(), 1);
}

TEST_F(AuthServerTest, ForwardsChunkedKeyChangesWithoutChangingTheirContents)
{
  RpcServer<RecordingMempoolAuthRpc> mempool;
  const uint16_t port = mempool.start_server(0);
  x23::HostPort host_port;
  ASSERT_TRUE(host_port.parse(std::format("localhost:{}", port)));
  auto client = make_rpc_client<MempoolAuth1>(host_port)();
  ASSERT_TRUE(client.has_value());
  auth_server().set_mempool_client(std::move(*client));

  AddressAuthData auth_data = make_test_auth_data(1);
  auth_data.public_keys[1]->key = PublicKey(CryptographicScheme::MlDsa65);
  auth_data.public_keys[1]->key.mldsa65()->fill(0x5a);
  KeyChangeBatch expected;
  expected.push_back(
      KeyChange{.address = make_test_address(1),
                .auth_data = x23::Ptr<AddressAuthData>(auth_data)});
  expected.push_back(
      KeyChange{.address = make_test_address(2), .auth_data = nullptr});

  std::vector<KeyChangeBatch> chunks;
  chunks.push_back({expected[0]});
  chunks.emplace_back();
  chunks.push_back({expected[1]});
  auth_server().register_auth_data_updates(0, ChunkedVector<KeyChangeBatch>(
                                                  std::move(chunks)))();

  EXPECT_EQ(changes_received(*mempool->impl(), 0), expected);
  auto cached = auth_server().lookup_auth_data(0, expected[0].address)();
  ASSERT_TRUE(cached.has_value());
  EXPECT_EQ(cached.value()->second, auth_data);

  // An empty height is still forwarded, as one chunk with no changes.
  auth_server().register_auth_data_updates(1, KeyChangeBatch{})();
  const std::vector<KeyChangeChunk> received = mempool->impl()->chunks();
  ASSERT_EQ(received.size(), 2U);
  EXPECT_EQ(received.back().height, 1);
  EXPECT_TRUE(received.back().changes.empty());
}

// Regression test for #1448: lookup_auth_data waiters stranded when
// subscribe_to_auth_data_changes stores the initial height without broadcast.
TEST_F(AuthServerTest, SubscribeBroadcastWakesLookupWaiters)
{
  constexpr BlockHeight kIntroHeight = 5;
  ContractAddress address = make_test_address(10);

  RpcServer<SimpleDBAuthRpc> db_server(kIntroHeight);
  uint16_t port = db_server.start_server(0);
  std::string db_address = std::format("localhost:{}", port);
  dbauth_client_t dbauth_client = make_dbauth_client(db_address)().value();
  AuthServer auth_server(std::move(dbauth_client), NetworkHash{}, 16);

  std::atomic<bool> lookup_started = false;
  std::atomic<bool> lookup_finished = false;

  std::jthread lookup_thread([&] {
    lookup_started = true;
    lookup_started.notify_all();
    auto res = auth_server.lookup_auth_data(kIntroHeight, address)();
    lookup_finished = true;
    lookup_finished.notify_all();
  });

  lookup_started.wait(false);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_FALSE(lookup_finished.load());

  AuthCard card{};
  auth_server.subscribe_to_auth_data_changes(card)();

  lookup_finished.wait(false);
  EXPECT_TRUE(lookup_finished.load());

  lookup_thread.join();
}

// The forward to the mempool is a run of KeyChangeChunk records under the
// chunk bound that together carry every change of the height.
TEST_F(AuthServerTest, ForwardsAHeightToTheMempoolAsARunOfChunks)
{
  RpcServer<SimpleDBAuthRpc> db_server(/*intro_height=*/0);
  const uint16_t db_port = db_server.start_server(0);
  RpcServer<RecordingMempoolAuthRpc> mempool_server;
  const uint16_t mempool_port = mempool_server.start_server(0);
  AuthServer auth_server(
      make_dbauth_client(std::format("localhost:{}", db_port))().value(),
      NetworkHash{}, 16, /*max_key_changes_per_chunk=*/2);
  x23::HostPort mempool_host{"127.0.0.1", mempool_port};
  auth_server.set_mempool_client(
      make_rpc_client<MempoolAuth1>(mempool_host)().value());

  KeyChangeBatch key_changes;
  for (uint8_t i = 1; i <= 5; i++) {
    key_changes.push_back(
        KeyChange{.address = make_test_address(i), .auth_data = {}});
  }
  auth_server.register_auth_data_updates(1, key_changes)();

  const std::vector<KeyChangeChunk> chunks = mempool_server.impl()->chunks();
  ASSERT_EQ(chunks.size(), 3U);
  std::set<uint32_t> indices;
  size_t changes = 0;
  for (const KeyChangeChunk &chunk : chunks) {
    EXPECT_EQ(chunk.height, 1);
    EXPECT_EQ(chunk.chunk_count, 3U);
    EXPECT_LE(chunk.changes.size(), 2U);
    indices.insert(chunk.chunk_index);
    changes += chunk.changes.size();
  }
  EXPECT_EQ(indices, (std::set<uint32_t>{0, 1, 2}));
  EXPECT_EQ(changes, 5U);
}

TEST_F(AuthServerTest, CacheEntryLifetimeSurvivesReplacement)
{
  const ContractAddress address = make_test_address(101);
  AddressAuthData old_auth_data = make_test_auth_data(1);
  old_auth_data.last_written_height = 11;
  AddressAuthData new_auth_data = make_test_auth_data(2);
  new_auth_data.last_written_height = 22;

  mock_db().set(address, old_auth_data);
  mock_db().compute_key_changes_for_current_height();
  auth_server().register_auth_data_updates(0,
                                           mock_db().get_key_changes_at_height(
                                               0))();

  auto lookup = auth_server().lookup_auth_data(0, address)();
  ASSERT_TRUE(lookup.has_value());
  ASSERT_NE(lookup.value(), nullptr);
  ASSERT_TRUE(lookup.value()->second.has_value());

  auto retained_entry = std::move(lookup.value());
  const AddressAuthData *raw_ptr = &retained_entry->second.value();

  x23::Ptr<AddressAuthData> updated_auth_data;
  updated_auth_data.emplace(new_auth_data);
  KeyChangeBatch key_changes;
  key_changes.push_back(
      KeyChange{.address = address, .auth_data = std::move(updated_auth_data)});
  auth_server().register_auth_data_updates(1, std::move(key_changes))();

  EXPECT_EQ(raw_ptr->last_written_height, 11);
  EXPECT_EQ(retained_entry->second.value(), old_auth_data);
}

TEST_F(AuthServerTest, VerifyTransactionsBasicSmoke)
{
  const ContractAddress address = make_test_address(50);
  mock_db().set(address, make_test_auth_data(1));
  mock_db().compute_key_changes_for_current_height();
  auth_server().register_auth_data_updates(0,
                                           mock_db().get_key_changes_at_height(
                                               0))();

  SignedTransaction stx{};
  stx.tx.invocation.invoked_address = address;

  auto results = auth_server().verify_transactions(0, std::span(&stx, 1))();
  ASSERT_EQ(results.size(), 1);
}

// A wrapper over kMaxBytesSignedTransaction fails authentication before any
// signature work (#3844). The two txs differ only in calldata padding.
TEST_F(AuthServerTest, VerifyTransactionsRejectsOverCapWrapper)
{
  const ContractAddress address = make_test_address(51);
  auto [raw_pk, raw_sk] = ed25519_keygen();
  PublicKey pk(CryptographicScheme::Ed25519);
  pk.ed25519() = raw_pk;
  SecretKey sk(CryptographicScheme::Ed25519);
  sk.ed25519() = raw_sk;

  AddressAuthData auth_data{};
  auth_data.public_keys[0] = x23::Ptr<PublicKeyConfig>(
      new PublicKeyConfig{.key = pk, .max_weight = 100});
  auth_data.required_weight = 1;
  mock_db().set(address, auth_data);
  mock_db().compute_key_changes_for_current_height();
  auth_server().register_auth_data_updates(0,
                                           mock_db().get_key_changes_at_height(
                                               0))();

  auto sign = [&](const Transaction &tx) {
    SignedTransaction stx{.tx = tx};
    DecoratedSignature sig;
    sig.public_key_id = 0;
    sig.signature = Signature(CryptographicScheme::Ed25519);
    sig.signature.ed25519() =
        ed25519_sign(sk.ed25519(),
                     transaction_signature_preimage(kNetworkHash, tx))
            .value();
    stx.signatures.push_back(sig);
    return stx;
  };

  Transaction tx{};
  tx.invocation.invoked_address = address;
  AuthClaim claim(AuthClaimType::kSourceAddressAuthData);
  claim.source_address_claim().allowed_keys = 1;
  claim.source_address_claim().required_weight = 1;
  tx.auth_claim = claim;

  const size_t base = x23::xdr_size(sign(tx));
  ASSERT_LE(base, kMaxBytesSignedTransaction);
  tx.invocation.calldata.resize(kMaxBytesSignedTransaction - base, 0);
  const SignedTransaction at_cap = sign(tx);
  ASSERT_EQ(x23::xdr_size(at_cap), kMaxBytesSignedTransaction);

  tx.invocation.calldata.resize(tx.invocation.calldata.size() + 4, 0);
  const SignedTransaction over_cap = sign(tx);
  ASSERT_GT(x23::xdr_size(over_cap), kMaxBytesSignedTransaction);

  std::array<SignedTransaction, 2> stxs{at_cap, over_cap};
  auto results = auth_server().verify_transactions(0, std::span(stxs))();
  ASSERT_EQ(results.size(), 2);
  EXPECT_EQ(results[0], AuthErrorCode::kAuthSuccess);
  EXPECT_EQ(results[1], AuthErrorCode::kAuthFailed);

  // The batch path applies the same gate.
  EXPECT_EQ(auth_server().verify_batch(0, {at_cap})(),
            AuthErrorCode::kAuthSuccess);
  EXPECT_EQ(auth_server().verify_batch(0, {at_cap, over_cap})(),
            AuthErrorCode::kAuthFailed);
}

TEST_F(AuthServerTest, VerifyTransactionsSurvivesConcurrentCacheReplacement)
{
  const ContractAddress address = make_test_address(50);
  mock_db().set(address, make_test_auth_data(1));
  mock_db().compute_key_changes_for_current_height();
  auth_server().register_auth_data_updates(0,
                                           mock_db().get_key_changes_at_height(
                                               0))();

  SignedTransaction stx{};
  stx.tx.invocation.invoked_address = address;

  std::atomic<BlockHeight> current_h = 0;
  std::atomic<bool> done = false;

  std::jthread replacer([&] {
    for (BlockHeight h = 1; !done.load(std::memory_order_relaxed); h++) {
      x23::Ptr<AddressAuthData> ptr;
      ptr.emplace(make_test_auth_data(static_cast<uint8_t>((h % 20) + 1)));
      KeyChangeBatch changes;
      changes.push_back(
          KeyChange{.address = address, .auth_data = std::move(ptr)});
      auth_server().register_auth_data_updates(h, std::move(changes))();
      current_h.store(h, std::memory_order_release);
    }
  });

  for (int i = 0; i < 1000; i++) {
    BlockHeight h = current_h.load(std::memory_order_acquire);
    auth_server().verify_transactions(h, std::span(&stx, 1))();
  }
  done = true;
}

// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace hogd
