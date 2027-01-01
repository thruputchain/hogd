#include "auth_change_subscription_manager.h"

#include <algorithm>
#include <cassert>
#include <memory>
#include <optional>
#include <span>
#include <sys/socket.h>
#include <utility>
#include <vector>

#include "auth_card.hh"
#include "auth_rpc.hh"
#include "hogd/base/async_join.h"
#include "hogd/base/chunk_items.h"
#include "hogd/base/chunk_position.h"
#include "hogd/base/chunk_run_sender.h"
#include "hogd/base/coropoll.h"
#include "hogd/base/key_change_chunk_view.h"
#include "hogd/base/log.h"
#include "hogd/base/perthread.h"
#include "hogd/base/rpc_client.h"
#include "hogd/base/rpc_message_size.h"
#include "hogd/base/types.h"
#include "rpc_types.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/corosync.h"
#include "x23/format.h"
#include "x23/refcnt.h"
#include "x23/serialize.h"
#include "x23/sockio.h"

namespace hogd {

x23::Async<std::vector<AuthChangeSubscriptionManager::client_ref_t>>
AuthChangeSubscriptionManager::snapshot_subscribers()
{
  std::vector<client_ref_t> clients;
  x23::CoroGuard guard;
  co_await guard(lock_);
  clients.reserve(auth_db_clients_.size());
  for (const auto &[_, client] : auth_db_clients_)
    clients.push_back(client.__send_call);
  co_return clients;
}

x23::Detached
AuthChangeSubscriptionManager::detached_publish_snapshot(BlockID id,
                                                         BlockID parent,
                                                         BlockHeight height,
                                                         KeyChangeBatch changes)
{
  x23::RefPtr lifetime(inhibit_);
  co_await default_threadpool().bg();
  auto clients = co_await snapshot_subscribers();
  std::vector<x23::Async<void>> sends;
  sends.reserve(clients.size());
  for (auto &client : clients) {
    sends.push_back(
        send_snapshot(std::move(client), id, parent, height, changes));
  }
  co_await AsyncJoin::all(sends);
}

x23::Async<void>
AuthChangeSubscriptionManager::send_snapshot(
    client_ref_t client, BlockID id, BlockID parent, BlockHeight height,
    const KeyChangeBatch &changes) const
{
  const auto limit = max_key_changes_per_chunk_;
  const auto count = std::max<size_t>(1, (changes.size() + limit - 1) / limit);
  const std::span<const KeyChange> all(changes.data(), changes.size());
  AuthDB1::try_client auth{std::move(client)};
  for (size_t i = 0; i < count; ++i) {
    const auto offset = i * limit;
    const auto piece =
        all.subspan(offset, std::min(limit, all.size() - offset));
    const KeyChangeChunkView chunk{.height = height,
                                   .chunk_index = static_cast<uint32_t>(i),
                                   .chunk_count = static_cast<uint32_t>(count),
                                   .changes = ChunkItems<KeyChange>(
                                       std::span(&piece, 1))};
    auto result = co_await auth.authdb_stage_snapshot_auth(id, parent, chunk);
    if (!result || !*result) {
      warn("Auth subscriber did not accept snapshot {} chunk {}", id, i);
      if (auto status = co_await auth.authdb_discard_snapshot_auth(id, height);
          !status)
        warn("Auth snapshot {} discard failed: {}", id, status.error());
      co_return;
    }
  }
}

x23::Async<void>
AuthChangeSubscriptionManager::discard_snapshot(BlockID id, BlockHeight height)
{
  auto clients = co_await snapshot_subscribers();
  for (const auto &client : clients) {
    AuthDB1::try_client auth{client};
    if (auto status = co_await auth.authdb_discard_snapshot_auth(id, height);
        !status)
      warn("Auth snapshot {} discard failed: {}", id, status.error());
  }
}

x23::Async<x23::XdrStatus<void>>
AuthChangeSubscriptionManager::ForwardKeyChangeChunk::operator()(
    ChunkPosition position, ChunkItems<KeyChange> changes)
{
  // The record is serialized from [changes] in place, before the call first
  // suspends.
  const KeyChangeChunkView view{.height = height,
                                .chunk_index = position.index,
                                .chunk_count = position.count,
                                .changes = changes};
  return AuthDB1::try_client{client.__send_call}
      .authdb_forward_key_changes_chunk(view);
}

x23::Detached
AuthChangeSubscriptionManager::detached_publish_auth_changes(
    BlockHeight height, PerThread<KeyChangeBatch> key_changes)
{
  // NOLINTNEXTLINE(readability-identifier-naming)
  x23::RefPtr _inhibit(inhibit_);
  co_await default_threadpool().bg();
  co_await publish_auth_changes(height, std::move(key_changes));
}

x23::Async<void>
AuthChangeSubscriptionManager::publish_auth_changes(
    BlockHeight height, PerThread<KeyChangeBatch> key_changes)
{
  // Each thread's batch is a part of the run as it is; the chunks are
  // serialized straight from these, so they live until every run is done.
  std::vector<KeyChangeBatch> parts;
  {
    auto ul = key_changes.lock_threads();
    key_changes.for_each(ul, [&parts](KeyChangeBatch &batch) {
      parts.push_back(std::move(batch));
    });
  }

  auto pending = co_await start_forward_key_changes(height, parts);

  for (auto &[card, client_ref, sender, future] : pending) {
    if (auto status = co_await future; !status) {
      error("AuthChangeSubscriptionManager: Bad response from auth server {}: "
            "{}.  Closing connection.",
            x23::show(card), status.error());
      co_await erase_client_if_stale(card, client_ref.get());
    }
  }
}

x23::Async<std::optional<AuthChangeSubscriptionManager::auth_db_client_t>>
AuthChangeSubscriptionManager::create_client(const sockaddr_storage &address,
                                             const AuthCard &card)
{
  // Match the auth service's inbound cap (hog_auth.cc sets its AuthDBRpc
  // server's max_message_size_ to a large value). Key changes go out as
  // KeyChangeChunk records sized under the default 16 MiB cap, so this is
  // headroom rather than a requirement; the whole-batch forward it was added
  // for (issue #3146) is gone.
  auto client =
      co_await make_rpc_client<AuthDB1>(address, false, kBulkRpcMaxMessageSize);
  if (!client) {
    error("AuthChangeSubscriptionManager: Failed to create RPC client for "
          "{}: {}",
          card.address_for_db, client.error().error_code().message());
    co_return std::nullopt;
  }
  co_return std::move(*client);
}

x23::Async<std::optional<BlockHeight>>
AuthChangeSubscriptionManager::add_full_auth_change_subscriber(AuthCard card)
{

  x23::HostPort helper;
  if (!helper.parse(card.address_for_db)) {
    error("AuthChangeSubscriptionManager: Failed to parse address {}",
          card.address_for_db);
    co_return std::nullopt;
  }

  auto addr = helper.to_addr(/*dns=*/true);
  if (!addr) {
    error("AuthChangeSubscriptionManager: Failed to convert address {} to "
          "sockaddr_storage",
          card.address_for_db);
    co_return std::nullopt;
  }

  std::optional<auth_db_client_t> client = co_await create_client(*addr, card);
  if (!client) {
    error("AuthChangeSubscriptionManager: Failed to create client for {} on "
          "address {}",
          card.address_for_db, x23::show_ipaddr(*addr));
    co_return std::nullopt;
  }

  co_return co_await insert_client(std::move(card), std::move(*client));
}

x23::Async<std::vector<AuthChangeSubscriptionManager::PendingPublish>>
AuthChangeSubscriptionManager::start_forward_key_changes(
    BlockHeight height, const std::vector<KeyChangeBatch> &parts)
{
  std::vector<PendingPublish> pending;

  x23::CoroGuard guard;
  co_await guard(lock_);

  // Record the watermark under lock_, in the same critical section that
  // captures the subscriber set. A subscriber inserted after this point has
  // missed height [height]; insert_client reports this watermark so the intro
  // height can cover it rather than parking on it forever (issue #2814).
  // Detached publishes can run out of order, so take the max, not the last.
  last_published_height_ = std::max(last_published_height_, height);

  // A run's chunks are serialized and sent on the pool, so a failure, such as
  // a record over the cap, reaches the caller through the future rather than
  // here.
  pending.reserve(auth_db_clients_.size());
  for (auto &[card, client] : auth_db_clients_) {
    auto sender = std::make_unique<KeyChangeRunSender>(
        parts, max_key_changes_per_chunk_,
        ForwardKeyChangeChunk{.client = client, .height = height});
    auto future = sender->try_send();
    pending.push_back(PendingPublish{.card = card,
                                     .client_ref = client.__send_call,
                                     .sender = std::move(sender),
                                     .future = std::move(future)});
  }
  co_return pending;
}

x23::Async<void>
AuthChangeSubscriptionManager::erase_client_if_stale(
    const AuthCard &card, const rpc_stream_t *expected_client_id)
{
  x23::CoroGuard guard;
  co_await guard(lock_);
  auto it = auth_db_clients_.find(card);
  if (it != auth_db_clients_.end() &&
      it->second.__send_call.get() == expected_client_id) {
    auth_db_clients_.erase(it);
  }
}

x23::Async<BlockHeight>
AuthChangeSubscriptionManager::insert_client(AuthCard card,
                                             auth_db_client_t client)
{
  x23::CoroGuard guard;
  co_await guard(lock_);
  auth_db_clients_.erase(card);
  [[maybe_unused]] auto [_, inserted] =
      auth_db_clients_.emplace(std::move(card), std::move(client));
  assert(inserted);
  co_return last_published_height_;
}

} // namespace hogd
