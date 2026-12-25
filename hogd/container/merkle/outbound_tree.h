// outbound_tree.h - a block's tree of outbound messages

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "hogd/base/compiler.h"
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
// block's inserts are done. An insert publishes its two nodes with one
// compare-and-swap of a child pointer and locks nothing in the tree. Nodes
// never move and are not freed before clear(), and messages cannot be
// removed.
//
// A path is about log2(n) nodes long unless ids are chosen to share prefixes,
// which can make one sender's path as long as its message count, up to the
// 256 bits of an id.
class OutboundTree {
public:
  OutboundTree() = default;

  // Disable copy and move.
  OutboundTree(const OutboundTree &) = delete;
  OutboundTree &operator=(const OutboundTree &) = delete;
  OutboundTree(OutboundTree &&) noexcept = delete;
  OutboundTree &operator=(OutboundTree &&) noexcept = delete;

  // Adds message to the block. Returns false if the block already had it.
  // Any number of threads may call it at once. The tree is updated without a
  // lock, but the call is not lock-free: the allocator takes its lock each
  // time a thread uses up its chunk of entries.
  bool insert(const OutboundMessage &message);

  // The root of the Merkle tree. Safe during inserts, but an insert that
  // overlaps it may or may not be included. A large tree is hashed on the
  // default WorkerPool when num_threads is more than one.
  OutboundHash root_hash(size_t num_threads) const;

  // The tree's leaves: every message, once, in ascending order. Nothing may
  // insert during the call.
  OutboundMessageBatch leaves() const;

  // Removes every message and keeps the memory. Nothing else may use the
  // tree during the call.
  void clear();

private:
  // A message's bytes, sender then message_id, as big-endian words, so that
  // keys compare word by word as the bytes do.
  using Key = std::array<uint64_t, 8>;
  static_assert(sizeof(Key) ==
                sizeof(ContractAddress) + sizeof(OutboundMessageId));
  static constexpr uint32_t kKeyBits = 8 * sizeof(Key);

  // Node::bit of a leaf: past every bit an inner node can name.
  static constexpr uint32_t kLeafBit = UINT32_MAX;

  // The cache line an entry is laid out for. Not kCacheLineSize, which is
  // the false-sharing distance: 256 on arm64.
  static constexpr size_t kEntryLineBytes = 64;

  struct Node {
    // The bit an inner node names, counted from the key's most significant,
    // or kLeafBit.
    uint32_t bit;
  };

  struct Inner : Node {
    // Never null once the node is published.
    std::atomic<Node *> child[2];
  };

  struct Leaf : Node {
    SHA256Hash hash;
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

  // Allocates the entry for message, with its leaf ready to publish.
  Entry *new_entry(const OutboundMessage &message, const Key &key);

  // Calls visit(leaf) on each leaf, in ascending order of their messages.
  template<typename F> void for_each_leaf(F &&visit) const;
  // The message whose key is key.
  static OutboundMessage to_message(const Key &key);

  BumpAllocator<Entry> allocator_;
  // Read by every insert and written by almost none, so kept off the lines
  // the allocator writes.
  alignas(kCacheLineSize) std::atomic<Node *> root_ = nullptr;
};

} // namespace hogd
