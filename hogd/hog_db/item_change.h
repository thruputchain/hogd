// item_change.h - modification tracking for DB items.
//
// Design Overview:
//
// Each ItemChange tracks modifications to an item. Conceptually, an ItemChange
// has two components: a reservation and a change. The reservation defines what
// should cause conflicts with other changes while the change modifies the
// item's value if committed. Reservations can be combined into their most
// restrictive intersection with narrow(). On the other hand, both reservations
// and changes can be combined together with merge().
//
// This distinction is useful because subtransactions must contain reservations
// that are at least as restrictive as the parent transaction for any given
// item. Otherwise, rolling back could fail because of a lock taken by another
// transaction. Therefore the reservation might have to be more restrictive
// than the change.

#pragma once

#include <array>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "address_auth.hh"
#include "auth_claim.hh"
#include "contract.hh"
#include "hogd/base/compiler.h"
#include "hogd/base/span.h"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/status.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "outbound_queue.hh"
#include "retrocausal_queue.hh"
#include "storage_item.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/format.h"

namespace hogd {

// is_item is a concept that defines the required methods for a class that
// tracks a change to a DB item. Each class that implements this concept is an
// item type.
template<typename T>
concept is_item = requires(T t, HogDbDAO &db, const ItemKey &key, const T &arg,
                           const StorageCostModel *cost_model) {
  // narrow() is called when a transaction wants to modify its pending change to
  // an item.  Makes the change's reservation at least as restrictive as arg.
  // However, does not merge the value change in arg. Instead, the narrowed
  // change replaces the prior change for the item (InvokeTX::request_change).
  //
  // Return values:
  //   true  — narrowing succeeded; reservations are compatible.
  //   false — narrowing failed; the change will be promoted to an exclusive
  //           lock. This is a legitimate outcome (not an error).
  //   error — a structural problem was detected. The error propagates to
  //           the caller and aborts the transaction. Current error codes:
  //           kInvalidExecutorBehavior (executor produced an impossible delta),
  //           kStaleBlock (a sibling block committed and changed the base
  //           state out from under us).
  //
  // narrow() must not fail for I/O or other transient reasons; it operates
  // purely on in-memory state.
  //
  // Note: `t` is the new change, and `arg` is the existing change.
  { t.narrow(arg) } -> std::same_as<HogDbStatus<bool>>;
} && std::formattable<T, char>;

template<is_item T> class PointerItem : public std::unique_ptr<T> {
public:
  template<typename... Args>
  PointerItem(Args &&...args)
    : std::unique_ptr<T>(new T(std::forward<Args>(args)...))
  {}

  PointerItem(PointerItem &&other) noexcept
    : std::unique_ptr<T>(std::move(other)) {};

  PointerItem &operator=(PointerItem &&other) noexcept
  {
    std::unique_ptr<T>::operator=(std::move(other));
    return *this;
  }

  // ItemChange requires a copy constructor;
  // This may be nontrivially expensive; we should correspondinginly increase
  // gas costs for item types that require this pointer indirection.
  PointerItem(const PointerItem &other)
    : std::unique_ptr<T>(new T(*other.get()))
  {}
  PointerItem &operator=(const PointerItem &other)
  {
    std::unique_ptr<T>::reset(new T(*other.get()));
    return *this;
  }

  HogDbStatus<bool> narrow(const PointerItem &pointer_item)
  {
    return this->get()->narrow(*pointer_item.get());
  }

private:
  friend struct std::formatter<PointerItem<T>>;
  friend class ItemChange;
};

} // namespace hogd

template<hogd::is_item T> struct std::formatter<hogd::PointerItem<T>> {
  static constexpr auto parse(format_parse_context &ctx) { return ctx.begin(); }

  static auto format(const hogd::PointerItem<T> &pointer_item, auto &ctx)
  {
    return format_to(ctx.out(), "{}", *pointer_item.get());
  }
};

namespace hogd {

// NNInt128 commutes with other NNInt128's if base + minus >= 0 && base +
// plus does not overflow. The item's value at commit time is base + delta.
class NNInt128 {
public:
  NNInt128(int128_t base, int128_t delta) : base_(base), delta_(delta)
  {
    if (delta_ > 0) {
      plus_ = delta_;
      return;
    }
    minus_ = delta_;
  }

  HogDbStatus<bool> narrow(const NNInt128 &nnint);

  int128_t value() const { return base_ + delta_; }

  int128_t base() const { return base_; }
  int128_t delta() const { return delta_; }
  int128_t plus() const { return plus_; }
  int128_t minus() const { return minus_; }

  bool operator==(const NNInt128 &other) const = default;

private:
  int128_t base_;
  int128_t delta_;
  int128_t plus_{0};  // sum of all positive deltas (positive value)
  int128_t minus_{0}; // sum of all negative deltas (negative value)

  void assert_is_valid() const
  {
    // check for valid bounds.
    assert(minus_ <= 0);
    assert(plus_ >= 0);
    assert(minus_ <= delta_);
    assert(delta_ <= plus_);

    // check that the object is not in a conflict state.
    [[maybe_unused]] auto [ign, of] = overflowing_add(base_, plus_);
    assert(!of);
    assert(base_ + minus_ >= 0 || (base_ < 0 && minus_ == 0));
  }
};

} // namespace hogd

template<> struct std::formatter<hogd::NNInt128> {
  static constexpr auto parse(format_parse_context &ctx) { return ctx.begin(); }

  static auto format(const hogd::NNInt128 &nnint, auto &ctx)
  {
    return format_to(ctx.out(),
                     "NNInt128{{base={}, delta={}, plus={}, minus={}}}",
                     nnint.base(), nnint.delta(), nnint.plus(), nnint.minus());
  }
};
static_assert(hogd::is_item<hogd::NNInt128>);

namespace hogd {

// NNInt128 type, specialized for balance changes.
struct Balance {
public:
  Balance(int128_t balance_change) : delta_(balance_change)
  {
    if (delta_ < 0) {
      sub_ = delta_;
    }
    else {
      add_ = delta_;
    }
  }

  HogDbStatus<bool> narrow(Balance const &other);

  int128_t delta() const { return delta_; }
  int128_t plus() const { return add_; }
  int128_t minus() const { return sub_; }

  bool operator==(const Balance &other) const = default;

private:
  void assert_is_valid() const
  {
    assert(add_ >= 0);
    assert(sub_ <= 0);
    assert(add_ >= delta_);
    assert(sub_ <= delta_);
  }

  int128_t delta_;
  int128_t add_ = 0;
  int128_t sub_ = 0;
};

} // namespace hogd

template<> struct std::formatter<hogd::Balance> {
  static constexpr auto parse(format_parse_context &ctx) { return ctx.begin(); }

  static auto format(const hogd::Balance &bal, auto &ctx)
  {
    return format_to(ctx.out(), "Balance{{delta={}, plus={}, minus={}}}",
                     bal.delta(), bal.plus(), bal.minus());
  }
};

static_assert(hogd::is_item<hogd::Balance>);

namespace hogd {

// Bytes is an item type that manages an opaque variable-length arrays of
// bytes. It commutes with other Bytes's if the array is equal.
struct Bytes {
public:
  Bytes(std::span<const std::byte> buf) : buf_(buf.begin(), buf.end()) {}

  HogDbStatus<bool> narrow(const Bytes &bytes) { return buf_ == bytes.buf_; }

  OwningSpan<const std::byte> value() const
  {
    std::vector<std::byte> buf(buf_);
    auto span = std::span<const std::byte>(buf);
    return OwningSpan(span, [ref = std::move(buf)] {});
  }

  std::span<const std::byte> value_view() const
  {
    return std::span<const std::byte>(buf_);
  }

private:
  std::vector<std::byte> buf_;
};

} // namespace hogd

template<> struct std::formatter<hogd::Bytes> {
  static constexpr auto parse(format_parse_context &ctx) { return ctx.begin(); }

  static auto format(const hogd::Bytes &bytes, auto &ctx)
  {
    auto value = bytes.value();
    auto hex = hogd::encode_hex(value);
    return format_to(ctx.out(), "Bytes{{hex:{}}}", hex);
  }
};
static_assert(hogd::is_item<hogd::Bytes>);

namespace hogd {

// Deletion is an item type that removes the item. It commutes with other
// Deletion's to the same item.
class Deletion {
public:
  static HogDbStatus<void> commit(HogDbDAO &db, const ItemKey &key);
  static HogDbStatus<bool> narrow(const Deletion & /*del*/) { return true; }
};

} // namespace hogd

template<> struct std::formatter<hogd::Deletion> {
  static constexpr auto parse(format_parse_context &ctx) { return ctx.begin(); }
  static auto format(const hogd::Deletion & /*unused*/, auto &ctx)
  {
    return format_to(ctx.out(), "Deletion");
  }
};

static_assert(hogd::is_item<hogd::Deletion>);

namespace hogd {

class DeployedContractData {
public:
  DeployedContractData(DeployedContractHash deployed_contract_hash)
    : deployed_contract_hash_(deployed_contract_hash)
  {}

  HogDbStatus<void> commit(HogDbDAO &db, const ItemKey &key) const;
  HogDbStatus<bool> narrow(const DeployedContractData &deployed_contract_data)
  {
    assert(deployed_contract_hash_ ==
           deployed_contract_data.deployed_contract_hash_);
    return true;
  }

  const DeployedContractHash &deployed_contract_hash() const
  {
    return deployed_contract_hash_;
  }

private:
  DeployedContractHash deployed_contract_hash_;
};

} // namespace hogd

template<> struct std::formatter<hogd::DeployedContractData> {
  static constexpr auto parse(format_parse_context &ctx) { return ctx.begin(); }
  static auto format(const hogd::DeployedContractData &deployed_contract_data,
                     auto &ctx)
  {
    return format_to(ctx.out(),
                     "DeployedContractData{{deployed_contract_hash:{}}}",
                     x23::show(
                         deployed_contract_data.deployed_contract_hash()));
  }
};
static_assert(hogd::is_item<hogd::DeployedContractData>);

namespace hogd {

class NewContractData {
public:
  NewContractData(Contract new_contract)
    : new_contract_(std::move(new_contract))
  {}

  HogDbStatus<bool> narrow(const NewContractData &new_contract_data)
  {
    assert(new_contract_ == new_contract_data.new_contract_);
    return true;
  }

  const Contract &new_contract() const { return new_contract_; }

private:
  Contract new_contract_;
};

} // namespace hogd

template<> struct std::formatter<hogd::NewContractData> {
  static constexpr auto parse(format_parse_context &ctx) { return ctx.begin(); }
  static auto format(const hogd::NewContractData &new_contract_data, auto &ctx)
  {
    return format_to(ctx.out(), "NewContractData{{new_contract:{}}}",
                     x23::show(new_contract_data.new_contract()));
  }
};
static_assert(hogd::is_item<hogd::NewContractData>);

namespace hogd {

class AuthDataItem {
public:
  // A change to an address whose committed row is auth_data.
  AuthDataItem(AddressAuthData auth_data)
    : base_auth_data_(std::move(auth_data))
  {}

  // A change to an address with no committed row. The row it creates requires
  // kDefaultNewAddressRequiredWeight unless the change writes a threshold, and
  // it is created only if the change registers a key or writes a threshold.
  static AuthDataItem for_missing_row();

  void set_new_pk(uint32_t key_id, PublicKeyConfigOpt pk)
  {
    assert(key_id < kMaxSigners);
    pk_changes_[key_id].emplace(std::move(pk));
  }
  void set_new_required_weight(Weight w) { required_weight_change_ = w; }

  HogDbStatus<bool> narrow(const AuthDataItem &auth_data_item) const;

  AddressAuthData const &base_auth_data() const { return base_auth_data_; }
  bool row_exists() const { return row_exists_; }

  // Whether committing this change leaves a row to write.
  bool writes_row() const;

  size_t count_active_keys() const;

  // Whether this change registers a key in a slot while another slot of the
  // table it produces (base_auth_data() with the change applied) holds the
  // same key. Such a table would count one key's weight twice, so every
  // reservation path refuses the change with DuplicateSigner. Only slots the
  // change sets are checked: a duplicate already committed does not block
  // changes that leave it alone, and a change that clears one copy while
  // keeping the other is a move, not a duplicate.
  bool introduces_duplicate_signer() const;

private:
  std::array<std::optional<PublicKeyConfigOpt>, kMaxSigners> pk_changes_;
  std::optional<Weight> required_weight_change_;
  AddressAuthData base_auth_data_;
  bool row_exists_ = true;

  friend struct std::formatter<AuthDataItem>;
  friend class AuthLock;
};

} // namespace hogd

template<> struct std::formatter<hogd::AuthDataItem> {
  static constexpr auto parse(format_parse_context &ctx) { return ctx.begin(); }

  static auto format(const hogd::AuthDataItem &auth_data_item, auto &ctx)
  {
    format_to(ctx.out(), "AuthDataItem{{");
    for (size_t i = 0; i < hogd::kMaxSigners; i++) {
      auto pk = auth_data_item.pk_changes_[i];
      if (pk) {
        format_to(ctx.out(), "{{index:{}, pk:{}}}", i, x23::show(*pk));
      }
    }
    format_to(ctx.out(), "}}");
    return ctx.out();
  }
};
static_assert(hogd::is_item<hogd::PointerItem<hogd::AuthDataItem>>);

namespace hogd {

class ReplayCacheIt {
public:
  ReplayCacheIt(Uniquifier const &uniquifier) : addition_(uniquifier) {}

  HogDbStatus<bool> narrow(const ReplayCacheIt &unused);

  Uniquifier const &addition() const { return addition_; }

private:
  Uniquifier addition_;

  friend struct std::formatter<ReplayCacheIt>;
  friend class ReplayCacheLock;
};

} // namespace hogd

template<> struct std::formatter<hogd::ReplayCacheIt> {
  static constexpr auto parse(format_parse_context &ctx) { return ctx.begin(); }

  static auto format(const hogd::ReplayCacheIt &replay_cache_item, auto &ctx)
  {
    format_to(ctx.out(), "ReplayCacheIt{{");
    format_to(ctx.out(), "addition_: {}, ",
              x23::show(replay_cache_item.addition_));
    format_to(ctx.out(), "}}");
    return ctx.out();
  }
};

namespace hogd {

static_assert(hogd::is_item<hogd::PointerItem<hogd::ReplayCacheIt>>);

class RetrocausalQueueIt {
public:
  RetrocausalQueueIt(RetrocausalQueueDelta delta)
    : delta_(std::move(delta)), max_insert_count_(static_cast<uint16_t>(
                                    delta_.insert.added_entries.size())),
      holds_consumer_slot_(delta_.consume.status() ==
                               RetrocausalQueueConsume::kRcqConsume ||
                           delta_.consume.status() ==
                               RetrocausalQueueConsume::kRcqReplaceConsume)
  {}

  HogDbStatus<bool> narrow(const RetrocausalQueueIt &earlier);

  RetrocausalQueueDelta const &delta() const { return delta_; }

  uint16_t max_insert_count() const { return max_insert_count_; }

  // Whether the transaction deleted or overwrote the key first, leaving
  // HogDb to consume the committed queue.
  bool is_replace() const
  {
    auto status = delta_.consume.status();
    return status == RetrocausalQueueConsume::kRcqReplace ||
           status == RetrocausalQueueConsume::kRcqReplaceConsume;
  }

  // The kRcqConsume arm, or null.
  RetrocausalQueueConsumeDelta const *consume() const
  {
    if (delta_.consume.status() != RetrocausalQueueConsume::kRcqConsume) {
      return nullptr;
    }
    return &*delta_.consume.delta();
  }

  // The current-block entries an explicit consume carries; empty if none.
  std::span<QueueEntry const> current_block_consumed() const
  {
    switch (delta_.consume.status()) {
    case RetrocausalQueueConsume::kRcqConsume:
      return delta_.consume.delta()->current_block_consumed;
    case RetrocausalQueueConsume::kRcqReplaceConsume:
      return delta_.consume.current_block_consumed();
    default:
      return {};
    }
  }

  // True once this change or an earlier narrowed one consumed; the lock keeps
  // the single consumer slot while set, so a rollback never has to reclaim it.
  bool holds_consumer_slot() const { return holds_consumer_slot_; }

private:
  RetrocausalQueueDelta delta_;
  static_assert(std::numeric_limits<uint16_t>::max() >=
                kRetrocausalQueueBlockEntriesMaxLen);
  uint16_t max_insert_count_ = 0;
  bool holds_consumer_slot_ = false;
  // Number of entries consumed from past blocks. Calculated during
  // try_atomic_change_lock and used in commit_change.
  mutable uint64_t consumed_past_entries_{0};

  friend struct std::formatter<RetrocausalQueueIt>;
  friend class ExclusiveLock;
  friend class RetrocausalQueueLock;
};

} // namespace hogd

template<> struct std::formatter<hogd::RetrocausalQueueIt> {
  static constexpr auto parse(format_parse_context &ctx) { return ctx.begin(); }

  static auto format(const hogd::RetrocausalQueueIt &rcq_item, auto &ctx)
  {
    format_to(ctx.out(), "RetrocausalQueueIt{{");
    format_to(ctx.out(), "delta: {}", x23::show(rcq_item.delta()));
    format_to(ctx.out(), "}}");
    return ctx.out();
  }
};

namespace hogd {

static_assert(hogd::is_item<hogd::RetrocausalQueueIt>);

// OutboxIt is what one transaction inserts into one contract's outbound queue
// (protocol outbound_queue.x): the OutboundMessageIds of every
// OutboundQueueInsert the transaction has made there and not discarded. Each
// request carries all of them, not just the latest. The same id may appear
// more than once; each insert is its own message.
//
// Inserts from different transactions commute, so they never conflict on their
// contents; they compete only for the sender's per-block message limit,
// max_outbound_queue_block_entries, which OutboxLock enforces. An outbox change
// is never exclusive.
//
// Outboxes are never written to the DB and have no storage cost. At block
// close each outbox's committed message ids are hashed into that outbox's own
// hash instead.
class OutboxIt {
public:
  explicit OutboxIt(std::vector<OutboundMessageId> message_ids)
    : message_ids_(std::move(message_ids))
  {}

  // Inserts always commute. The narrowed change carries its own ids, which
  // replace the earlier ones; OutboxLock reserves capacity for exactly those,
  // and rolling back to an earlier (shorter) list only gives capacity back, so
  // no high-water mark is needed.
  static HogDbStatus<bool> narrow(const OutboxIt & /*earlier*/) { return true; }

  std::vector<OutboundMessageId> const &message_ids() const
  {
    return message_ids_;
  }
  uint64_t message_count() const { return message_ids_.size(); }

private:
  std::vector<OutboundMessageId> message_ids_;

  friend class OutboxLock;
};

} // namespace hogd

template<> struct std::formatter<hogd::OutboxIt> {
  static constexpr auto parse(format_parse_context &ctx) { return ctx.begin(); }

  static auto format(const hogd::OutboxIt &outbox, auto &ctx)
  {
    return format_to(ctx.out(), "OutboxIt{{messages: {}}}",
                     outbox.message_count());
  }
};

namespace hogd {

static_assert(hogd::is_item<hogd::OutboxIt>);

// ItemChange represents a pending modification to an item.
class ItemChange {
public:
  ItemChange() = default;
  ItemChange(NNInt128 &&nnint) : type_(std::move(nnint)) {}
  ItemChange(Bytes &&bytes) : type_(std::move(bytes)) {}
  ItemChange(Deletion &&d) : type_(std::move(d)) {}
  ItemChange(DeployedContractData &&deployed_contract_data)
    : type_(std::move(deployed_contract_data))
  {}
  ItemChange(NewContractData &&new_contract_data)
    : type_(std::move(new_contract_data))
  {}
  ItemChange(AuthDataItem &&auth_data_item)
    : type_(PointerItem<AuthDataItem>(std::move(auth_data_item)))
  {}
  ItemChange(ReplayCacheIt &&replay_cache)
    : type_(PointerItem<ReplayCacheIt>(std::move(replay_cache)))
  {}
  ItemChange(RetrocausalQueueIt &&rcq) : type_(std::move(rcq)) {}
  ItemChange(OutboxIt &&outbox) : type_(std::move(outbox)) {}
  ItemChange(Balance &&balance) : type_(std::move(balance)) {}
  ItemChange(const ItemChange &) = default;
  ItemChange(ItemChange &&) noexcept = default;
  ItemChange &operator=(const ItemChange &) = default;
  ItemChange &operator=(ItemChange &&) noexcept = default;
  ~ItemChange() = default;

  // getters
  std::optional<int128_t> to_nnint128() const;
  OwningSpan<const std::byte> to_bytes() const;
  std::optional<AuthDataItem> to_auth_data() const;
  std::optional<ReplayCacheIt> to_replay_cache() const;
  std::optional<RetrocausalQueueIt> to_retrocausal_queue() const;
  std::optional<NewContractData> to_new_contract() const;
  std::optional<DeployedContractData> to_new_deployment() const;
  std::optional<Balance> to_balance() const;
  bool is_bytes() const { return std::holds_alternative<Bytes>(type_); }
  bool is_deletion() const { return std::holds_alternative<Deletion>(type_); }
  bool is_nnint128() const { return std::holds_alternative<NNInt128>(type_); }
  bool is_exclusive() const { return exclusive_; }
  bool is_permanent_exclusive() const { return permanent_exclusive_; }
  void set_permanent_exclusive()
  {
    permanent_exclusive_ = true;
    exclusive_ = true;
  }
  bool is_create_contract() const
  {
    return std::holds_alternative<NewContractData>(type_);
  }
  bool is_deploy_contract() const
  {
    return std::holds_alternative<DeployedContractData>(type_);
  }

  std::optional<NNInt128> get_raw_nnint128() const;
  std::optional<SHA256Hash> get_raw_deployed_contract_hash() const;
  bool is_auth_data() const
  {
    return std::holds_alternative<PointerItem<AuthDataItem>>(type_);
  }
  bool is_replay_cache() const
  {
    return std::holds_alternative<PointerItem<ReplayCacheIt>>(type_);
  }
  bool is_retrocausal_queue() const
  {
    return std::holds_alternative<RetrocausalQueueIt>(type_);
  }

  bool is_balance() const { return std::holds_alternative<Balance>(type_); }
  bool is_outbox() const { return std::holds_alternative<OutboxIt>(type_); }

  template<typename T> auto const *get_inner() const
  {
    return std::get_if<T>(&type_);
  }
  template<typename T> auto *get_inner() { return std::get_if<T>(&type_); }

  // narrow combines the reservation of a change into this one.
  HogDbStatus<void> narrow(const ItemChange &change);

  auto get_type() const { return type_.index(); }

private:
  std::variant<std::monostate, NNInt128, Balance, Bytes, Deletion,
               DeployedContractData, NewContractData, PointerItem<AuthDataItem>,
               PointerItem<ReplayCacheIt>, RetrocausalQueueIt, OutboxIt>
      type_;
  bool exclusive_{false};
  bool permanent_exclusive_{false};
  bool change_committed_{false};

  friend struct std::formatter<ItemChange>;
};

// Performance can degrade if an ItemChange becomes too large.
// This is not a hard limit; the current size is 96.  This is a check
// so that we do not accidentally increase the size.
// The biggest type in the ItemChange is NNInt128, which is 64 bytes.
static_assert(sizeof(ItemChange) <= 128);

inline std::optional<int128_t>
ItemChange::to_nnint128() const
{
  if (const auto *tmp = std::get_if<NNInt128>(&type_); tmp)
    return tmp->value();
  return std::nullopt;
}

inline OwningSpan<const std::byte>
ItemChange::to_bytes() const
{
  if (const auto *tmp = std::get_if<Bytes>(&type_); tmp)
    return tmp->value();
  return {};
}

inline std::optional<AuthDataItem>
ItemChange::to_auth_data() const
{
  if (const auto *tmp = std::get_if<PointerItem<AuthDataItem>>(&type_); tmp)
    return *(tmp->get());
  return std::nullopt;
}

inline std::optional<NNInt128>
ItemChange::get_raw_nnint128() const
{
  if (const auto *tmp = std::get_if<NNInt128>(&type_); tmp)
    return *tmp;
  return std::nullopt;
}

inline std::optional<ReplayCacheIt>
ItemChange::to_replay_cache() const
{
  if (const auto *tmp = std::get_if<PointerItem<ReplayCacheIt>>(&type_); tmp)
    return *(tmp->get());
  return std::nullopt;
}

inline std::optional<RetrocausalQueueIt>
ItemChange::to_retrocausal_queue() const
{
  if (const auto *tmp = std::get_if<RetrocausalQueueIt>(&type_); tmp)
    return *tmp;
  return std::nullopt;
}

inline std::optional<NewContractData>
ItemChange::to_new_contract() const
{
  if (const auto *tmp = std::get_if<NewContractData>(&type_); tmp)
    return *tmp;
  return std::nullopt;
}

inline std::optional<DeployedContractData>
ItemChange::to_new_deployment() const
{
  if (const auto *tmp = std::get_if<DeployedContractData>(&type_); tmp)
    return *tmp;
  return std::nullopt;
}

inline std::optional<Balance>
ItemChange::to_balance() const
{
  if (const auto *tmp = std::get_if<Balance>(&type_); tmp)
    return *tmp;
  return std::nullopt;
}

/*
inline HogDbStatus<ItemChange>
make_balance_change(HogDbDAO &db, const Address &addr, int128_t delta)
{
  auto balance = db.read_address_balance(addr);
  if (!balance.has_value()) {
    if (balance.error() != HogDbCode::kNotFound) {
      return balance.error();
    }
    balance = 0;
  }
  auto out = ItemChange(NNInt128(*balance, delta));
  return HogDbStatus<ItemChange>(std::in_place_t{}, std::move(out));
} */

} // namespace hogd

template<> struct std::formatter<hogd::ItemChange> {
  static constexpr auto parse(format_parse_context &ctx) { return ctx.begin(); }
  static auto format(const hogd::ItemChange &item_change, auto &ctx)
  {
    std::visit(
        [&ctx, &item_change](auto &&arg) {
          if constexpr (!std::same_as<std::decay_t<decltype(arg)>,
                                      std::monostate>) {
            format_to(ctx.out(), "Exclusive(Permanent): {}({}), {}",
                      item_change.exclusive_, item_change.permanent_exclusive_,
                      arg);
          }
          else {
            format_to(ctx.out(), "monostate");
          }
        },
        item_change.type_);
    return ctx.out();
  }
};
