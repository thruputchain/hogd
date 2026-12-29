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
AuthDataItem::introduces_duplicate_signer(AuthDataItem const *checked) const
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

  // checked passed against the same table, so only a pair including a slot
  // whose change differs from checked's can be a new duplicate.
  if (checked != nullptr && (checked->row_exists_ != row_exists_ ||
                             checked->base_auth_data_ != base_auth_data_)) {
    checked = nullptr;
  }
  for (size_t slot = 0; slot < kMaxSigners; ++slot) {
    bool const recheck = checked != nullptr
                             ? pk_changes_[slot] != checked->pk_changes_[slot]
                             : pk_changes_[slot].has_value();
    if (!recheck) {
      continue;
    }
    PublicKeyConfig const *registered = effective(slot);
    if (registered == nullptr) {
      continue; // a clear introduces nothing
    }
    for (size_t other = 0; other < kMaxSigners; ++other) {
      // A pair neither slot changes is a committed duplicate.
      if (other == slot ||
          (!pk_changes_[slot].has_value() && !pk_changes_[other].has_value())) {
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
  holds_consumer_slot_ = holds_consumer_slot_ || earlier.holds_consumer_slot_;

  // Once a transaction replaces the queue it stays replaced: a later delete
  // and recreate replaces it again.
  if (earlier.is_replace() && !is_replace()) {
    return std::unexpected(HogDbError{HogDbCode::kInvalidExecutorBehavior});
  }

  if (is_replace()) {
    // A replacement consumes the whole committed queue, which subsumes any
    // earlier past-block position, and may leave that consume to HogDb
    // (kRcqReplace), so an explicit consume may disappear. Concurrent entries
    // already consumed are carried over and can only grow.
    if (current_block_consumed().size() <
        earlier.current_block_consumed().size()) {
      return std::unexpected(HogDbError{HogDbCode::kInvalidExecutorBehavior});
    }
    return true;
  }

  // Deleting and reinserting the queue drops a consume unless it removed
  // concurrent entries, which the recreated queue carries over.
  auto const *earlier_consume = earlier.consume();
  auto const *this_consume = consume();
  if (earlier_consume && !this_consume) {
    if (!earlier_consume->current_block_consumed.empty()) {
      return std::unexpected(HogDbError{HogDbCode::kInvalidExecutorBehavior});
    }
    return true;
  }

  if (earlier_consume && this_consume) {
    auto const &ec = earlier_consume->past_block_consume;
    auto const &nc = this_consume->past_block_consume;
    bool monotonic =
        (ec < nc) ||
        (ec == nc && earlier_consume->current_block_consumed.size() <=
                         this_consume->current_block_consumed.size());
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
        if constexpr (!is_monostate<decltype(arg)>) {
          return arg.narrow(
              std::get<std::decay_t<decltype(arg)>>(change.type_));
        }
        return true;
      },
      type_);
  if (!result)
    return std::unexpected(result.error());
  exclusive_ = exclusive_ || !*result;
  return {};
}

} // namespace hogd
