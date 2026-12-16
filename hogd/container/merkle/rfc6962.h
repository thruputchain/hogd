// rfc6962.h - the Merkle Tree Hash of RFC 6962, section 2.1, over SHA-256
//
//   MTH({})     = SHA-256()
//   MTH({d})    = SHA-256(0x00 || d)
//   MTH(D[0:n]) = SHA-256(0x01 || MTH(D[0:k]) || MTH(D[k:n]))
//
// where k is the largest power of two smaller than n.

#pragma once

#include <cstddef>
#include <span>
#include <vector>

#include "hogd/base/types.h"
#include "types.hh"

namespace hogd {

class Rfc6962 {
public:
  Rfc6962() = delete;

  // MTH of no leaves.
  static SHA256Hash empty_root();

  // SHA-256(0x00 || leaf).
  static SHA256Hash leaf_hash(std::span<const std::byte> leaf);

  // SHA-256(0x01 || left || right).
  static SHA256Hash node_hash(const SHA256Hash &left, const SHA256Hash &right);

  // Root of the tree whose leaves have these hashes, in this order. A large
  // tree is hashed on the default WorkerPool when num_threads is more than
  // one.
  static SHA256Hash root(std::span<const SHA256Hash> leaf_hashes,
                         size_t num_threads);

  // Audit path (section 2.1.1) of the leaf at index, which must be less than
  // leaf_hashes.size(): its sibling hashes up to the root, lowest first.
  static std::vector<SHA256Hash>
  audit_path(std::span<const SHA256Hash> leaf_hashes, size_t index);

  // Returns true if audit_path proves that the leaf with hash leaf_hash is at
  // leaf_index in the tree of tree_size leaves whose root is root_hash.
  static bool verify_audit_path(const SHA256Hash &root_hash,
                                const SHA256Hash &leaf_hash,
                                uint64_t leaf_index, uint64_t tree_size,
                                std::span<const SHA256Hash> audit_path);
};

} // namespace hogd
