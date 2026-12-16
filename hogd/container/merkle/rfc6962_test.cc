#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <span>
#include <string_view>
#include <vector>

#include "hogd/base/log.h"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/container/merkle/rfc6962.h"
#include "hogd/crypto/crypto.h"
#include "types.hh"
#include "x23/vec.h"

namespace hogd {

namespace {

SHA256Hash
hash_from_hex(std::string_view hex)
{
  const std::vector<std::byte> bytes = decode_hex(hex);
  SHA256Hash hash;
  CHECK_EQ(bytes.size(), hash.size());
  std::memcpy(hash.data(), bytes.data(), hash.size());
  return hash;
}

// The two functions below are the RFC's definitions, which are recursive,
// written as the RFC gives them. The functions under test are checked against
// them.
// NOLINTBEGIN(misc-no-recursion)

// MTH of RFC 6962, section 2.1.
SHA256Hash
reference_root(std::span<const SHA256Hash> leaf_hashes)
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
  std::array<uint8_t, 65> preimage;
  preimage[0] = 0x01;
  const SHA256Hash left = reference_root(leaf_hashes.first(k));
  const SHA256Hash right = reference_root(leaf_hashes.subspan(k));
  std::memcpy(preimage.data() + 1, left.data(), 32);
  std::memcpy(preimage.data() + 33, right.data(), 32);
  return sha256(x23::BufView(preimage));
}

// PATH of RFC 6962, section 2.1.1.
std::vector<SHA256Hash>
reference_path(size_t m, std::span<const SHA256Hash> leaf_hashes)
{
  const size_t n = leaf_hashes.size();
  if (n == 1) {
    return {};
  }
  const size_t k = std::bit_floor(n - 1);
  std::vector<SHA256Hash> path;
  if (m < k) {
    path = reference_path(m, leaf_hashes.first(k));
    path.push_back(reference_root(leaf_hashes.subspan(k)));
  }
  else {
    path = reference_path(m - k, leaf_hashes.subspan(k));
    path.push_back(reference_root(leaf_hashes.first(k)));
  }
  return path;
}

// NOLINTEND(misc-no-recursion)

// The leaves of Certificate Transparency's reference test vectors.
std::vector<SHA256Hash>
ct_leaf_hashes(size_t n)
{
  static constexpr std::array<std::string_view, 8> kLeaves = {
      "",
      "00",
      "10",
      "2021",
      "3031",
      "40414243",
      "5051525354555657",
      "606162636465666768696a6b6c6d6e6f",
  };
  CHECK_LE(n, kLeaves.size());
  std::vector<SHA256Hash> hashes;
  hashes.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    hashes.push_back(rfc6962_leaf_hash(decode_hex(kLeaves[i])));
  }
  return hashes;
}

// n distinct leaf hashes.
std::vector<SHA256Hash>
numbered_leaf_hashes(size_t n)
{
  std::vector<SHA256Hash> hashes;
  hashes.reserve(n);
  for (uint64_t i = 0; i < n; ++i) {
    hashes.push_back(rfc6962_leaf_hash(std::as_bytes(std::span(&i, 1))));
  }
  return hashes;
}

std::vector<SHA256Hash>
hashes_from_hex(std::initializer_list<std::string_view> hex)
{
  std::vector<SHA256Hash> hashes;
  hashes.reserve(hex.size());
  for (std::string_view h : hex) {
    hashes.push_back(hash_from_hex(h));
  }
  return hashes;
}

TEST(Rfc6962, EmptyRoot)
{
  const SHA256Hash expected = hash_from_hex(
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(rfc6962_empty_root(), expected);
  EXPECT_EQ(rfc6962_root({}), expected);
  EXPECT_EQ(rfc6962_root({}, /*num_threads=*/8), expected);
}

TEST(Rfc6962, LeafAndNodeHashesAreDomainSeparated)
{
  // SHA-256(0x00).
  EXPECT_EQ(rfc6962_leaf_hash({}),
            hash_from_hex("6e340b9cffb37a989ca544e6bb780a2c"
                          "78901d3fb33738768511a30617afa01d"));

  SHA256Hash a;
  SHA256Hash b;
  a.fill(0x11);
  b.fill(0x22);
  std::array<uint8_t, 65> preimage;
  preimage[0] = 0x01;
  std::memcpy(preimage.data() + 1, a.data(), 32);
  std::memcpy(preimage.data() + 33, b.data(), 32);
  EXPECT_EQ(rfc6962_node_hash(a, b), sha256(x23::BufView(preimage)));
  // The order of the children matters.
  EXPECT_NE(rfc6962_node_hash(a, b), rfc6962_node_hash(b, a));
}

TEST(Rfc6962, CertificateTransparencyRoots)
{
  static constexpr std::array<std::string_view, 8> kRoots = {
      "6e340b9cffb37a989ca544e6bb780a2c78901d3fb33738768511a30617afa01d",
      "fac54203e7cc696cf0dfcb42c92a1d9dbaf70ad9e621f4bd8d98662f00e3c125",
      "aeb6bcfe274b70a14fb067a5e5578264db0fa9b51af5e0ba159158f329e06e77",
      "d37ee418976dd95753c1c73862b9398fa2a2cf9b4ff0fdfe8b30cd95209614b7",
      "4e3bbb1f7b478dcfe71fb631631519a3bca12c9aefca1612bfce4c13a86264d4",
      "76e67dadbcdf1e10e1b74ddc608abd2f98dfb16fbce75277b5232a127f2087ef",
      "ddb89be403809e325750d3d263cd78929c2942b7942a34b77e122c9594a74c8c",
      "5dc9da79a70659a9ad559cb701ded9a2ab9d823aad2f4960cfe370eff4604328",
  };
  for (size_t n = 1; n <= kRoots.size(); ++n) {
    EXPECT_EQ(rfc6962_root(ct_leaf_hashes(n)), hash_from_hex(kRoots[n - 1]))
        << n;
  }
}

TEST(Rfc6962, CertificateTransparencyAuditPaths)
{
  struct Case {
    size_t index;
    size_t tree_size;
    std::vector<SHA256Hash> path;
  };
  const std::vector<Case> cases = {
      {0, 1, {}},
      {0, 8,
       hashes_from_hex({
           "96a296d224f285c67bee93c30f8a309157f0daa35dc5b87e410b78630a09cfc7",
           "5f083f0a1a33ca076a95279832580db3e0ef4584bdff1f54c8a360f50de3031e",
           "6b47aaf29ee3c2af9af889bc1fb9254dabd31177f16232dd6aab035ca39bf6e4",
       })},
      {5, 8,
       hashes_from_hex({
           "bc1a0643b12e4d2d7c77918f44e0f4f79a838b6cf9ec5b5c283e1f4d88599e6b",
           "ca854ea128ed050b41b35ffc1b87b8eb2bde461e9e3b5596ece6b9d5975a0ae0",
           "d37ee418976dd95753c1c73862b9398fa2a2cf9b4ff0fdfe8b30cd95209614b7",
       })},
      {2, 3,
       hashes_from_hex({
           "fac54203e7cc696cf0dfcb42c92a1d9dbaf70ad9e621f4bd8d98662f00e3c125",
       })},
      {1, 5,
       hashes_from_hex({
           "6e340b9cffb37a989ca544e6bb780a2c78901d3fb33738768511a30617afa01d",
           "5f083f0a1a33ca076a95279832580db3e0ef4584bdff1f54c8a360f50de3031e",
           "bc1a0643b12e4d2d7c77918f44e0f4f79a838b6cf9ec5b5c283e1f4d88599e6b",
       })},
      // The last leaf of five has no sibling until the root.
      {4, 5,
       hashes_from_hex({
           "d37ee418976dd95753c1c73862b9398fa2a2cf9b4ff0fdfe8b30cd95209614b7",
       })},
      {6, 7,
       hashes_from_hex({
           "0ebc5d3437fbe2db158b9f126a1d118e308181031d0a949f8dededebc558ef6a",
           "d37ee418976dd95753c1c73862b9398fa2a2cf9b4ff0fdfe8b30cd95209614b7",
       })},
  };
  for (const Case &c : cases) {
    const std::vector<SHA256Hash> leaves = ct_leaf_hashes(c.tree_size);
    EXPECT_EQ(rfc6962_audit_path(leaves, c.index), c.path)
        << c.index << " of " << c.tree_size;
    EXPECT_TRUE(rfc6962_verify_audit_path(rfc6962_root(leaves), leaves[c.index],
                                          c.index, c.tree_size, c.path))
        << c.index << " of " << c.tree_size;
  }
}

TEST(Rfc6962, RootMatchesDefinition)
{
  const std::vector<SHA256Hash> leaves = numbered_leaf_hashes(300);
  for (size_t n = 0; n <= leaves.size(); ++n) {
    const std::span<const SHA256Hash> prefix = std::span(leaves).first(n);
    EXPECT_EQ(rfc6962_root(prefix), reference_root(prefix)) << n;
  }
}

TEST(Rfc6962, ParallelRootMatchesDefinition)
{
  // Sizes on either side of the powers of two at which the tree is cut into
  // runs, and some that are not close to one.
  const std::vector<size_t> sizes = {2047,  2048,  2049,  3000,  4095,
                                     4096,  4097,  8191,  8192,  8193,
                                     20000, 65535, 65536, 65537, 100003};
  const std::vector<SHA256Hash> leaves = numbered_leaf_hashes(sizes.back());
  for (size_t n : sizes) {
    const std::span<const SHA256Hash> prefix = std::span(leaves).first(n);
    const SHA256Hash expected = reference_root(prefix);
    for (size_t num_threads : {0, 1, 2, 3, 8, 64}) {
      EXPECT_EQ(rfc6962_root(prefix, num_threads), expected)
          << n << " leaves, " << num_threads << " threads";
    }
  }
}

TEST(Rfc6962, AuditPathMatchesDefinitionAndVerifies)
{
  const std::vector<SHA256Hash> all = numbered_leaf_hashes(70);
  for (size_t n = 1; n <= all.size(); ++n) {
    const std::span<const SHA256Hash> leaves = std::span(all).first(n);
    const SHA256Hash root = reference_root(leaves);
    for (size_t index = 0; index < n; ++index) {
      const std::vector<SHA256Hash> path = rfc6962_audit_path(leaves, index);
      EXPECT_EQ(path, reference_path(index, leaves)) << index << " of " << n;
      EXPECT_TRUE(
          rfc6962_verify_audit_path(root, leaves[index], index, n, path))
          << index << " of " << n;
    }
  }
}

TEST(Rfc6962, VerifyRejectsWhatThePathDoesNotProve)
{
  const std::vector<SHA256Hash> all = numbered_leaf_hashes(41);
  for (size_t n : {1, 2, 3, 5, 8, 13, 32, 33, 41}) {
    const std::span<const SHA256Hash> leaves = std::span(all).first(n);
    const SHA256Hash root = reference_root(leaves);
    for (size_t index = 0; index < n; ++index) {
      const std::vector<SHA256Hash> path = rfc6962_audit_path(leaves, index);
      const SHA256Hash &leaf = leaves[index];
      ASSERT_TRUE(rfc6962_verify_audit_path(root, leaf, index, n, path));

      // Another root, another leaf.
      SHA256Hash other = root;
      other[31] ^= 0x01;
      EXPECT_FALSE(rfc6962_verify_audit_path(other, leaf, index, n, path));
      other = leaf;
      other[0] ^= 0x80;
      EXPECT_FALSE(rfc6962_verify_audit_path(root, other, index, n, path));

      // Every other position in the tree.
      for (size_t wrong = 0; wrong < n; ++wrong) {
        if (wrong != index) {
          EXPECT_FALSE(rfc6962_verify_audit_path(root, leaf, wrong, n, path))
              << index << " as " << wrong << " of " << n;
        }
      }

      // A position outside the tree, and a tree with no leaves.
      EXPECT_FALSE(rfc6962_verify_audit_path(root, leaf, n, n, path));
      EXPECT_FALSE(rfc6962_verify_audit_path(root, leaf, index, 0, path));

      // Each sibling changed, and a path one too short or one too long.
      for (size_t i = 0; i < path.size(); ++i) {
        std::vector<SHA256Hash> changed = path;
        changed[i][7] ^= 0x10;
        EXPECT_FALSE(rfc6962_verify_audit_path(root, leaf, index, n, changed));
      }
      if (!path.empty()) {
        std::vector<SHA256Hash> shorter = path;
        shorter.pop_back();
        EXPECT_FALSE(rfc6962_verify_audit_path(root, leaf, index, n, shorter));
      }
      std::vector<SHA256Hash> longer = path;
      longer.push_back(root);
      EXPECT_FALSE(rfc6962_verify_audit_path(root, leaf, index, n, longer));
    }
  }
}

} // namespace

} // namespace hogd
