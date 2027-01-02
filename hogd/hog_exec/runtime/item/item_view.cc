#include "hogd/hog_exec/runtime/item/item_view.h"

#include <algorithm>
#include <cassert>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <type_traits>
#include <utility>
#include <variant>

#include "ffi_enums.hh"
#include "hogd/base/compiler.h"
#include "hogd/base/log.h"
#include "hogd/base/rc.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/execution_mode.h"
#include "hogd/hog_exec/runtime/item/frame_item_key.h"
#include "hogd/hog_exec/runtime/item/item_view_type.h"
#include "hogd/hog_exec/runtime/item/snapshot_storage_item.h"
#include "hogd/hog_exec/runtime/item/storage_snapshot_cache.h"
#include "retrocausal_queue.hh"
#include "storage_item.hh"
#include "syscall_error.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/vec.h"

namespace hogd {

namespace {

StorageDelta
make_bytestring_set(std::span<const uint8_t> bytes)
{
  StorageDelta out(StorageDeltaType::kDeltaTypeBytestringSet);
  out.bytestring() = Bytestring(bytes.begin(), bytes.end());
  return out;
}

StorageDelta
make_nnint128_set_add(int128_xdr set, int128_xdr add)
{
  StorageDelta out(StorageDeltaType::kDeltaTypeNonnegativeIntSetAdd);
  out.nnint() = NonnegativeInt128SetAddArgs{.set_value = set, .add_value = add};

  return out;
}

StorageDelta
make_nnint128_add(int128_xdr add)
{
  StorageDelta out(StorageDeltaType::kDeltaTypeNonnegativeIntAdd);
  out.nnint_add() = add;
  return out;
}

// Replay reached a new observation but the recorded sequence is exhausted
// (validation/viewing). If the proposer stopped at exactly the cap, replay
// agrees with an empty read; otherwise the proposer recorded fewer observations
// than this contract consumes -- a malformed proposal, i.e. a validation
// failure. (#2894)
SystemStatus<const QueueEntry *>
replay_exhausted_at_cap(bool cap_exceeded)
{
  if (cap_exceeded) {
    return nullptr;
  }
  return SystemError{SystemErrorCode::ValidationFailure};
}

} // namespace

std::pair<std::optional<StorageDelta>, StorageDeltaFlagSet>
ItemView::get_delta(std::span<QueueEntry const> observed_entries) const
{
  auto delta = std::visit(
      [observed_entries](auto const &v) -> std::optional<StorageDelta> {
        if constexpr (requires { v.get_delta(observed_entries); }) {
          return v.get_delta(observed_entries);
        }
        else {
          return v.get_delta();
        }
      },
      delta_args_);

  return {std::move(delta), flags_};
}

size_t
ItemView::delta_payload_bytes() const
{
  return std::visit(
      [](auto const &v) -> size_t {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, BytestringItem>) {
          return v.bytes().size();
        }
        else if constexpr (std::is_same_v<T, RetrocausalQueueItem>) {
          return v.delta_payload_bytes();
        }
        else {
          return 0;
        }
      },
      delta_args_);
}

StorageDelta
BytestringItem::get_delta() const
{
  return make_bytestring_set(bytes_.span());
}

StorageDelta
NNIntItem::get_delta() const
{
  if (base_value_.has_value()) {
    return make_nnint128_set_add(base_value_.value(), add_value_);
  }
  return make_nnint128_add(add_value_);
}

SyscallStatus<void>
BytestringItem::validate() const
{
  // The bytestring is coming from untrusted contract input.
  // We should not get to this point with a bytestring that is too long.
  // That might be a security risk in extreme cases --- a contract could ask us
  // to allocate a Bytestring that is extremely long (as long as its linear
  // memory).  Given current linear memory limits, it would not be possible to
  // allocate a bytestring long enough to exhaust memory resources and/or cause
  // malloc to fail, but a contract could still adversarially waste system
  // resources.
  // The ceiling, not the limit in force: items outlive a lowered limit.
  CHECK_LE(bytes_.size(), static_cast<size_t>(kBytestringCeilingLen));

  return {};
}

SyscallStatus<void>
NNIntItem::validate() const
{
  int128_t add_value = from_xdr(add_value_);
  if (add_value >= 0) {
    // A nonnegative add_value is always valid, even with a negative
    // set_value (base).  The protocol invariant is
    // value >= min(set_value, 0), NOT value >= 0.  Negative set_values
    // intentionally commit negative NNInt values; the lock system
    // enforces the lower bound accordingly.  See #2155.
    return {};
  }
  if (!base_value_.has_value()) {
    return {};
  }

  int128_t base_value = from_xdr(*base_value_);

  if (base_value < 0) {
    // cannot subtract from a value that is already negative
    return SyscallError{SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput};
  }

  // base_value_ + add_value_ cannot overflow here,
  // because base_value_ and add_value_ have opposite signs
  if (base_value + add_value < 0) {
    // This would be always rejected by the delta handling logic
    // in the storage server.
    return SyscallError{SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput};
  }

  return {};
}

// RetrocausalQueueItem implementation

RetrocausalQueueItem
RetrocausalQueueItem::make_replacement_item(
    UnmodifiedItem base, x23::Vec<QueueEntry> consumed_entries)
{
  // locally_consumed_index_ is a uint16; the per-block consumed count is
  // bounded by kRetrocausalQueueBlockEntriesMaxLen (see the static_assert in
  // the header). Narrow explicitly so the conversion is intentional, not an
  // implicit uint32 -> uint16 truncation.
  assert(consumed_entries.size() <=
         static_cast<size_t>(kRetrocausalQueueBlockEntriesMaxLen));
  auto retrocausally_consumed_count =
      static_cast<uint16_t>(consumed_entries.size());

  RetrocausalQueueItem item(std::move(base));
  item.queue_delta_.replace = true;
  item.locally_consumed_index_ = retrocausally_consumed_count;

  // The committed queue's past-block entries are consumed by HogDb, which
  // resolves replace against the committed metadata (and so decides whether
  // this transaction is the block's consumer); only the concurrent entries
  // consumed before the key was replaced are carried here.
  if (retrocausally_consumed_count > 0) {
    item.queue_delta_.consume.emplace();
    for (auto &entry : consumed_entries) {
      item.queue_delta_.consume->current_block_consumed.push_back(
          make_rc<const QueueEntry>(std::move(entry)));
    }
  }

  return item;
}

void
RetrocausalQueueItem::construct_consume_delta()
{
  RetrocausalQueuePastBlockConsumeDelta past_consume = {
      .max_fully_consumed_block_number = 0,
      .partial_consumed_number = 0,
  };

  // A replaced queue leaves the past-block position to HogDb.
  assert(base_.is_loaded() || queue_delta_.replace);
  if (!queue_delta_.replace &&
      base_.base_item().type() == ItemViewType::kRetrocausalQueue) {
    past_consume = base_.base_item().retrocausal_queue_metadata().consume_state;
  }

  queue_delta_.consume.emplace(ConsumeDelta{
      .past_block_consume = past_consume,
      .current_block_consumed = {},
  });
}

// This queue consumes entries in the following order:
// 1. Entries from past blocks.
// 2. self entries created within the transaction
// 3. concurrent entries not from this transaction
//
// 2 and 3 can get interleaved if, for example,
// a transaction first consumes a concurrent entry and then
// creates a self entry.
//
// As a subtle point, this ordering is important for providing
// a sensible "peek" behavior.  If I peek at the head of the queue,
// then later, when I consume the next entry, I should logically always
// get that same entry.  But if we swapped steps 2 and 3, then
// the entry I peeked at might not be the same as the entry I consume
// (since a concurrent entry might have been added in the meantime).
//
// You could make a similar argument about peeking at the head of the queue
// and seeing a concurrent entry, and then doing an insert and now peek returns
// that self entry.  This is less weird of an ordering, because the observed
// behavior of peek changed in direct response to an action by the contract.
x23::Async<SystemStatus<const QueueEntry *>>
RetrocausalQueueItem::get_next_item(ExecutionModeData &execution_mode_data,
                                    bool advance_cursor)
{
  assert(base_.is_loaded() || queue_delta_.replace);
  // Step 1: try consume from past blocks
  // the index where we start searching from
  uint64_t block_index = 0;
  uint64_t partial_consume_quantity = 0;
  if (queue_delta_.consume) {
    block_index = queue_delta_.consume->past_block_consume
                      .max_fully_consumed_block_number +
                  1;
    partial_consume_quantity =
        queue_delta_.consume->past_block_consume.partial_consumed_number;
  }
  else {
    // If we don't have a consume delta yet, then we're starting from
    // wherever things left off according to the snapshot.
    if (!queue_delta_.replace &&
        base_.base_item().type() == ItemViewType::kRetrocausalQueue) {
      auto const &meta = base_.base_item().retrocausal_queue_metadata();
      block_index = meta.consume_state.max_fully_consumed_block_number + 1;
      partial_consume_quantity = meta.consume_state.partial_consumed_number;
    }
    else {
      block_index = 1;
      partial_consume_quantity = 0;
    }
  }

  auto next_block_status = co_await get_next_block(block_index);
  if (!next_block_status.has_value()) {
    co_return next_block_status.error();
  }
  auto const *next_block = next_block_status.value();

  if (next_block) {
    // Recovered/corrupt metadata can point the cursor past the block, or the
    // block can be empty; fail-stop rather than index OOB. (#2944, #2978)
    if (partial_consume_quantity >= next_block->entries.size()) {
      error("Unrecoverable: recovered RCQ consume cursor {} is past block {} "
            "entry count {}",
            partial_consume_quantity, next_block->block_number,
            next_block->entries.size());
      co_return SystemError{SystemErrorCode::Unrecoverable};
    }

    if (advance_cursor) {
      size_t blk_size = next_block->entries.size();
      assert(!queue_delta_.consume ||
             queue_delta_.consume->past_block_consume.partial_consumed_number <
                 blk_size);
      if (!queue_delta_.consume) {
        assert(next_block->block_number > 0);
        construct_consume_delta();
      }
      queue_delta_.consume->past_block_consume.partial_consumed_number++;

      if (queue_delta_.consume->past_block_consume.partial_consumed_number ==
          blk_size) {
        // We consumed the entirety of next_block -- so advance to mark
        // next_block as fully consumed and reset the partial_consumed_number
        // to 0.
        queue_delta_.consume->past_block_consume
            .max_fully_consumed_block_number = next_block->block_number;
        queue_delta_.consume->past_block_consume.partial_consumed_number = 0;
      }
      past_block_consumed_count_++;
    }

    // Pointer into the snapshot block, which outlives the transaction.
    co_return &next_block->entries[partial_consume_quantity];
  }

  // otherwise, nothing in past block to consume.  Try current block.
  assert(partial_consume_quantity == 0);

  // Step 2: look to consume entries created within the transaction
  auto const *self_consume_res = get_next_self_entry(self_consumed_index_);

  if (self_consume_res) {
    if (advance_cursor) {
      CHECK_LT(self_consumed_index_,
               static_cast<uint16_t>(kRetrocausalQueueBlockEntriesMaxLen));
      ++self_consumed_index_;
      if (!queue_delta_.consume) {
        construct_consume_delta();
      }
    }
    // Pointer into this item's own self-insert delta.
    co_return self_consume_res;
  }

  // Step 3: try to consume concurrent entries not from this transaction
  auto concurrent_entry =
      co_await get_next_concurrent_entry(locally_consumed_index_,
                                         execution_mode_data);
  if (!concurrent_entry.has_value()) {
    co_return concurrent_entry.error();
  }
  const QueueEntry *concurrent_ptr = concurrent_entry.value();

  if (concurrent_ptr != nullptr) {
    if (advance_cursor) {
      ++locally_consumed_index_;
      if (!queue_delta_.consume) {
        construct_consume_delta();
      }
      if (queue_delta_.consume->current_block_consumed.size() >=
          kRetrocausalQueueBlockEntriesMaxLen) {
        CHECK(!std::holds_alternative<ProposalModeData>(execution_mode_data));
        co_return SystemError{SystemErrorCode::ValidationFailure};
      }
      // Copies into the consume delta (a distinct buffer from the observation
      // storage the pointer aliases, so this does not invalidate it).
      queue_delta_.consume->current_block_consumed.push_back(
          make_rc<const QueueEntry>(*concurrent_ptr));
    }

    co_return concurrent_ptr;
  }

  // Step 4: nothing to consume
  co_return nullptr;
}

StorageDelta
RetrocausalQueueItem::get_delta(
    std::span<QueueEntry const> observed_entries) const
{
  StorageDelta delta =
      StorageDelta(StorageDeltaType::kDeltaTypeRetrocausalQueue);

  // load the retrocausally consumed entries
  auto &consume = delta.retrocausal_queue().consume;
  if (queue_delta_.consume) {
    // TODO(geoff): In proposal mode, we could reduce some copying in the
    // ItemView by loading this list of consumed entries from the snapshot base
    // item.
    RetrocausalQueueConsumeDelta consume_delta{
        .past_block_consume = queue_delta_.consume->past_block_consume,
        .current_block_consumed = {},
    };
    for (auto const &entry : queue_delta_.consume->current_block_consumed) {
      consume_delta.current_block_consumed.push_back(*entry);
    }

    // In debug builds, we shuffle the order of entries in the concurrent
    // consumes, as these are not supposed to affect the result of the db
    // operation.
    if constexpr (is_debug_build()) {
      std::shuffle(consume_delta.current_block_consumed.begin(),
                   consume_delta.current_block_consumed.end(),
                   std::mt19937{std::random_device{}()});
    }

    if (queue_delta_.replace) {
      // HogDb places the consume of the replaced queue, so only the
      // current-block entries go on the wire.
      consume.status(RetrocausalQueueConsume::kRcqReplaceConsume)
          .current_block_consumed() =
          std::move(consume_delta.current_block_consumed);
    }
    else {
      consume.status(RetrocausalQueueConsume::kRcqConsume).delta() =
          std::move(consume_delta);
    }
  }
  else if (queue_delta_.replace) {
    consume.status(RetrocausalQueueConsume::kRcqReplace);
  }
  CHECK_LE(self_consumed_index_, queue_delta_.added_entries.size());
  for (auto const &entry :
       std::span(queue_delta_.added_entries).subspan(self_consumed_index_)) {
    delta.retrocausal_queue().insert.added_entries.push_back(*entry);
  }

  if (!observed_entries.empty()) {
    delta.retrocausal_queue().observed_concurrent_entries = {
        observed_entries.begin(), observed_entries.end()};
  }

  // We don't shuffle the order of this-block inserts -- some of the tests
  // have logic conditioned on the order of concurrent inserts.
  return delta;
}

size_t
RetrocausalQueueItem::delta_payload_bytes() const
{
  size_t bytes = 0;
  if (queue_delta_.consume) {
    for (auto const &entry : queue_delta_.consume->current_block_consumed) {
      bytes += entry->size();
    }
  }
  for (auto const &entry :
       std::span(queue_delta_.added_entries).subspan(self_consumed_index_)) {
    bytes += entry->size();
  }
  return bytes;
}

SyscallStatus<void>
RetrocausalQueueItem::insert_entry(QueueEntry entry)
{
  if (queue_delta_.added_entries.size() >=
      kRetrocausalQueueBlockEntriesMaxLen) {
    return SyscallError{SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput};
  }
  queue_delta_.added_entries.push_back(
      make_rc<const QueueEntry>(std::move(entry)));
  return {};
}

x23::MaybeAsync<SystemStatus<const RetrocausalQueueBlock *>>
RetrocausalQueueItem::get_next_block(uint64_t search_start_index) const
{
  // A replaced queue has no past blocks: HogDb consumes the committed ones.
  if (queue_delta_.replace) {
    return SystemStatus<const RetrocausalQueueBlock *>{nullptr};
  }
  auto const &base_item = base_.base_item();
  if (base_item.type() == ItemViewType::kRetrocausalQueue) {
    return base_item.get_next_rcq_block(search_start_index);
  }
  return SystemStatus<const RetrocausalQueueBlock *>{nullptr};
}

// Resolve the next concurrent (non-self, non-past-block) RCQ observation.
// Returns a pointer to the entry to consume, nullptr (nothing to consume: empty
// read or cap reached), or a ValidationFailure on malformed replay data. This
// is the single location aware of proposal-vs-validation-vs-viewing for RCQ
// reads; the get_next_item caller only sees the uniform pointer result. The
// returned pointer aliases into owned observation storage (see get_next_item).
x23::MaybeAsync<SystemStatus<const QueueEntry *>>
RetrocausalQueueItem::get_next_concurrent_entry(
    uint32_t index, ExecutionModeData &execution_mode_data) const
{
  // A replacement may be built without its snapshot; the syscall handler
  // loads it before any read can get here.
  auto const &addrkey = base_.base_item().addrkey();

  if (auto *proposal_data =
          std::get_if<ProposalModeData>(&execution_mode_data)) {
    // Once the cap is hit, record nothing further and stop probing the queue
    // (#2894).
    if (proposal_data->observation_cap_exceeded()) {
      return SystemStatus<const QueueEntry *>{nullptr};
    }
    // Only proposal mode reads the database here; viewing and validation
    // replay recorded observations below and never suspend.
    return get_next_concurrent_entry_proposing(index, *proposal_data);
  }

  if (auto *viewing_data = std::get_if<ViewingModeData>(&execution_mode_data)) {
    if (viewing_data->observation_cap_exceeded()) {
      return SystemStatus<const QueueEntry *>{nullptr};
    }
    // Bind to a local: Nondeterministic::get() takes an lvalue object argument,
    // so it cannot be called on the returned temporary directly.
    auto queue_bit = viewing_data->view_query_queue_observation_bit();
    if (!queue_bit.get()) {
      // no queue entry available
      return SystemStatus<const QueueEntry *>{nullptr};
    }
    // Bind before .get(): Nondeterministic::get() needs an lvalue.
    auto observed = viewing_data->view_queue_entry_observation(addrkey, index);
    if (const QueueEntry *entry = observed.get()) {
      return SystemStatus<const QueueEntry *>{entry};
    }
    return SystemStatus<const QueueEntry *>{
        replay_exhausted_at_cap(viewing_data->observation_cap_exceeded())};
  }

  // else validation mode
  assert(std::holds_alternative<ValidationModeData>(execution_mode_data));
  auto &validation_data = std::get<ValidationModeData>(execution_mode_data);
  if (validation_data.observation_cap_exceeded()) {
    return SystemStatus<const QueueEntry *>{nullptr};
  }
  auto bit_res =
      validation_data.consume_queue_entry_presence_bit(addrkey, index);
  if (!bit_res.has_value()) {
    // Bit stream exhausted, or an absent bit for a position this replay
    // already holds an entry for (#1946): a malformed proposal.
    return SystemStatus<const QueueEntry *>{
        SystemError{SystemErrorCode::ValidationFailure}};
  }
  if (!bit_res->get()) {
    return SystemStatus<const QueueEntry *>{nullptr};
  }
  // Bind before .get(): Nondeterministic::get() needs an lvalue.
  auto observed =
      validation_data.consume_queue_entry_observation(addrkey, index);
  if (const QueueEntry *entry = observed.get()) {
    return SystemStatus<const QueueEntry *>{entry};
  }
  return SystemStatus<const QueueEntry *>{
      replay_exhausted_at_cap(validation_data.observation_cap_exceeded())};
}

// [proposal_data] is borrowed across the suspension: it aliases the caller's
// ExecutionModeData, which outlives the transaction.
x23::Async<SystemStatus<const QueueEntry *>>
RetrocausalQueueItem::get_next_concurrent_entry_proposing(
    uint32_t index, ProposalModeData &proposal_data) const
{
  auto const &base_item = base_.base_item();
  auto const &addrkey = base_item.addrkey();
  auto out = co_await base_item.get_concurrent_rcq_entry(index);
  if (!out.has_value()) {
    co_return out.error();
  }
  // Reference, not a copy: QueueEntry is heap-backed, so this avoids an
  // allocation the original also avoided.
  auto const &live_opt = out.value().get();
  if (!live_opt.has_value()) {
    proposal_data.log_nondeterministic_bit({false});
    co_return nullptr;
  }
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  QueueEntry const &live = *live_opt;
  // The entry the caller may consume is exactly what recording hands back: a
  // pointer to the stored observation, or nullptr iff logging crossed the cap
  // (nothing recorded). An unrecorded entry is therefore unreturnable, so a
  // cap-crossing read applies no proposal-only consume that validation replay
  // would not reproduce (#3043). The bit is logged first because the bit and
  // observation streams are independent, so their relative append order does
  // not matter.
  proposal_data.log_nondeterministic_bit({true});
  // Unwrap the nondeterministic tag: the nondeterminism was logged above, and
  // the recorded pointer is nullptr iff logging crossed the cap.
  auto recorded =
      proposal_data.log_queue_entry_observation(addrkey, index, live);
  co_return recorded.get();
}

const QueueEntry *
RetrocausalQueueItem::get_next_self_entry(uint32_t index) const
{
  if (index < queue_delta_.added_entries.size()) {
    return queue_delta_.added_entries[index].get();
  }
  return nullptr;
}

StorageDelta
ReplayCacheItem::get_delta() const
{
  auto delta = StorageDelta(StorageDeltaType::kDeltaTypeConsumeUniquifier);
  delta.consume_uniquifier_args() =
      ConsumeUniquifierArgs{.uniquifier = consumed_uniquifier_};
  return delta;
}

StorageDelta
OutboundQueueItem::get_delta() const
{
  StorageDelta delta(StorageDeltaType::kDeltaTypeOutboundQueueInsert);
  delta.outbound_inserts() = inserts_;
  return delta;
}

StorageDelta
AddressAuthDataItem::get_delta() const
{
  auto delta = StorageDelta(StorageDeltaType::kDeltaTypeAuthDataChange);
  assert(internal_auth_data_);
  auto const &pk_changes = internal_auth_data_->pk_changes_;
  for (uint32_t key_index = 0; key_index < pk_changes.size(); ++key_index) {
    if (auto const &new_key = pk_changes[key_index]) {
      delta.auth_data_change().auth_data_change_signers.push_back(
          AuthDataChangeSigner{.public_key_id = key_index,
                               .public_key = *new_key});
    }
  }
  if (internal_auth_data_->required_weight_.has_value()) {
    delta.auth_data_change().new_required_weight =
        internal_auth_data_->required_weight_.value();
  }
  // In debug builds, we shuffle the order of public key changes,
  // because the order of pk changes in the delta is not supposed to affect the
  // result of the delta handling logic.
  if constexpr (is_debug_build()) {
    std::shuffle(delta.auth_data_change().auth_data_change_signers.begin(),
                 delta.auth_data_change().auth_data_change_signers.end(),
                 std::mt19937{std::random_device{}()});
  }
  return delta;
}

AddressAuthDataItem &
AddressAuthDataItem::operator=(AddressAuthDataItem const &other)
{
  if (this == &other) {
    return *this;
  }
  internal_auth_data_ =
      std::make_unique<InternalAuthData>(*other.internal_auth_data_);
  return *this;
}

x23::MaybeAsync<SystemStatus<void>>
UnmodifiedItem::load(StorageSnapshotCache &snapshot_cache,
                     FrameItemKey const &key) const
{
  auto r = snapshot_cache.try_get_snapshot_item(key);
  // Cache hit: MaybeAsync's value arm.  operator() does not block here (and
  // could not suspend anyway) -- it just unwraps the value already in hand.
  if (r.has_value()) {
    return store_loaded(r());
  }
  return load_slow(std::move(r));
}

x23::Async<SystemStatus<void>>
UnmodifiedItem::load_slow(
    x23::MaybeAsync<SystemStatus<const SnapshotStorageItem *>> pending) const
{
  co_return store_loaded(co_await pending);
}

SystemStatus<void>
UnmodifiedItem::store_loaded(
    SystemStatus<const SnapshotStorageItem *> const &r) const
{
  if (!r.has_value()) {
    return r.error();
  }
  CHECK_PTR(r.value());
  base_item_ = r.value();
  return {};
}

} // namespace hogd
