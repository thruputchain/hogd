#include "hogd/container/merkle/outbound_tree.h"

#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

#include "hogd/base/types.h"
#include "hogd/container/merkle/rfc6962.h"
#include "hogd/crypto/crypto.h"
#include "hogd/crypto/domain_separators.h"
#include "outbound_queue.hh"
#include "types.hh"
#include "x23/vec.h"

namespace hogd {

namespace {

// Bit pos of key, counted from the most significant bit of its first byte, so
// that keys sort by their bits as they sort by their bytes.
template<size_t N>
inline unsigned
key_bit(const std::array<uint8_t, N> &key, uint32_t pos)
{
  return (key[pos >> 3] >> (7 - (pos & 7))) & 1U;
}

// The position of the first bit at which a and b differ, or the number of
// bits in a key if they are equal.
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
      // Put the byte at the lowest address in the most significant place.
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
  // The RFC's leaf prefix, then the leaf: the domain separator and
  // cxs(message), which is the key.
  constexpr size_t kSeparatorBytes = kOutboundMessageDomainSeparatorCxs.size();
  std::array<uint8_t, 1 + kSeparatorBytes + kKeyBytes> preimage;
  preimage[0] = 0x00;
  std::memcpy(preimage.data() + 1, kOutboundMessageDomainSeparatorCxs.data(),
              kSeparatorBytes);
  std::memcpy(preimage.data() + 1 + kSeparatorBytes, key.data(), key.size());
  return sha256(x23::BufView(preimage));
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

  // The pointer this insert is trying to replace. It starts at the root and
  // only ever moves down the path that key's bits select.
  std::atomic<Node *> *slot = &root_;
  // Allocated once key is known to be absent, and reused across retries.
  Entry *entry = nullptr;

  while (true) {
    Node *node = slot->load(std::memory_order_acquire);
    if (node == nullptr) {
      // The tree is empty: only the root is ever null. The first message is
      // a leaf alone.
      if (entry == nullptr) {
        entry = new_entry(key);
      }
      if (slot->compare_exchange_strong(node, &entry->leaf,
                                        std::memory_order_release,
                                        std::memory_order_acquire)) {
        break;
      }
      // Another insert published the first message; node is now its leaf.
    }

    // Find where key first differs from a leaf below slot. Every leaf below
    // slot agrees with key on the bits named above slot, so this is past
    // those.
    const Leaf *closest = closest_leaf(node, key);
    const uint32_t bit = first_differing_bit(key, closest->key);
    if (bit == kKeyBits) {
      // Already in the block. If an entry was allocated, an insert of the
      // same message won a race against this one, and the entry stays unused
      // until clear().
      return false;
    }

    // Go down to where a node naming that bit belongs: below every node on
    // key's path that names an earlier bit. closest is still below slot when
    // this stops, because key and closest agree on all of those bits.
    while (node->bit < bit) {
      slot = &static_cast<Inner *>(node)->child[key_bit(key, node->bit)];
      node = slot->load(std::memory_order_acquire);
    }
    if (node->bit == bit) {
      // An insert that ran since closest was found has put a node naming
      // this bit here, so a leaf below it agrees with key for longer than
      // closest does. Look again from here.
      continue;
    }

    // Every leaf below slot agrees with closest up to and including bit, so
    // all of them differ from key first at bit. Put a node naming bit in
    // their place, with them on one side and key on the other.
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
    // Another insert took slot first. What it published is below slot, and
    // the path down to slot is as it was, so resume from here.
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
  // Reading the leaf hashes out before hashing anything, rather than hashing
  // as the walk reaches each leaf, lets the processor overlap the walk's
  // cache misses. On a large tree that is much the faster of the two.
  return rfc6962_root(leaf_hashes(), num_threads);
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
               .audit_path = rfc6962_audit_path(hashes, *index)};
}

bool
OutboundTree::verify(const OutboundHash &root, const OutboundMessage &message,
                     const Proof &proof)
{
  return rfc6962_verify_audit_path(root, leaf_hash(message), proof.leaf_index,
                                   proof.tree_size, proof.audit_path);
}

} // namespace hogd
