#include "hogd/container/merkle/outbound_tree.h"

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "hogd/base/types.h"
#include "hogd/container/merkle/rfc6962.h"
#include "hogd/crypto/domain_separators.h"
#include "outbound_queue.hh"
#include "types.hh"

namespace hogd {

namespace {

// Bit pos of key, counted from the most significant bit of its first byte.
template<size_t N>
inline unsigned
key_bit(const std::array<uint8_t, N> &key, uint32_t pos)
{
  return (key[pos >> 3] >> (7 - (pos & 7))) & 1U;
}

// The first bit at which a and b differ, or their bit count if equal.
template<size_t N> requires (N % sizeof(uint64_t) == 0)
inline uint32_t
first_differing_bit(const std::array<uint8_t, N> &a,
                    const std::array<uint8_t, N> &b)
{
  for (size_t i = 0; i < N; i += sizeof(uint64_t)) {
    uint64_t x;
    uint64_t y;
    std::memcpy(&x, a.data() + i, sizeof(x));
    std::memcpy(&y, b.data() + i, sizeof(y));
    if (x != y) {
      uint64_t diff = x ^ y;
      // The byte at the lowest address goes in the most significant place.
      if constexpr (std::endian::native == std::endian::little) {
        diff = std::byteswap(diff);
      }
      return static_cast<uint32_t>(8 * i) +
             static_cast<uint32_t>(std::countl_zero(diff));
    }
  }
  return static_cast<uint32_t>(8 * N);
}

} // namespace

SHA256Hash
OutboundTree::leaf_hash(const Key &key)
{
  constexpr size_t kSeparatorBytes = kOutboundMessageDomainSeparatorCxs.size();
  std::array<uint8_t, kSeparatorBytes + kKeyBytes> leaf;
  std::memcpy(leaf.data(), kOutboundMessageDomainSeparatorCxs.data(),
              kSeparatorBytes);
  std::memcpy(leaf.data() + kSeparatorBytes, key.data(), key.size());
  return Rfc6962::leaf_hash(std::as_bytes(std::span(leaf)));
}

SHA256Hash
OutboundTree::leaf_hash(const OutboundMessage &message)
{
  return leaf_hash(to_key(message));
}

const OutboundTree::Leaf *
OutboundTree::closest_leaf(const Node *node, const Key &key)
{
  while (node->bit != kLeafBit) {
    const auto *inner = static_cast<const Inner *>(node);
    node =
        inner->child[key_bit(key, node->bit)].load(std::memory_order_acquire);
  }
  return static_cast<const Leaf *>(node);
}

OutboundTree::Entry *
OutboundTree::new_entry(const Key &key)
{
  // The bump allocator returns storage, not an object.
  Entry *entry = std::construct_at(allocator_.alloc());
  entry->leaf.bit = kLeafBit;
  entry->leaf.hash = leaf_hash(key);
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
        entry = new_entry(key);
      }
      if (slot->compare_exchange_strong(node, &entry->leaf,
                                        std::memory_order_release,
                                        std::memory_order_acquire)) {
        break;
      }
      // Lost to another first insert; node is now its leaf.
    }

    // Every leaf below slot agrees with key on the bits named above slot, so
    // bit is past those.
    const Leaf *closest = closest_leaf(node, key);
    const uint32_t bit = first_differing_bit(key, closest->key);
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
      entry = new_entry(key);
    }
    const unsigned side = key_bit(key, bit);
    entry->inner.bit = bit;
    entry->inner.child[side].store(&entry->leaf, std::memory_order_relaxed);
    entry->inner.child[side ^ 1U].store(node, std::memory_order_relaxed);
    if (slot->compare_exchange_strong(node, &entry->inner,
                                      std::memory_order_release,
                                      std::memory_order_acquire)) {
      break;
    }
    // Lost slot to another insert. The path down to it is unchanged, so
    // resume from here.
  }

  inserted_.inc();
  return true;
}

bool
OutboundTree::contains(const OutboundMessage &message) const
{
  const Node *root = root_.load(std::memory_order_acquire);
  if (root == nullptr) {
    return false;
  }
  const Key key = to_key(message);
  return closest_leaf(root, key)->key == key;
}

void
OutboundTree::clear()
{
  root_.store(nullptr, std::memory_order_release);
  allocator_.reset_all_regions();
  cleared_ = inserted_.get();
}

std::vector<OutboundMessage>
OutboundTree::messages() const
{
  std::vector<OutboundMessage> messages;
  messages.reserve(size());
  walk([&messages](const Leaf &leaf) {
    messages.push_back(to_message(leaf.key));
  });
  return messages;
}

std::vector<SHA256Hash>
OutboundTree::leaf_hashes() const
{
  std::vector<SHA256Hash> hashes;
  hashes.reserve(size());
  walk([&hashes](const Leaf &leaf) { hashes.push_back(leaf.hash); });
  return hashes;
}

OutboundHash
OutboundTree::root_hash(size_t num_threads) const
{
  // Hashing during the walk would keep its cache misses from overlapping.
  return Rfc6962::root(leaf_hashes(), num_threads);
}

std::optional<OutboundTree::Proof>
OutboundTree::prove(const OutboundMessage &message) const
{
  const Key key = to_key(message);
  std::vector<SHA256Hash> hashes;
  hashes.reserve(size());
  std::optional<size_t> index;
  walk([&](const Leaf &leaf) {
    if (leaf.key == key) {
      index = hashes.size();
    }
    hashes.push_back(leaf.hash);
  });
  if (!index.has_value()) {
    return std::nullopt;
  }
  return Proof{.leaf_index = *index,
               .tree_size = hashes.size(),
               .audit_path = Rfc6962::audit_path(hashes, *index)};
}

bool
OutboundTree::verify(const OutboundHash &root, const OutboundMessage &message,
                     const Proof &proof)
{
  return Rfc6962::verify_audit_path(root, leaf_hash(message), proof.leaf_index,
                                    proof.tree_size, proof.audit_path);
}

} // namespace hogd
