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

#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "types.hh"

namespace hogd {

class Rfc6962 {
public:
  Rfc6962() = delete;

  // A hasher that has taken a leaf's prefix. Update it with the leaf, and
  // what it finalizes to is the leaf's hash, SHA-256(0x00 || leaf).
  static SHA256Hasher leaf_hasher();

  // Root of the tree whose leaves have these hashes, in this order. A large
  // tree is hashed on the default WorkerPool when num_threads is more than
  // one.
  static SHA256Hash root(std::span<const SHA256Hash> leaf_hashes,
                         size_t num_threads);
};

} // namespace hogd
