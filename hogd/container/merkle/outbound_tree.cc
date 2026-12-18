#include "hogd/container/merkle/outbound_tree.h"

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <memory>
#include <vector>

#include "hogd/base/bits.h"
#include "hogd/base/types.h"
#include "hogd/container/merkle/rfc6962.h"
#include "hogd/crypto/crypto.h"
#include "hogd/crypto/domain_separators.h"
#include "outbound_queue.hh"
#include "types.hh"

namespace hogd {

namespace {

constexpr size_t kBitsPerWord = 64;

// The message's bytes, sender then message_id, as big-endian words.
std::array<uint64_t, 8>
to_key(const OutboundMessage &message)
{
  const auto sender = std::bit_cast<std::array<uint64_t, 4>>(message.sender);
  const auto id = std::bit_cast<std::array<uint64_t, 4>>(message.message_id);
  std::array<uint64_t, 8> key;
  for (size_t i = 0; i < 4; ++i) {
    key[i] = be_to_cpu(sender[i]);
    key[i + 4] = be_to_cpu(id[i]);
  }
  return key;
}

// Bit pos of key, counted from its most significant.
template<size_t N>
inline unsigned
key_bit(const std::array<uint64_t, N> &key, uint32_t pos)
{
  const uint32_t shift = kBitsPerWord - 1 - (pos % kBitsPerWord);
  return (key[pos / kBitsPerWord] >> shift) & 1U;
}

// The first bit at which a and b differ, or their bit count if equal.
template<size_t N>
inline uint32_t
first_differing_bit(const std::array<uint64_t, N> &a,
                    const std::array<uint64_t, N> &b)
{
  for (size_t i = 0; i < N; ++i) {
    if (a[i] != b[i]) {
      return static_cast<uint32_t>((i * kBitsPerWord) +
                                   std::countl_zero(a[i] ^ b[i]));
    }
  }
  return static_cast<uint32_t>(N * kBitsPerWord);
}

} // namespace

OutboundTree::Entry *
OutboundTree::new_entry(const OutboundMessage &message, const Key &key)
{
  // The leaf is cxs(DomainSeparator("OutboundMessage")) || cxs(message).
  SHA256Hasher hasher = Rfc6962::leaf_hasher();
  hasher.update(kOutboundMessageDomainSeparatorCxs);
  hasher.update(message.sender);
  hasher.update(message.message_id);

  // The bump allocator returns storage, not an object.
  Entry *entry = std::construct_at(allocator_.alloc());
  entry->leaf.bit = kLeafBit;
  entry->leaf.hash = hasher.finalize();
  entry->leaf.key = key;
  return entry;
}

bool
OutboundTree::insert(const OutboundMessage &message)
{
  const Key key = to_key(message);

  // The pointer to replace. It only ever moves down key's path.
  std::atomic<Node *> *slot = &root_;
  // Allocated once key is known to be absent, and reused across retries.
  Entry *entry = nullptr;

  while (true) {
    Node *node = slot->load(std::memory_order_acquire);
    if (node == nullptr) {
      // Only an empty tree's root is null. The first message is a leaf alone.
      if (entry == nullptr) {
        entry = new_entry(message, key);
      }
      if (slot->compare_exchange_strong(node, &entry->leaf,
                                        std::memory_order_release,
                                        std::memory_order_acquire)) {
        return true;
      }
      // Lost to another first insert; node is now its leaf.
    }

    // Follow key's bits to a leaf. Every leaf below slot agrees with key on
    // the bits named above slot, so bit is past those.
    const Node *closest = node;
    while (closest->bit != kLeafBit) {
      const auto *inner = static_cast<const Inner *>(closest);
      closest = inner->child[key_bit(key, closest->bit)].load(
          std::memory_order_acquire);
    }
    const uint32_t bit =
        first_differing_bit(key, static_cast<const Leaf *>(closest)->key);
    if (bit == kKeyBits) {
      // Already present. An entry allocated before losing a race to the same
      // message stays unused until clear().
      return false;
    }

    // Key and closest agree on every bit before bit, so closest stays below
    // slot.
    while (node->bit < bit) {
      slot = &static_cast<Inner *>(node)->child[key_bit(key, node->bit)];
      node = slot->load(std::memory_order_acquire);
    }
    if (node->bit == bit) {
      // A concurrent insert put a node naming bit here, so some leaf below it
      // agrees with key for longer than closest does. Look again from here.
      continue;
    }

    // Every leaf below slot differs from key first at bit: split them from
    // key with a node naming it.
    if (entry == nullptr) {
      entry = new_entry(message, key);
    }
    const unsigned side = key_bit(key, bit);
    entry->inner.bit = bit;
    entry->inner.child[side].store(&entry->leaf, std::memory_order_relaxed);
    entry->inner.child[side ^ 1U].store(node, std::memory_order_relaxed);
    if (slot->compare_exchange_strong(node, &entry->inner,
                                      std::memory_order_release,
                                      std::memory_order_acquire)) {
      return true;
    }
    // Lost slot to another insert. The path down to it is unchanged, so
    // resume from here.
  }
}

std::vector<const OutboundTree::Leaf *>
OutboundTree::sorted_leaves() const
{
  std::vector<const Leaf *> leaves;
  // Right-hand children still to visit: at most one per bit of the key.
  std::array<const Node *, kKeyBits> pending;
  size_t num_pending = 0;

  const Node *node = root_.load(std::memory_order_acquire);
  while (node != nullptr) {
    while (node->bit != kLeafBit) {
      const auto *inner = static_cast<const Inner *>(node);
      pending[num_pending++] = inner->child[1].load(std::memory_order_acquire);
      node = inner->child[0].load(std::memory_order_acquire);
    }
    leaves.push_back(static_cast<const Leaf *>(node));
    node = num_pending != 0 ? pending[--num_pending] : nullptr;
  }
  return leaves;
}

OutboundHash
OutboundTree::root_hash(size_t num_threads) const
{
  // The leaf hashes are read out before any hashing, which would keep the
  // walk's cache misses from overlapping.
  std::vector<SHA256Hash> leaf_hashes;
  for (const Leaf *leaf : sorted_leaves()) {
    leaf_hashes.push_back(leaf->hash);
  }
  return Rfc6962::root(leaf_hashes, num_threads);
}

OutboundMessage
OutboundTree::to_message(const Key &key)
{
  std::array<uint64_t, 4> sender;
  std::array<uint64_t, 4> id;
  for (size_t i = 0; i < sender.size(); ++i) {
    sender[i] = cpu_to_be(key[i]);
    id[i] = cpu_to_be(key[i + sender.size()]);
  }
  return OutboundMessage{
      .sender = std::bit_cast<ContractAddress>(sender),
      .message_id = std::bit_cast<OutboundMessageId>(id),
  };
}

OutboundMessageBatch
OutboundTree::leaves() const
{
  OutboundMessageBatch messages;
  for (const Leaf *leaf : sorted_leaves()) {
    messages.push_back(to_message(leaf->key));
  }
  return messages;
}

void
OutboundTree::clear()
{
  root_.store(nullptr, std::memory_order_release);
  allocator_.reset_all_regions();
}

} // namespace hogd
