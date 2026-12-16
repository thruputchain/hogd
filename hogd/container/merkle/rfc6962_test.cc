#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

#include "hogd/base/log.h"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/container/merkle/rfc6962.h"
#include "hogd/container/merkle/rfc6962_test_util.h"
#include "hogd/crypto/crypto.h"
#include "types.hh"

namespace hogd {

namespace {

SHA256Hash
leaf_hash(std::span<const std::byte> leaf)
{
  SHA256Hasher hasher = Rfc6962::leaf_hasher();
  hasher.update(leaf);
  return hasher.finalize();
}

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
    hashes.push_back(leaf_hash(decode_hex(kLeaves[i])));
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
    hashes.push_back(leaf_hash(std::as_bytes(std::span(&i, 1))));
  }
  return hashes;
}

TEST(Rfc6962, EmptyRoot)
{
  // SHA-256 of the empty string.
  const SHA256Hash expected = Rfc6962TestUtil::hash_from_hex(
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(Rfc6962::root({}, /*num_threads=*/1), expected);
  EXPECT_EQ(Rfc6962::root({}, /*num_threads=*/8), expected);
}

TEST(Rfc6962, LeafHasherPrefixesTheLeaf)
{
  // SHA-256(0x00).
  EXPECT_EQ(leaf_hash({}),
            Rfc6962TestUtil::hash_from_hex("6e340b9cffb37a989ca544e6bb780a2c"
                                           "78901d3fb33738768511a30617afa01d"));
  for (std::string_view leaf : {"00", "0001", "606162636465666768696a6b"}) {
    const std::vector<std::byte> bytes = decode_hex(leaf);
    EXPECT_EQ(leaf_hash(bytes), Rfc6962TestUtil::reference_leaf_hash(bytes))
        << leaf;
  }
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
    EXPECT_EQ(Rfc6962::root(ct_leaf_hashes(n), /*num_threads=*/1),
              Rfc6962TestUtil::hash_from_hex(kRoots[n - 1]))
        << n;
  }
}

TEST(Rfc6962, RootMatchesDefinition)
{
  const std::vector<SHA256Hash> leaves = numbered_leaf_hashes(300);
  for (size_t n = 0; n <= leaves.size(); ++n) {
    const std::span<const SHA256Hash> prefix = std::span(leaves).first(n);
    EXPECT_EQ(Rfc6962::root(prefix, /*num_threads=*/1),
              Rfc6962TestUtil::reference_root(prefix))
        << n;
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
    const SHA256Hash expected = Rfc6962TestUtil::reference_root(prefix);
    for (size_t num_threads : {0, 1, 2, 3, 8, 64}) {
      EXPECT_EQ(Rfc6962::root(prefix, num_threads), expected)
          << n << " leaves, " << num_threads << " threads";
    }
  }
}

} // namespace

} // namespace hogd
