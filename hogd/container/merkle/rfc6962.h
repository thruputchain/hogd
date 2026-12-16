// rfc6962.h - the Merkle Tree Hash of RFC 6962, section 2.1, over SHA-256
//
// The tree of n leaves splits after the largest power of two smaller than n:
//
//   MTH({})     = SHA-256()
//   MTH({d})    = SHA-256(0x00 || d)
//   MTH(D[0:n]) = SHA-256(0x01 || MTH(D[0:k]) || MTH(D[k:n]))
//
// Everything here works on leaf hashes, SHA-256(0x00 || d), rather than on the
// leaves, so a caller can hash its leaves wherever is cheapest.

#pragma once

#include <cstddef>
#include <span>
#include <vector>

#include "hogd/base/types.h"
#include "types.hh"

namespace hogd {

// MTH of no leaves: SHA-256 of the empty string.
SHA256Hash rfc6962_empty_root();

// SHA-256(0x00 || leaf).
SHA256Hash rfc6962_leaf_hash(std::span<const std::byte> leaf);

// SHA-256(0x01 || left || right).
SHA256Hash rfc6962_node_hash(const SHA256Hash &left, const SHA256Hash &right);

// Root of the tree whose leaves have these hashes, in this order. With more
// than one thread, a tree large enough to be worth splitting is hashed on the
// default WorkerPool. The result does not depend on num_threads.
SHA256Hash rfc6962_root(std::span<const SHA256Hash> leaf_hashes,
                        size_t num_threads = 1);

// Audit path of the leaf at index (section 2.1.1): the sibling hashes on the
// way from that leaf to the root, lowest first. index must be less than
// leaf_hashes.size(). Hashes about as much as rfc6962_root() does.
std::vector<SHA256Hash>
rfc6962_audit_path(std::span<const SHA256Hash> leaf_hashes, size_t index);

// Returns true if audit_path proves that the leaf with hash leaf_hash is at
// leaf_index in the tree of tree_size leaves with this root. A path of the
// wrong length for that position fails.
bool rfc6962_verify_audit_path(const SHA256Hash &root,
                               const SHA256Hash &leaf_hash, uint64_t leaf_index,
                               uint64_t tree_size,
                               std::span<const SHA256Hash> audit_path);

} // namespace hogd
