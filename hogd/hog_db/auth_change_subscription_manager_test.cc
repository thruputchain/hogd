#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <format>
#include <memory>
#include <mutex>
#include <semaphore>
#include <utility>
#include <vector>

#include "auth_card.hh"
#include "auth_rpc.hh"
#include "hogd/base/perthread.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/auth_change_subscription_manager.h"
#include "rpc_types.hh"
#include "types.hh"
#include "x23/serialize.h" // NOLINT(misc-include-cleaner)

namespace hogd {
namespace {

struct AuthChangeRecorder {
  using rpc_service = AuthDB1;
  std::atomic<unsigned> calls{0};
  std::mutex mutex;
  std::vector<KeyChangeChunk> staged;
  std::vector<BlockID> discarded;
  std::binary_semaphore delivered{0};
  std::atomic<bool> reject_snapshot{false};

  bool authdb_stage_snapshot_auth(BlockID id, BlockID parent,
                                  KeyChangeChunk chunk)
  {
    std::scoped_lock guard(mutex);
    EXPECT_EQ(id, 12U);
    EXPECT_EQ(parent, 11U);
    staged.push_back(std::move(chunk));
    if (staged.size() == staged.back().chunk_count)
      delivered.release();
    return !reject_snapshot.load();
  }

  void authdb_discard_snapshot_auth(BlockID id, BlockHeight height)
  {
    EXPECT_EQ(height, 7);
    std::scoped_lock guard(mutex);
    discarded.push_back(id);
  }

#ifdef __cpp_exceptions
  std::atomic<bool> reject{false};
#endif

  void authdb_forward_key_changes_chunk(const KeyChangeChunk & /*chunk*/)
  {
    calls.fetch_add(1);
#ifdef __cpp_exceptions
    if (reject.load()) {
      throw x23::XdrBadInput("chunk refused");
    }
#endif
  }
};

class AuthChangeSubscriptionManagerTest : public testing::Test {
protected:
  static AuthCard card(uint16_t port)
  {
    return AuthCard{
        .protocol = {},
        .upid = {},
        .address_for_db = std::format("127.0.0.1:{}", port).c_str(),
        .address_for_mempool = {},
    };
  }
};

TEST_F(AuthChangeSubscriptionManagerTest, StagesOrderedChunksAndDiscardsOnBoth)
{
  RpcServer<AuthChangeRecorder> first, second;
  AuthChangeSubscriptionManager manager(1);
  KeyChangeBatch changes{{ContractAddress{1}, nullptr},
                         {ContractAddress{2}, nullptr}};
  for (auto *server : {&first, &second}) {
    const auto port = server->start_server(x23::HostPort{"127.0.0.1", 0});
    ASSERT_TRUE(manager.add_full_auth_change_subscriber(card(port))());
  }

  manager.detached_publish_snapshot(12, 11, 7, changes);
  for (auto *server : {&first, &second}) {
    ASSERT_TRUE(
        server->impl()->delivered.try_acquire_for(std::chrono::seconds(5)));
  }
  manager.discard_snapshot(12, 7)();
  for (auto *server : {&first, &second}) {
    auto *recorder = server->impl();
    std::scoped_lock guard(recorder->mutex);
    EXPECT_EQ(recorder->calls.load(), 0U);
    ASSERT_EQ(recorder->staged.size(), changes.size());
    for (size_t i = 0; i < changes.size(); ++i) {
      const auto &chunk = recorder->staged[i];
      EXPECT_EQ(chunk.height, 7);
      EXPECT_EQ(chunk.chunk_index, i);
      EXPECT_EQ(chunk.chunk_count, changes.size());
      EXPECT_EQ(chunk.changes, KeyChangeBatch{changes[i]});
    }
    EXPECT_EQ(recorder->discarded, std::vector<BlockID>{12});
  }
}

TEST_F(AuthChangeSubscriptionManagerTest,
       RejectionDiscardsOnlyTheFailedDelivery)
{
  RpcServer<AuthChangeRecorder> rejecting, healthy;
  rejecting.impl()->reject_snapshot.store(true);
  {
    AuthChangeSubscriptionManager manager(1);
    for (auto *server : {&rejecting, &healthy}) {
      const auto port = server->start_server(x23::HostPort{"127.0.0.1", 0});
      ASSERT_TRUE(manager.add_full_auth_change_subscriber(card(port))());
    }
    manager.detached_publish_snapshot(12, 11, 7,
                                      {{ContractAddress{1}, nullptr},
                                       {ContractAddress{2}, nullptr}});
  }
  {
    auto *failed = rejecting.impl();
    std::scoped_lock guard(failed->mutex);
    EXPECT_EQ(failed->staged.size(), 1U);
    EXPECT_EQ(failed->discarded, std::vector<BlockID>{12});
  }
  auto *accepted = healthy.impl();
  std::scoped_lock guard(accepted->mutex);
  EXPECT_EQ(accepted->staged.size(), 2U);
  EXPECT_TRUE(accepted->discarded.empty());
}

TEST_F(AuthChangeSubscriptionManagerTest, PublishesToEverySubscriber)
{
  RpcServer<AuthChangeRecorder> first, second;
  const auto first_card =
      card(first.start_server(x23::HostPort{"127.0.0.1", 0}));
  const auto second_card =
      card(second.start_server(x23::HostPort{"127.0.0.1", 0}));
  AuthChangeSubscriptionManager manager;
  ASSERT_TRUE(manager.add_full_auth_change_subscriber(first_card)());
  ASSERT_TRUE(manager.add_full_auth_change_subscriber(second_card)());
  manager.publish_auth_changes(1, PerThread<KeyChangeBatch>{})();
  EXPECT_EQ(first.impl()->calls.load(), 1U);
  EXPECT_EQ(second.impl()->calls.load(), 1U);
}

TEST_F(AuthChangeSubscriptionManagerTest,
       ClosedSubscriberDoesNotPreventOtherSubscribers)
{
  auto closing = std::make_unique<RpcServer<AuthChangeRecorder>>();
  RpcServer<AuthChangeRecorder> healthy;
  const auto closing_card =
      card(closing->start_server(x23::HostPort{"127.0.0.1", 0}));
  const auto healthy_card =
      card(healthy.start_server(x23::HostPort{"127.0.0.1", 0}));
  AuthChangeSubscriptionManager manager;
  ASSERT_TRUE(manager.add_full_auth_change_subscriber(closing_card)());
  ASSERT_TRUE(manager.add_full_auth_change_subscriber(healthy_card)());
  closing.reset();
  manager.publish_auth_changes(1, PerThread<KeyChangeBatch>{})();
  EXPECT_EQ(healthy.impl()->calls.load(), 1U);
}

#ifdef __cpp_exceptions
TEST_F(AuthChangeSubscriptionManagerTest,
       FailedSubscriberIsRemovedUntilReintroduced)
{
  RpcServer<AuthChangeRecorder> failing;
  failing.impl()->reject.store(true);
  RpcServer<AuthChangeRecorder> healthy;
  const auto failing_card =
      card(failing.start_server(x23::HostPort{"127.0.0.1", 0}));
  const auto healthy_card =
      card(healthy.start_server(x23::HostPort{"127.0.0.1", 0}));
  AuthChangeSubscriptionManager manager;
  ASSERT_TRUE(manager.add_full_auth_change_subscriber(failing_card)());
  ASSERT_TRUE(manager.add_full_auth_change_subscriber(healthy_card)());
  manager.publish_auth_changes(1, PerThread<KeyChangeBatch>{})();
  EXPECT_EQ(failing.impl()->calls.load(), 1U);
  EXPECT_EQ(healthy.impl()->calls.load(), 1U);

  failing.impl()->reject.store(false);
  manager.publish_auth_changes(2, PerThread<KeyChangeBatch>{})();
  EXPECT_EQ(failing.impl()->calls.load(), 1U);
  EXPECT_EQ(healthy.impl()->calls.load(), 2U);

  ASSERT_TRUE(manager.add_full_auth_change_subscriber(failing_card)());
  manager.publish_auth_changes(3, PerThread<KeyChangeBatch>{})();
  EXPECT_EQ(failing.impl()->calls.load(), 2U);
  EXPECT_EQ(healthy.impl()->calls.load(), 3U);
}
#endif

} // namespace
} // namespace hogd
