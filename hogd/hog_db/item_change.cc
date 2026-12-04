#include "hogd/hog_db/item_change.h"

#include <algorithm>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <expected>
#include <type_traits>
#include <variant>

#include "address_auth.hh"
#include "auth_claim.hh"
#include "hogd/base/compiler.h"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/status.h"

namespace hogd {

HogDbStatus<bool>
NNInt128::narrow(const NNInt128 &nnint)
{
  assert_is_valid();
  nnint.assert_is_valid();

  // base must be the same to narrow.
  if (base_ != nnint.base_)
    return false;

  // narrow the bounds based on the greatest restriction.
  int128_t plus = std::max(plus_, nnint.plus_);
  int128_t minus = std::min(minus_, nnint.minus_);

  // check if could go negative.
  if (base_ + minus < 0)
    return false;

  // check if could overflow.
  auto [ign, of] = overflowing_add(base_, plus);
  if (of)
    return false;

  // update bounds.
  plus_ = plus;
  minus_ = minus;

  assert_is_valid();
  return true;
}

HogDbStatus<bool>
Balance::narrow(const Balance &other)
{
  assert_is_valid();
  other.assert_is_valid();
  add_ = std::max(add_, other.add_);
  sub_ = std::min(sub_, other.sub_);
  assert_is_valid();
  return true;
}

AuthDataItem
AuthDataItem::for_missing_row()
{
  AuthDataItem item(AddressAuthData{
      .required_weight = Weight{kDefaultNewAddressRequiredWeight}});
  item.row_exists_ = false;
  return item;
}

HogDbStatus<bool>
AuthDataItem::narrow(const AuthDataItem &auth_data_item) const
{
  if (row_exists() != auth_data_item.row_exists() ||
      base_auth_data() != auth_data_item.base_auth_data()) {
    return HogDbError(HogDbCode::kStaleBlock);
  }
  return true;
}

bool
AuthDataItem::writes_row() const
{
  if (row_exists() || required_weight_change_.has_value()) {
    return true;
  }
  return std::ranges::any_of(pk_changes_, [](auto const &change) {
    return change.has_value() && *change != nullptr;
  });
}

size_t
AuthDataItem::count_active_keys() const
{
  size_t active_keys = 0;
  for (size_t i = 0; i < kMaxSigners; ++i) {
    int base = (base_auth_data().public_keys[i] != nullptr) ? 1 : 0;
    if (pk_changes_[i].has_value()) {
      // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
      base = ((*pk_changes_[i]) != nullptr) ? 1 : 0;
    }
    active_keys += base;
  }
  return active_keys;
}

bool
AuthDataItem::introduces_duplicate_signer() const
{
  // The key a slot holds once this change is applied: its change where it
  // has one, the committed key otherwise. Null for an empty slot.
  auto effective = [&](size_t slot) -> PublicKeyConfig const * {
    if (pk_changes_[slot].has_value()) {
      // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
      return pk_changes_[slot].value().get();
    }
    return base_auth_data_.public_keys[slot].get();
  };

  for (size_t slot = 0; slot < kMaxSigners; ++slot) {
    if (!pk_changes_[slot].has_value()) {
      continue;
    }
    PublicKeyConfig const *registered = effective(slot);
    if (registered == nullptr) {
      continue; // a clear introduces nothing
    }
    for (size_t other = 0; other < kMaxSigners; ++other) {
      if (other == slot) {
        continue;
      }
      PublicKeyConfig const *held = effective(other);
      if (held != nullptr && held->key == registered->key) {
        return true;
      }
    }
  }
  return false;
}

HogDbStatus<bool>
ReplayCacheIt::narrow( // NOLINT - lint wants static
    const ReplayCacheIt & /*unused*/)
{
  // Currently, the executor only modifies a replay cache based on the
  // uniquifier assigned to a transaction right at its start and only once.
  // Since a single transaction should never be able to modify a replay cache
  // twice, narrow() shouldn't be possible on it. Later, if we allow
  // transactions to interact with replay caches then this will need to be
  // implemented.
  CHECK(false);
  return false;
}

HogDbStatus<bool>
RetrocausalQueueIt::narrow(RetrocausalQueueIt const &earlier)
{
  // Track the high-water mark of insert count across all subtransactions.
  // The executor's get_delta() prunes self-consumed entries from the front
  // of the insert list, so the raw size can shrink. The max preserves the
  // peak for reservation accounting in RetrocausalQueueLock.
  max_insert_count_ = std::max(max_insert_count_, earlier.max_insert_count_);
  // Likewise the consumer slot: once claimed it is kept until the push that
  // claimed it is rolled back or the transaction ends.
  holds_consumer_slot_ = holds_consumer_slot_ || earlier.holds_consumer_slot_;

  // Within a transaction each frame inherits the prior frame's ItemView state
  // (including consume), so the cumulative consume only grows, with one
  // exception: deleting the queue and inserting into it again builds a fresh
  // queue (RetrocausalQueueItem::make_fully_consumed_item). That queue keeps a
  // consume only if the transaction had consumed concurrent entries (carried
  // in current_block_consumed) or the block-start queue had live entries.
  // Otherwise the earlier consume removed nothing -- e.g. a TryInvoke child
  // that consumed only its own insert -- and the later push legitimately
  // drops it.
  //
  // Dropping a consume that removed concurrent entries is never honest: the
  // replacement queue would still carry them.
  if (earlier.delta_.consume && !delta_.consume) {
    if (!earlier.delta_.consume->current_block_consumed.empty()) {
      return std::unexpected(HogDbError{HogDbCode::kInvalidExecutorBehavior});
    }
    return true;
  }

  if (earlier.delta_.consume && delta_.consume) {
    auto const &ec = earlier.delta_.consume->past_block_consume;
    auto const &nc = delta_.consume->past_block_consume;
    bool monotonic =
        (ec < nc) ||
        (ec == nc && earlier.delta_.consume->current_block_consumed.size() <=
                         delta_.consume->current_block_consumed.size());
    if (!monotonic) {
      return std::unexpected(HogDbError{HogDbCode::kInvalidExecutorBehavior});
    }
  }
  return true;
}

namespace {

template<typename T>
concept is_monostate = std::same_as<std::decay_t<T>, std::monostate>;

} // namespace

HogDbStatus<void>
ItemChange::narrow(const ItemChange &change)
{
  if (type_.index() != change.type_.index() || change.exclusive_) {
    exclusive_ = true;
    return {};
  }

  auto result = std::visit(
      [&change](auto &arg) -> HogDbStatus<bool> {
        if constexpr (!is_monostate<decltype(arg)>)
          return arg.narrow(
              std::get<std::decay_t<decltype(arg)>>(change.type_));
        return true;
      },
      type_);
  if (!result)
    return std::unexpected(result.error());
  exclusive_ = exclusive_ || !*result;
  return {};
}

} // namespace hogd
