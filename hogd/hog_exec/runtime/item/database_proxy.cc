#include "hogd/hog_exec/runtime/item/database_proxy.h"

#include <algorithm>
#include <cassert>
#include <exception>
#include <format>
#include <optional>
#include <random>
#include <set>
#include <type_traits>
#include <utility>
#include <variant>

#include "address_auth.hh"
#include "auth_claim.hh"
#include "contract.hh"
#include "db_conflict.hh"
#include "executor_to_db_rpc.hh"
#include "ffi_enums.hh"
#include "hogd/base/compiler.h"
#include "hogd/base/coropoll.h"
#include "hogd/base/inflight_calls.h"
#include "hogd/base/log.h"
#include "hogd/base/rpc_client.h"
#include "hogd/base/types.h"
#include "hogd/debug/key_type_check.h"
#include "hogd/hog_exec/common/limits.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/borrowed_contract_batch.h"
#include "hogd/hog_exec/runtime/item/db_connection_map.h"
#include "retrocausal_queue.hh"
#include "rpc_types.hh"
#include "sched_exec.hh"
#include "storage_item.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/cpumap.h"
#include "x23/rpc_msg.hh"
#include "x23/serialize.h"
#include "x23/sockio.h"
#include "x23/vec.h"
#include "x23/x23.h" // x23::union_visit_arm

namespace hogd {

namespace {

// Report a transport failure escaping an RPC body and leave the caller with a
// structured Unrecoverable.
//
// Nothing thrown by the client may leave a DatabaseProxy body.  Callers hold
// x23::CoroLocks across these calls -- SnapshotStorageItem::rcq_mtx_ and the
// view gateway's view_state_lock_ -- and every one of them is written to leave
// through co_await g.reset_and_return(...).  An exception unwinding past them
// would instead run ~CoroGuard, which resumes the next waiter as a nested call
// on the unwinding stack; under contention that builds the unbounded
// unlock->resume chain those locks document, and overruns the worker stack.
// Several of these also run on detached executor workers, where an escaping
// exception terminates hog_exec outright.
//
// What is contained: x23::XdrBadInput (client-side, an oversized request),
// x23::XdrCallFailed (server-side SYSTEM_ERR), x23::XdrException (a connection
// closed before the reply, or a reply that would not decode), and
// std::bad_alloc (local OOM while serializing).  The diagnostic itself
// allocates while formatting and can throw again under the same memory
// pressure, so it falls back to the no-allocation reporter (cf.
// syscall_invoke.cc, #2719).
void
report_rpc_failure(const char *method, std::exception const &e) noexcept
{
  try {
    error("Unrecoverable: {} failed (transport/serialization/allocation "
          "failure): {}",
          method, e.what());
  } catch (...) {
    report_dropped_log("DatabaseProxy RPC failure diagnostic");
  }
}

// Maps an RPC reply to a SystemStatus, one member per reply shape.
class RpcReply {
public:
  RpcReply() = delete;

  // The reply codes no RPC expects: kRPCBadBlockID means the chain has moved
  // past the block, which abandons it; anything else is a fault.
  static SystemError unexpected(RPCError err)
  {
    if (err == RPCError::kRPCBadBlockID) {
      return SystemError{SystemErrorCode::Abandon};
    }
    error("Unrecoverable: Received unhandled error type from RPC: {}", err);
    return SystemError{SystemErrorCode::Unrecoverable};
  }

  // The reply of an RPC that returns nothing.
  static SystemStatus<void> void_result(RPCError err)
  {
    if (err == RPCError::kRPCNone) {
      return {};
    }
    return unexpected(err);
  }

  // The reply of a lookup, where kRPCNotFound and kRPCStorageWriteFailed mean
  // nothing is stored there.
  template<typename Reply>
  static auto optional(Reply &res)
      -> SystemStatus<std::optional<std::remove_cvref_t<decltype(get<1>(res))>>>
  {
    switch (res.error()) {
    case RPCError::kRPCNone:
      return std::make_optional(std::move(get<1>(res)));
    case RPCError::kRPCNotFound:
    case RPCError::kRPCStorageWriteFailed:
      return std::nullopt;
    default:
      return unexpected(res.error());
    }
  }

  // The reply of an RPC that always answers with a value.
  template<typename Reply>
  static auto required(Reply &res)
      -> SystemStatus<std::remove_cvref_t<decltype(get<1>(res))>>
  {
    if (res.error() == RPCError::kRPCNone) {
      return std::move(get<1>(res));
    }
    return unexpected(res.error());
  }
};

} // namespace

DatabaseProxy::DatabaseProxy(DatabaseIdentifier db_identifier,
                             size_t max_message_size)
  : client_([&] -> client_t {
      if (std::holds_alternative<LocalMockDB>(db_identifier)) {
        auto mock_db = std::get<LocalMockDB>(db_identifier);
        return make_rpc_multiclient<DatabaseToExecutorInterfaceV1>(
            x23::HostPort{"localhost",
                          x23::uformat("{}", mock_db.read_port_number_)},
            false, *x23::single_bucket_map, max_message_size);
        // Uses just one client for local mock testing.
        // This avoids fd ulimit issues in sdk tests
      }
      if (std::holds_alternative<ShardedDB>(db_identifier)) {
        auto sharded_db = std::get<ShardedDB>(db_identifier);
        assert(!sharded_db.shards_.empty());
        if (sharded_db.shards_.size() > 1) {
          panic("ShardedDB with more than one shard is not yet supported");
        }
        x23::HostPort hostport;
        if (!hostport.parse(sharded_db.shards_[0].address_for_exec)) {
          panic("Failed to parse database shard address");
        }
        // See db_connection_map.h for why the count is derived from the
        // machine rather than fixed, and what it was measured against.
        const x23::CpuMap &conn_map = db_connection_map();
        info("DatabaseProxy: {} connections (llc_map would give {}, core_map "
             "{})",
             conn_map.nbuckets(), x23::llc_map->nbuckets(),
             x23::core_map->nbuckets());
        return make_rpc_multiclient<DatabaseToExecutorInterfaceV1>(
            hostport, false, conn_map, max_message_size);
      }
      panic("unimplemented");
    }())
{}

x23::Async<SystemStatus<std::optional<WireStorageItem>>>
DatabaseProxy::get_snapshot_item(BlockID block_id, AddressAndKey addrkey)
{
  const InflightCounter::Call call(calls_);
  try {
    auto res = co_await client_.get_snapshot_item(block_id, addrkey);
    co_await default_threadpool().bg();
    co_return RpcReply::optional(res);
  } catch (std::exception const &e) {
    report_rpc_failure("get_snapshot_item", e);
    co_return SystemError{SystemErrorCode::Unrecoverable};
  }
}

x23::Async<SystemStatus<std::optional<Contract>>>
DatabaseProxy::get_contract(BlockID block_id, SHA256Hash const &contract_hash)
{
  const InflightCounter::Call call(calls_);
  try {
    auto res = co_await client_.get_contract(block_id, contract_hash);
    co_await default_threadpool().bg();
    co_return RpcReply::optional(res);
  } catch (std::exception const &e) {
    report_rpc_failure("get_contract", e);
    co_return SystemError{SystemErrorCode::Unrecoverable};
  }
}

x23::Async<SystemStatus<std::optional<DeployedContractHash>>>
DatabaseProxy::get_deployment(BlockID block_id, ContractAddress const &addr)
{
  const InflightCounter::Call call(calls_);
  try {
    auto res = co_await client_.get_deployment(block_id, addr);
    co_await default_threadpool().bg();
    co_return RpcReply::optional(res);
  } catch (std::exception const &e) {
    report_rpc_failure("get_deployment", e);
    co_return SystemError{SystemErrorCode::Unrecoverable};
  }
}

x23::Async<SystemStatus<std::optional<RetrocausalQueueBlock>>>
DatabaseProxy::get_next_retrocausal_queue_block(BlockID block_id,
                                                AddressAndKey addrkey,
                                                uint64_t search_start_number)
{
  const InflightCounter::Call call(calls_);
  try {
    auto res =
        co_await client_.get_next_retrocausal_queue_block(block_id, addrkey,
                                                          search_start_number);
    co_await default_threadpool().bg();
    co_return RpcReply::optional(res);
  } catch (std::exception const &e) {
    report_rpc_failure("get_next_retrocausal_queue_block", e);
    co_return SystemError{SystemErrorCode::Unrecoverable};
  }
}

x23::Async<SystemStatus<std::optional<QueueEntry>>>
DatabaseProxy::get_concurrent_retrocausal_queue_entry(BlockID block_id,
                                                      AddressAndKey addrkey,
                                                      uint32_t index)
{
  const InflightCounter::Call call(calls_);
  try {
    auto res =
        co_await client_.get_concurrent_retrocausal_queue_entry(block_id,
                                                                addrkey, index);
    co_await default_threadpool().bg();
    co_return RpcReply::optional(res);
  } catch (std::exception const &e) {
    report_rpc_failure("get_concurrent_retrocausal_queue_entry", e);
    co_return SystemError{SystemErrorCode::Unrecoverable};
  }
}

x23::Async<SystemStatus<void>>
DatabaseProxy::commit_transaction(BlockID block_id, TransactionID tx_id,
                                  BorrowedContractBatch const &new_contracts)
{
  const InflightCounter::Call call(calls_);
  try {
    auto res =
        co_await client_.commit_transaction(block_id, tx_id, new_contracts);
    co_await default_threadpool().bg();
    co_return RpcReply::void_result(res);
  } catch (std::exception const &e) {
    // Runs on a detached executor worker, where an escaping exception
    // terminates hog_exec. XdrBadInput here is an oversized new contract
    // batch; XdrCallFailed can be HogDb's contract rehash throwing.
    report_rpc_failure("commit_transaction", e);
    co_return SystemError{SystemErrorCode::Unrecoverable};
  }
}

x23::Async<SystemStatus<void>>
DatabaseProxy::abort_transaction(BlockID block_id, TransactionID tx_id)
{
  const InflightCounter::Call call(calls_);
  try {
    auto res = co_await client_.abort_transaction(block_id, tx_id);
    co_await default_threadpool().bg();
    co_return RpcReply::void_result(res);
  } catch (std::exception const &e) {
    report_rpc_failure("abort_transaction", e);
    co_return SystemError{SystemErrorCode::Unrecoverable};
  }
}

// A transaction's r/w footprint must never encode to a StorageDeltaBatch push
// that overflows the executor->HogDb RPC -- that surfaces as a node-
// unrecoverable error. try_push_new_subtransaction below sums a conservative
// per-delta footprint over the batch and rejects an over-cap push as a
// concurrency-control conflict before it is sent, covering every way a push can
// grow: many keys, many/large bytestrings, and RCQ observations. The footprint
// is computed from delta field LENGTHS, never the serializer, so the gate is
// not coupled to ser/des; x23::xdr_size is used only in a debug assert
// (stripped in release) to prove each bound is a true upper bound and catch
// layout drift.
namespace {

// Maximum XDR-encoded size of a type, derived from its layout rather than from
// hand-written constants, so a protocol field/type change is tracked
// automatically. kXdrWord is one RFC 4506 wire word: the length prefix before
// every variable-length array/opaque and the discriminant before every union.
template<typename T>
constexpr size_t kXdrMax = x23::detail::xdr_size_bounds<T>().max_;
constexpr size_t kXdrWord = 4;

// footprint_bound(value) -> a conservative upper bound, in bytes, on value's
// XDR-encoded size. Every overload must (a) return >= the value's actual
// encoded size for every possible value (the debug assert in the push loop
// checks this against x23::xdr_size) and (b) compute that from field lengths
// only -- never serialize, never read the database. This generic overload
// returns the type's compile-time maximum and static_asserts the type is
// fixed-size; a variable-size type must add its own overload that bounds from
// the value's contents (see Bytestring and RetrocausalQueueDelta), else it
// would charge a maximum far above a typical value and turn away transactions
// that would fit.
template<typename T>
constexpr size_t
footprint_bound(T const & /*value*/)
{
  static_assert(x23::detail::xdr_size_bounds<T>().min_ ==
                    x23::detail::xdr_size_bounds<T>().max_,
                "variable-size type needs a content-derived footprint_bound "
                "overload (see Bytestring, RetrocausalQueueDelta)");
  return kXdrMax<T>;
}

// XDR opaque<>: a 4-byte length prefix plus content padded to a 4-byte
// boundary.
constexpr size_t
opaque_bound(size_t len)
{
  return kXdrWord + ((len + 3) & ~size_t{3});
}
static_assert(opaque_bound(Bytestring::kMaxSize) == kXdrMax<Bytestring>);

inline size_t
footprint_bound(Bytestring const &b)
{
  return opaque_bound(b.size());
}

// Auth changes carry a variable signer list but are rare; charging the maximum
// (kMaxSigners signers) flat is acceptable. Explicit so it does not trip the
// fixed-size static_assert in the generic overload above.
inline size_t
footprint_bound(AuthDataChangeArgs const & /*auth*/)
{
  return kXdrMax<AuthDataChangeArgs>;
}

// RCQ delta: the encoded size is dominated by the entry payloads, which vary
// with the delta, so it is bounded from the entry counts (each entry charged
// kXdrMax<QueueEntry>) rather than the type maximum -- the latter is the full
// per-tx observation cap, far above a typical delta. The overhead term covers
// the past-consume struct and the array/union framing words.
constexpr size_t kRcqDeltaOverhead =
    kXdrMax<RetrocausalQueuePastBlockConsumeDelta> + (4 * kXdrWord);

inline size_t
consumed_count(RetrocausalQueueConsume const &consume)
{
  switch (consume.status()) {
  case RetrocausalQueueConsume::kRcqConsume:
    return consume.delta()->current_block_consumed.size();
  case RetrocausalQueueConsume::kRcqReplaceConsume:
    return consume.current_block_consumed().size();
  default:
    return 0;
  }
}

inline size_t
footprint_bound(RetrocausalQueueDelta const &rq)
{
  size_t entries = rq.insert.added_entries.size() +
                   rq.observed_concurrent_entries.size() +
                   consumed_count(rq.consume);
  return kRcqDeltaOverhead + (entries * kXdrMax<QueueEntry>);
}

// Dispatch to the active arm's footprint_bound. The delete arm is void (nothing
// to serialize); every other arm carries a value the visitor forwards. The
// fallback is unreachable -- a StorageDelta always has a set discriminant --
// but charges the largest any arm could be, which stays a true upper bound.
inline size_t
footprint_bound(StorageDelta const &d)
{
  if (d.type() == StorageDeltaType::kDeltaTypeDelete)
    return 0;
  return x23::union_visit_arm(
      [](auto const &arm) { return footprint_bound(arm); }, d,
      kXdrMax<StorageDelta>);
}

// Per-FlaggedStorageDelta framing: addrkey + flags + the union discriminant --
// all type-derived.
constexpr size_t kPerDeltaFraming = kXdrMax<AddressAndKey> +
                                    kXdrMax<StorageDeltaFlagSet> +
                                    kXdrMax<StorageDeltaType>;

inline size_t
footprint_bound(FlaggedStorageDelta const &fd)
{
  return kPerDeltaFraming + footprint_bound(fd.delta);
}

// Bytes of the try_push_new_subtransaction request that count against the cap
// but are NOT per-delta: the rpc_msg header, the BlockID and TransactionID
// args, the StorageDeltaBatch Vec length prefix, and the root flag.
// footprint_bound accounts for the FlaggedStorageDeltas themselves.
constexpr size_t kMessageOverhead = kXdrMax<x23::rpc_msg> + kXdrMax<BlockID> +
                                    kXdrMax<TransactionID> + kXdrWord +
                                    kXdrMax<bool>;
static_assert(kMessageOverhead < kExecToDbMessageCap);
constexpr size_t kMaxSubtransactionPushFootprint =
    kExecToDbMessageCap - kMessageOverhead;

// Coherence guard: the largest possible single delta must itself fit one push,
// so the per-key/per-tx entry caps can't be raised to a value no push could
// ever carry (which would auto-reject every max-footprint tx). Every
// StorageDelta arm is bounded in the protocol, so xdr_size_bounds derives a
// finite kXdrMax<FlaggedStorageDelta> -- the exact worst case over all arms,
// framing included. (The RUNTIME guard below is the real check: it sums
// footprint_bound over the WHOLE batch, whose key count is unbounded.)
static_assert(kXdrMax<FlaggedStorageDelta> <= kMaxSubtransactionPushFootprint,
              "the largest possible single delta must fit one push");

} // namespace

x23::Async<SystemStatus<bool>>
DatabaseProxy::try_push_new_subtransaction(
    BlockID block_id, TransactionID tx_id, StorageDeltaBatch const &delta_batch,
    bool root, DbConflictResult *conflict_out, size_t max_message_bytes)
{
  const InflightCounter::Call call(calls_);
  // Reject (as a concurrency-control conflict -- the existing `false`
  // lock-acquisition signal, surfaced as a nondeterministic-tx abort) any batch
  // whose r/w footprint would not fit the RPC message cap, so an oversized push
  // can never reach serialization and turn into a node-unrecoverable error.
  size_t footprint = 0;
  for (auto const &fd : delta_batch) {
    size_t bound = footprint_bound(fd);
    // footprint_bound must be a true upper bound on the serialized size.
    // Validate it against the serializer here, where it is compiled out of the
    // normal path (release strips assert) -- so ser/des stays off the gate
    // while a StorageDelta field/type change that the hand-written bound misses
    // is still caught in tests before it could re-open the overflow.
    assert(bound >= x23::xdr_size(fd) &&
           "footprint_bound under-counts a StorageDelta; update the "
           "footprint_bound overload for the changed delta layout");
    footprint += bound;
  }
  if (footprint + kMessageOverhead > max_message_bytes) {
    debug("rejecting subtransaction push as a conflict: delta-batch footprint "
          "{} + message overhead {} exceeds max_subtransaction_output_bytes {}",
          footprint, kMessageOverhead, max_message_bytes);
    co_return false;
  }

  if constexpr (is_debug_build()) {
    for (auto const &delta : delta_batch) {
      check_delta_type(delta.addrkey.key.key_type(), delta.delta.type());
    }
  }
  try {
    auto res = co_await client_.try_push_new_subtransaction(block_id, tx_id,
                                                            delta_batch, root);
    co_await default_threadpool().bg();
    switch (res.error()) {
    case RPCError::kRPCNone:
      co_return true;
    case RPCError::kRPCStorageWriteFailed:
      if (conflict_out != nullptr) {
        *conflict_out = std::move(res.conflict());
      }
      co_return false;
    default:
      co_return RpcReply::unexpected(res.error());
    }
  } catch (std::exception const &e) {
    // Runs on a detached executor worker, as commit_transaction does.
    // XdrBadInput here is an oversized delta batch.
    report_rpc_failure("try_push_new_subtransaction", e);
    co_return SystemError{SystemErrorCode::Unrecoverable};
  }
}

x23::Async<SystemStatus<void>>
DatabaseProxy::pop_subtransactions(BlockID block_id, TransactionID tx_id,
                                   uint32_t count)
{
  const InflightCounter::Call call(calls_);
  try {
    auto res = co_await client_.pop_subtransactions(block_id, tx_id, count);
    co_await default_threadpool().bg();
    co_return RpcReply::void_result(res);
  } catch (std::exception const &e) {
    report_rpc_failure("pop_subtransactions", e);
    co_return SystemError{SystemErrorCode::Unrecoverable};
  }
}

x23::Async<SystemStatus<DbTip>>
DatabaseProxy::get_db_tip(BlockID block_id, BlockHeight block_height)
{
  const InflightCounter::Call call(calls_);
  try {
    auto res = co_await client_.get_db_tip(block_id, block_height);
    co_await default_threadpool().bg();
    auto tip_status = RpcReply::required(res);
    if (tip_status.has_value() && tip_status->id == block_id) {
      error("Unrecoverable: Received DbTip with block id equal to current "
            "block id: {} (should be parent ID)",
            tip_status->id);
      co_return SystemError{SystemErrorCode::Unrecoverable};
    }
    co_return tip_status;
  } catch (std::exception const &e) {
    report_rpc_failure("get_db_tip", e);
    co_return SystemError{SystemErrorCode::Unrecoverable};
  }
}

x23::Async<SystemStatus<ViewingSnapshot>>
DatabaseProxy::open_viewing_snapshot()
{
  const InflightCounter::Call call(calls_);
  try {
    auto res = co_await client_.open_viewing_snapshot();
    co_await default_threadpool().bg();
    co_return RpcReply::required(res);
  } catch (std::exception const &e) {
    report_rpc_failure("open_viewing_snapshot", e);
    co_return SystemError{SystemErrorCode::Unrecoverable};
  }
}

x23::Async<SystemStatus<void>>
DatabaseProxy::close_viewing_snapshot(BlockID block_id)
{
  const InflightCounter::Call call(calls_);
  try {
    auto res = co_await client_.close_viewing_snapshot(block_id);
    co_await default_threadpool().bg();
    co_return RpcReply::void_result(res);
  } catch (std::exception const &e) {
    report_rpc_failure("close_viewing_snapshot", e);
    co_return SystemError{SystemErrorCode::Unrecoverable};
  }
}

x23::Async<SystemStatus<bool>>
PerTransactionDatabaseProxy::push_current_subtransaction(bool root)
{
  if constexpr (is_debug_build()) {
    // Invariant: hog_exec sends at most one delta per key per subtransaction.
    std::set<AddressAndKey> seen_keys;
    for (auto const &d : current_subtransaction_batch_) {
      auto [_, inserted] = seen_keys.insert(d.addrkey);
      CHECK(inserted);
    }

    // Shuffle the batch of deltas before sending to the database because the
    // order of deltas in a batch is supposed to not affect the result of the
    // call.  Shuffling in tests helps catch bugs in the database delta
    // handling logic.
    std::shuffle(current_subtransaction_batch_.begin(),
                 current_subtransaction_batch_.end(),
                 std::mt19937{std::random_device{}()});
  }

  last_push_conflict_ = DbConflictResult(DbDiagnosticLevel::kDbDiagnosticNone);
  auto r = co_await db_proxy_.try_push_new_subtransaction(
      block_id_, tx_id_, current_subtransaction_batch_, root,
      &last_push_conflict_, max_subtransaction_output_bytes_);
  current_subtransaction_batch_.clear();
  co_return r;
}

} // namespace hogd
