#include <gtest/gtest.h>

#include <atomic>
#include <format>
#include <memory>

#include "auth_card.hh"
#include "auth_rpc.hh"
#include "hogd/base/perthread.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/auth_change_subscription_manager.h"
#include "x23/serialize.h" // NOLINT(misc-include-cleaner)

namespace hogd {
namespace {

struct AuthChangeRecorder {
  using rpc_service = AuthDB1;
  std::atomic<unsigned> calls{0};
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
