#pragma once

#include <chrono>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "address_auth.hh"
#include "auth_card.hh"
#include "auth_rpc.hh"
#include "hogd/base/chunk_items.h"
#include "hogd/base/chunk_position.h"
#include "hogd/base/chunk_run_assembler.h"
#include "hogd/base/chunk_run_sender.h"
#include "hogd/base/chunked_vector.h"
#include "hogd/base/key_change_chunk_view.h"
#include "hogd/base/log.h"
#include "hogd/base/os.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_auth/auth_data_cache.h"
#include "hogd/hog_auth/dbauth_client.h"
#include "hogd/hog_auth/status.h"
#include "rpc_types.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/corosync.h"
#include "x23/mvar.h"
#include "x23/rpc.h"
#include "x23/serialize.h"

namespace hogd {

using sched_auth_client_t =
    MempoolAuth1::client<x23::RpcStream<x23::RpcLogger>::ClientRef>;

using AuthCacheEntry =
    std::shared_ptr<std::pair<BlockHeight, std::optional<AddressAuthData>>>;

class AuthServer {
public:
  static constexpr size_t kMaxLookupBatchesInFlight = 4;

  // [max_key_changes_per_chunk] is a test seam; production uses the default.
  explicit AuthServer(
      dbauth_client_t &&dbauth_client, NetworkHash network_hash,
      int bucket_size = 1'048'576,
      size_t max_key_changes_per_chunk = kMaxKeyChangesPerChunk,
      std::chrono::milliseconds snapshot_wait_timeout = std::chrono::seconds(5))
    : auth_data_cache_(bucket_size), dbauth_client_(std::move(dbauth_client)),
      snapshot_wait_timeout_(snapshot_wait_timeout),
      network_hash_(network_hash),
      max_key_changes_per_chunk_(max_key_changes_per_chunk)
  {}

  NetworkHash const &network_hash() const { return network_hash_; }

  // Fewest transactions in a verify_transactions() chunk; a call that fits in
  // one chunk is verified on the calling coroutine, without a hop. The mempool
  // sends calls of MempoolCoordinatorRpc::kAuthRpcTxs transactions to match.
  static constexpr size_t kMinTxsPerVerifyChunk = 256;

  // The height supplied here should be the height returned by
  // DB::get_dbtip().height. That height is the count of the number of blocks
  // that have been committed.
  x23::Async<AuthErrorCodeBatch>
  verify_transactions(BlockHeight height,
                      std::span<const SignedTransaction> txs,
                      size_t max_parallelism = 1);
  bool stage_snapshot_auth(BlockID id, BlockID parent, KeyChangeChunk chunk);
  void discard_snapshot_auth(BlockID id, BlockHeight height);

  x23::Async<AuthErrorCodeBatch>
  verify_snapshot_transactions(BlockHeight tip_height, BlockID tip,
                               BlockID parent,
                               std::span<const SignedTransaction> txs);
  x23::Async<AuthErrorCode> verify_batch(BlockHeight height,
                                         SignedTransactionBatch txs);

  x23::Async<AuthStatus<AuthCacheEntry>>
  lookup_auth_data(BlockHeight height, ContractAddress address);

  // lookup_auth_data()'s answer when it is a cache hit that needs no wait:
  // [address]'s cached entry if this server has reached [height] and the entry
  // is valid there, else nullptr. Callers fall back to lookup_auth_data(),
  // which waits for [height], reads the db, or reports a stale height, so a
  // batch of cache hits costs no coroutine per account.
  AuthCacheEntry try_cached_auth_data(BlockHeight height,
                                      const ContractAddress &address);

  // Applies a committed block's key changes to the cache, then forwards them
  // to the mempool as a run of KeyChangeChunk records. Forwards of consecutive
  // heights may overlap; the mempool applies them in height order.
  // [key_changes] is the run of chunks the block arrived in, or a
  // plain batch. This method can be called in any order.  However, it is
  // vital for cache integrity that batches of block updates are only added to
  // the auth cache in strictly increasing order, with no gaps. The CoroFutex
  // manages this. During initialization from an empty cache, if we get two
  // blocks of updates concurrently, we might process the second before the
  // first.  In this case, the first will be dropped.
  x23::Async<void>
  register_auth_data_updates(BlockHeight height,
                             ChunkedVector<KeyChangeBatch> key_changes);

  x23::Async<void> subscribe_to_auth_data_changes(AuthCard card);

  // Subscribes to the db's auth-data changes, then registers with the mempool
  // through the client given to [set_mempool_client]. The mempool starts
  // serving the coordinator once auth registers, so registering only after the
  // subscription keeps a block from committing before it; that block's
  // changes would otherwise never reach the mempool (issue #1927). Fails
  // without subscribing if no mempool client was set.
  x23::Async<IntroAuthResult> subscribe_and_register(AuthCard card);

  void set_mempool_client(sched_auth_client_t &&client)
  {
    CHECK(!mempool_client_);
    mempool_client_.emplace(std::move(client));
  }

private:
  using AuthDataByAccount =
      std::unordered_map<ContractAddress, AuthCacheEntry, SipHash24Hasher>;

  // Collect the remaining cache misses, retaining preceding cache snapshots.
  x23::Async<void>
  gather_missing_auth_data(BlockHeight height,
                           std::span<const SignedTransaction> txs,
                           size_t first_missing, AuthDataByAccount &auth_data,
                           AuthErrorCodeBatch &results);

  x23::Async<BlockHeight> wait_for_height(BlockHeight height);

  // A successful null pointer means the DB must be queried. A non-null entry
  // (including a cached missing account) or an error is already conclusive.
  AuthStatus<AuthCacheEntry> check_auth_cache(BlockHeight height,
                                              BlockHeight current_height,
                                              const ContractAddress &address);

  // [address]'s cached entry if it is valid at [height], else nullptr. The
  // caller must have seen this server reach [height].
  AuthCacheEntry cached_entry_at(BlockHeight height,
                                 const ContractAddress &address);

  // Issues one chunk of [height]'s run to the mempool.
  struct ForwardKeyChangeChunk {
    sched_auth_client_t client;
    BlockHeight height;

    [[nodiscard]] x23::Async<x23::XdrStatus<void>>
    operator()(ChunkPosition position, ChunkItems<KeyChange> changes);
  };

  // Sends [height]'s changes to the mempool as a run of KeyChangeChunk
  // records.
  x23::Async<void>
  forward_key_changes(BlockHeight height,
                      const ChunkedVector<KeyChangeBatch> &key_changes);

  // If the auth data cache contains data for a ContractAddress, then that data
  // must be valid for a block height at least as recent as the current height.
  AuthDataCache auth_data_cache_;
  DBAuthClient dbauth_client_;

  struct Snapshot {
    BlockID parent;
    BlockHeight height;
    uint32_t chunks;
    uint32_t received = 0;
    std::unordered_map<ContractAddress, x23::Ptr<AddressAuthData>,
                       SipHash24Hasher>
        changes;
  };
  struct SnapshotWait {
    x23::CoroFutex<uint64_t> generation{0};
    BlockID missing{};
    void wake();
    static x23::Detached expire(std::weak_ptr<SnapshotWait> waiter,
                                std::chrono::milliseconds timeout);
  };

  struct SnapshotCache {
    std::unordered_map<BlockID, std::shared_ptr<Snapshot>> layers;
    // An abandon can outrun the first chunk of a block.
    std::unordered_map<BlockID, BlockHeight> discarded;
    std::unordered_set<std::shared_ptr<SnapshotWait>> waiters;
    void discard(BlockID id, BlockHeight height);
    void advance(BlockHeight height);
  };
  x23::MVar<SnapshotCache> snapshots_;
  const std::chrono::milliseconds snapshot_wait_timeout_;

  using SnapshotPath = std::vector<std::shared_ptr<const Snapshot>>;
  x23::Async<AuthStatus<SnapshotPath>>
  wait_for_snapshot(BlockHeight tip_height, BlockID tip, BlockID parent);

  // When initializing from an empty cache: whichever register_auth_data_updates
  // call arrives first will swap the current height to kInitializing.  Any
  // other pending calls will wait before proceeding.
  constexpr static BlockHeight kUninitializedHeight =
      std::numeric_limits<BlockHeight>::max();
  constexpr static BlockHeight kInitializing = kUninitializedHeight - 1;

  // Used to stall incoming requests until the updates from the db are present,
  // and to sequence potentially out of order updates from the db.
  x23::CoroFutex<BlockHeight> current_height_futex_{kUninitializedHeight};

  std::optional<sched_auth_client_t> mempool_client_;

  const NetworkHash network_hash_;
  const size_t max_key_changes_per_chunk_;
};

class AuthDBRpc {
public:
  using rpc_service = AuthDB1;

  x23::Async<bool> authdb_stage_snapshot_auth(BlockID id, BlockID parent,
                                              KeyChangeChunk chunk)
  {
    CHECK_PTR(auth_server_);
    co_return auth_server_->stage_snapshot_auth(id, parent, std::move(chunk));
  }

  x23::Async<void> authdb_discard_snapshot_auth(BlockID id, BlockHeight height)
  {
    CHECK_PTR(auth_server_);
    auth_server_->discard_snapshot_auth(id, height);
    co_return;
  }

  AuthDBRpc() = default;

  void set_auth_server(AuthServer &auth_server)
  {
    CHECK_NULL(auth_server_);
    auth_server_ = &auth_server;
  }

  // Collects the run of chunks hog_db sends for a committed block and hands
  // the auth server the whole height once, so its ordered-height gate keeps
  // seeing one update per height. Chunks may arrive in any order and the runs
  // of several heights may interleave.
  x23::Async<void> authdb_forward_key_changes_chunk(KeyChangeChunk chunk)
  {
    CHECK_PTR(auth_server_);

    std::optional<KeyChangeRunAssembler::Run> run =
        run_assembler_.push(chunk.height,
                            ChunkPosition{.index = chunk.chunk_index,
                                          .count = chunk.chunk_count},
                            std::move(chunk.changes));
    if (run.has_value()) {
      co_await auth_server_->register_auth_data_updates(run->key,
                                                        std::move(run->parts));
    }
  }

  x23::Async<void> subscribe_to_auth_data_changes(AuthCard card)
  {
    CHECK_PTR(auth_server_);

    return auth_server_->subscribe_to_auth_data_changes(std::move(card));
  }

private:
  using KeyChangeRunAssembler = ChunkRunAssembler<BlockHeight, KeyChangeBatch>;

  AuthServer *auth_server_ = nullptr;
  KeyChangeRunAssembler run_assembler_;
};

static_assert(is_AuthDB1<AuthDBRpc *, x23::Async>);

class AuthMempoolRpc {
public:
  using rpc_service = AuthMempool1;

  x23::Async<AuthErrorCodeBatch>
  authmempool_verify_snapshot_transactions(SnapshotAuthParent parent,
                                           SignedTransactionBatch txs)
  {
    CHECK_PTR(auth_server_);
    co_return co_await auth_server_->verify_snapshot_transactions(
        parent.tip_height, parent.tip, parent.parent,
        std::span<const SignedTransaction>(txs.data(), txs.size()));
  }

  AuthMempoolRpc() = default;

  void set_auth_server(AuthServer &auth_server)
  {
    CHECK_NULL(auth_server_);
    auth_server_ = &auth_server;
  }

  x23::Async<AuthErrorCodeBatch>
  authmempool_verify_transactions(BlockHeight height,
                                  SignedTransactionBatch txs)
  {
    CHECK_PTR(auth_server_);

    // The txs object is valid until the end of the coroutine.
    // Because auth_server_->verify_transactions does not hold onto the txs
    // input after verify_transactions returns, it is safe to pass a span to it.
    co_return co_await auth_server_->verify_transactions(
        height, std::span<const SignedTransaction>(txs.begin(), txs.end()),
        /*max_parallelism=*/available_parallelism());
  }

  x23::Async<AuthErrorCode> authmempool_verify_batch(BlockHeight height,
                                                     SignedTransactionBatch txs)
  {
    CHECK_PTR(auth_server_);

    return auth_server_->verify_batch(height, std::move(txs));
  }

private:
  AuthServer *auth_server_ = nullptr;
};
static_assert(is_AuthMempool1<AuthMempoolRpc *, x23::Async>);

} // namespace hogd
