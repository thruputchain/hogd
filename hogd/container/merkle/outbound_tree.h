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
#include "hogd/base/os.h"
#include "hogd/base/perthread.h"
#include "hogd/base/types.h"
#include "hogd/container/merkle/allocator.h"
#include "outbound_queue.hh"
#include "types.hh"

namespace hogd {

// The tree behind ProposalHeader::outbound_hash: the Merkle tree of RFC 6962
// whose leaves are a block's outbound messages, each once, in ascending order
// of sender, then message id. OutboundHash in protocol/outbound_queue.x
// specifies it.
//
// Example:
// OutboundTree tree;
//
// Any number of threads, while the block runs:
// tree.insert(OutboundMessage{.sender = contract, .message_id = id});
//
// Once the block's inserts are done:
// OutboundHash root = tree.root_hash();
// std::optional<OutboundTree::Proof> proof = tree.prove(message);
//
// This returns true:
// OutboundTree::verify(root, message, *proof);
//
// A leaf's position in the Merkle tree is its rank among the block's
// messages, so no part of that tree is known until the last message is in.
// What the block's threads insert into is a set that keeps the messages
// sorted; the Merkle tree is computed from it afterwards.
//
// The set is a crit-bit tree over the 64 bytes of a message. An inner node
// names one bit of the key: the leaves under it agree on every earlier bit,
// those under child 0 have the bit clear and those under child 1 have it set.
// The bits named grow along every path from the root, so the leaves read
// left to right are in ascending order of their bytes.
//
// An insert never locks. It allocates a leaf and an inner node, points the
// inner node at the leaf and at the subtree whose place it will take, and
// publishes both with one compare-and-swap of the pointer to that subtree.
// It writes nothing else that another thread can see, and a failed
// compare-and-swap means another insert succeeded at that pointer. A node is
// never changed after it is published (only an inner node's child pointers
// are, and only by such a swap), never moves and is never freed while the
// tree is in use, so readers need no protection and there is nothing to
// rebalance. Messages cannot be removed.
//
// The shape depends only on the messages, not on the order of their inserts.
// A path is at most 512 inner nodes long, and about log2 of the number of
// messages when the keys do not share long prefixes, as senders, which are
// hashes, do not. A contract chooses its message ids and can make them share
// prefixes, which gives its own messages a path as long as their number. What
// bounds that is the limit on one sender's inserts in a block
// (max_outbound_queue_block_entries), which the tree leaves to its caller.
//
// Nodes come from a bump allocator and are freed together, by clear() or the
// destructor.
class OutboundTree {
public:
  // What prove() returns: where a message's leaf is and its audit path, as in
  // RFC 6962, section 2.1.1.
  struct Proof {
    // Position of the leaf among the block's messages in ascending order.
    uint64_t leaf_index = 0;
    // Number of messages in the block.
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

  // Adds message to the block. Returns true if this call added it and false
  // if the block already had it: the tree has one leaf per message however
  // many times it is inserted. Lock-free, and safe to call from any number of
  // threads at once, along with contains().
  bool insert(const OutboundMessage &message);

  // Returns true if the block has message. Sees every insert that returned
  // before the call began.
  bool contains(const OutboundMessage &message) const;

  // The number of messages in the block. Exact once inserts have stopped.
  size_t size() const { return inserted_.get() - cleared_; }

  bool empty() const
  {
    return root_.load(std::memory_order_acquire) == nullptr;
  }

  // Removes every message and keeps the memory for the next block. Nothing
  // else may use the tree during the call.
  void clear();

  // The functions below read the whole tree. They are safe to call during
  // inserts, but describe the block only once its inserts have stopped: an
  // insert that overlaps one may or may not be included.

  // Calls func(message, leaf_hash) for each message in ascending order, where
  // leaf_hash is leaf_hash(message).
  template<typename F> void for_each(F &&func) const
  {
    walk([&func](const Leaf &leaf) { func(to_message(leaf.key), leaf.hash); });
  }

  // The block's messages in ascending order.
  std::vector<OutboundMessage> messages() const;

  // The hashes of the Merkle tree's leaves, in order.
  std::vector<SHA256Hash> leaf_hashes() const;

  // The root of the Merkle tree: SHA-256 of the empty string for a block with
  // no messages. A large tree is hashed on the default WorkerPool when
  // num_threads is more than one.
  OutboundHash root_hash(size_t num_threads = available_parallelism()) const;

  // Returns the proof that message is in the block, or nullopt if it is not.
  // Reads and hashes the whole tree, as root_hash() does.
  std::optional<Proof> prove(const OutboundMessage &message) const;

  // Returns true if proof shows that message is in the block whose tree has
  // this root.
  static bool verify(const OutboundHash &root, const OutboundMessage &message,
                     const Proof &proof);

  // The hash of message's leaf in the Merkle tree:
  //   SHA-256(0x00 || cxs(DomainSeparator("OutboundMessage")) || cxs(message))
  static SHA256Hash leaf_hash(const OutboundMessage &message);

private:
  // A message as its leaf orders it: the bytes of sender, then of message_id.
  // These are also cxs(message), the bytes its leaf hashes.
  static constexpr size_t kKeyBytes =
      sizeof(ContractAddress) + sizeof(OutboundMessageId);
  static constexpr uint32_t kKeyBits = 8 * kKeyBytes;
  using Key = std::array<uint8_t, kKeyBytes>;

  // What Node::bit holds in a leaf. It is larger than any bit an inner node
  // names, so a descent that stops at the first node naming a bit past some
  // position also stops at a leaf.
  static constexpr uint32_t kLeafBit = UINT32_MAX;

  struct Node {
    // In an inner node, the position of the bit it names, counted from the
    // most significant bit of the key's first byte. In a leaf, kLeafBit.
    uint32_t bit;
  };

  struct Inner : Node {
    // Never null once the node is published.
    std::atomic<Node *> child[2];
  };

  struct Leaf : Node {
    SHA256Hash hash;
    // Puts key at the start of the entry's second cache line.
    uint8_t unused[4];
    Key key;
  };

  // The two nodes an insert adds, in one allocation. An entry's first cache
  // line has everything a descent or a walk of the leaf hashes reads, and its
  // second has the key, which is read only to compare against another key.
  //
  // The first message of a block has no inner node; its entry's is unused.
  struct alignas(64) Entry {
    Inner inner;
    Leaf leaf;
  };

  static_assert(sizeof(Inner) == 24);
  static_assert(sizeof(Leaf) == 104);
  static_assert(sizeof(Entry) == 128);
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

  // Follows key's bits down from node to a leaf. No leaf under node agrees
  // with key for longer than the one returned, unless an insert adds one
  // during the descent.
  static const Leaf *closest_leaf(const Node *node, const Key &key);

  // Allocates the entry for key, with its leaf ready to publish.
  Entry *new_entry(const Key &key);

  // Calls func(leaf) for each leaf in ascending order.
  template<typename F> void walk(F &&func) const
  {
    // The right-hand children still to visit, one for each inner node on the
    // way down to the current leaf. The bits those nodes name are distinct,
    // so there are never more than kKeyBits of them.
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
  // Null until the first insert, then never null again until clear(). Every
  // insert reads it and almost none write it, so it stays off the cache
  // lines that the allocator writes.
  alignas(kCacheLineSize) std::atomic<Node *> root_ = nullptr;
  // Counts successful inserts since construction. A counter shared by the
  // inserting threads would have them contend for its cache line on every
  // insert, so each counts its own.
  mutable PerThreadCounter<size_t> inserted_;
  // The value of inserted_ at the last clear().
  size_t cleared_ = 0;
};

} // namespace hogd
