// outbound_tree.h - a block's tree of outbound messages

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <type_traits>
#include <vector>

#include "hogd/base/compiler.h"
#include "hogd/base/perthread.h"
#include "hogd/base/types.h"
#include "hogd/container/merkle/allocator.h"
#include "outbound_queue.hh"
#include "types.hh"

namespace hogd {

// The tree behind ProposalHeader::outbound_hash (see OutboundHash in
// protocol/outbound_queue.x): the RFC 6962 Merkle tree over a block's
// outbound messages, each once, in ascending order of sender, then message
// id.
//
// Threads insert into a crit-bit tree over the 64 bytes of a message, which
// keeps the messages sorted. The Merkle tree is computed from it once the
// block's inserts are done. An insert takes no lock: it publishes its two
// nodes with one compare-and-swap of a child pointer. Nodes never move and
// are not freed before clear(), and messages cannot be removed.
//
// A path is about log2(n) nodes long unless ids are chosen to share prefixes,
// which can make one sender's path as long as its message count, up to the
// 256 bits of an id.
class OutboundTree {
public:
  // A message's position among the block's messages and its audit path, as
  // in RFC 6962, section 2.1.1.
  struct Proof {
    uint64_t leaf_index = 0;
    uint64_t tree_size = 0;
    // Sibling hashes from the leaf up to the root, lowest first.
    std::vector<SHA256Hash> audit_path;

    bool operator==(const Proof &) const = default;
  };

  OutboundTree() = default;

  // Disable copy and move.
  OutboundTree(const OutboundTree &) = delete;
  OutboundTree &operator=(const OutboundTree &) = delete;
  OutboundTree(OutboundTree &&) noexcept = delete;
  OutboundTree &operator=(OutboundTree &&) noexcept = delete;

  // Adds message to the block. Returns false if the block already had it.
  // Lock-free; any number of threads may call it and contains() at once.
  bool insert(const OutboundMessage &message);

  // Sees every insert that returned before the call began.
  bool contains(const OutboundMessage &message) const;

  // Exact once inserts have stopped.
  size_t size() const { return inserted_.get() - cleared_; }

  bool empty() const
  {
    return root_.load(std::memory_order_acquire) == nullptr;
  }

  // Removes every message and keeps the memory. Nothing else may use the
  // tree during the call.
  void clear();

  // The functions below read the whole tree. They are safe during inserts,
  // but an insert that overlaps one may or may not be included.

  // Calls func(message, leaf_hash) for each message in ascending order.
  template<typename F> void for_each(F &&func) const
  {
    walk([&func](const Leaf &leaf) { func(to_message(leaf.key), leaf.hash); });
  }

  // The block's messages in ascending order.
  std::vector<OutboundMessage> messages() const;

  // The hashes of the Merkle tree's leaves, in order.
  std::vector<SHA256Hash> leaf_hashes() const;

  // The root of the Merkle tree. A large tree is hashed on the default
  // WorkerPool when num_threads is more than one.
  OutboundHash root_hash(size_t num_threads) const;

  // The proof that message is in the block, or nullopt if it is not. Hashes
  // the whole tree.
  std::optional<Proof> prove(const OutboundMessage &message) const;

  static bool verify(const OutboundHash &root, const OutboundMessage &message,
                     const Proof &proof);

  // SHA-256(0x00 || cxs(DomainSeparator("OutboundMessage")) || cxs(message))
  static SHA256Hash leaf_hash(const OutboundMessage &message);

private:
  // cxs(message): the bytes of sender, then of message_id.
  static constexpr size_t kKeyBytes =
      sizeof(ContractAddress) + sizeof(OutboundMessageId);
  static constexpr uint32_t kKeyBits = 8 * kKeyBytes;
  using Key = std::array<uint8_t, kKeyBytes>;

  // Node::bit of a leaf: past every bit an inner node can name.
  static constexpr uint32_t kLeafBit = UINT32_MAX;

  // The cache line an entry is laid out for. Not kCacheLineSize, which is
  // the false-sharing distance: 256 on arm64.
  static constexpr size_t kEntryLineBytes = 64;

  struct Node {
    // The bit an inner node names, counted from the most significant bit of
    // the key's first byte, or kLeafBit.
    uint32_t bit;
  };

  struct Inner : Node {
    // Never null once the node is published.
    std::atomic<Node *> child[2];
  };

  struct Leaf : Node {
    SHA256Hash hash;
    // Puts key at the start of the entry's second line.
    uint8_t padding[4];
    Key key;
  };

  // The two nodes an insert adds. The first line holds all that a descent or
  // a walk of the leaf hashes reads; the second holds the key.
  struct alignas(kEntryLineBytes) Entry {
    Inner inner;
    Leaf leaf;
  };

  static_assert(sizeof(Inner) == 24);
  static_assert(sizeof(Leaf) == 104);
  static_assert(sizeof(Entry) == 2 * kEntryLineBytes);
  // Nothing runs when the allocator drops its regions.
  static_assert(std::is_trivially_destructible_v<Entry>);

  static Key to_key(const OutboundMessage &message)
  {
    Key key;
    std::memcpy(key.data(), message.sender.data(), message.sender.size());
    std::memcpy(key.data() + message.sender.size(), message.message_id.data(),
                message.message_id.size());
    return key;
  }

  static OutboundMessage to_message(const Key &key)
  {
    OutboundMessage message;
    std::memcpy(message.sender.data(), key.data(), message.sender.size());
    std::memcpy(message.message_id.data(), key.data() + message.sender.size(),
                message.message_id.size());
    return message;
  }

  static SHA256Hash leaf_hash(const Key &key);

  // Follows key's bits down from node to a leaf.
  static const Leaf *closest_leaf(const Node *node, const Key &key);

  // Allocates the entry for key, with its leaf ready to publish.
  Entry *new_entry(const Key &key);

  // Calls func(leaf) for each leaf in ascending order.
  template<typename F> void walk(F &&func) const
  {
    // Right-hand children still to visit: at most one per bit of the key.
    std::array<const Node *, kKeyBits> pending;
    size_t num_pending = 0;

    const Node *node = root_.load(std::memory_order_acquire);
    while (node != nullptr) {
      while (node->bit != kLeafBit) {
        const auto *inner = static_cast<const Inner *>(node);
        pending[num_pending++] =
            inner->child[1].load(std::memory_order_acquire);
        node = inner->child[0].load(std::memory_order_acquire);
      }
      func(*static_cast<const Leaf *>(node));
      node = num_pending != 0 ? pending[--num_pending] : nullptr;
    }
  }

  BumpAllocator<Entry> allocator_;
  // Read by every insert and written by almost none, so kept off the lines
  // the allocator writes.
  alignas(kCacheLineSize) std::atomic<Node *> root_ = nullptr;
  // Successful inserts since construction, counted per thread so that
  // inserts do not share a counter's cache line.
  mutable PerThreadCounter<size_t> inserted_;
  // The value of inserted_ at the last clear().
  size_t cleared_ = 0;
};

} // namespace hogd
