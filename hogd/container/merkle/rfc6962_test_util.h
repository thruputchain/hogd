// rfc6962_test_util.h - helpers shared by the tests of the RFC 6962 hashing
// and of the trees built on it

#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

#include "hogd/base/log.h"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "types.hh"
#include "x23/vec.h"

namespace hogd {

// The reference functions are the RFC's definitions, sharing nothing with the
// code under test.
class Rfc6962TestUtil {
public:
  Rfc6962TestUtil() = delete;

  static SHA256Hash hash_from_hex(std::string_view hex)
  {
    const std::vector<std::byte> bytes = decode_hex(hex);
    SHA256Hash hash;
    CHECK_EQ(bytes.size(), hash.size());
    std::memcpy(hash.data(), bytes.data(), hash.size());
    return hash;
  }

  // SHA-256(0x00 || leaf).
  static SHA256Hash reference_leaf_hash(std::span<const std::byte> leaf)
  {
    std::vector<std::byte> preimage;
    preimage.reserve(1 + leaf.size());
    preimage.push_back(std::byte{0x00});
    preimage.insert(preimage.end(), leaf.begin(), leaf.end());
    return sha256(x23::BufView(preimage));
  }

  // MTH of RFC 6962, section 2.1, over leaf hashes.
  // NOLINTNEXTLINE(misc-no-recursion)
  static SHA256Hash reference_root(std::span<const SHA256Hash> leaf_hashes)
  {
    const size_t n = leaf_hashes.size();
    if (n == 0) {
      return sha256(x23::BufView());
    }
    if (n == 1) {
      return leaf_hashes[0];
    }
    // The largest power of two smaller than n.
    const size_t k = std::bit_floor(n - 1);
    const SHA256Hash left = reference_root(leaf_hashes.first(k));
    const SHA256Hash right = reference_root(leaf_hashes.subspan(k));
    std::array<uint8_t, 65> preimage;
    preimage[0] = 0x01;
    std::memcpy(preimage.data() + 1, left.data(), 32);
    std::memcpy(preimage.data() + 33, right.data(), 32);
    return sha256(x23::BufView(preimage));
  }
};

} // namespace hogd
