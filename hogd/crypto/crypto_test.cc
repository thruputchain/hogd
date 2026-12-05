#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>

#include <span>
#include <string_view>
#include <vector>

#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/crypto/domain_separators.h"
#include "hogd/crypto/lthash16.h"
#include "hogd/crypto/sha256.h"
#include "hogd/init.h"
#include "types.hh"

namespace hogd {

TEST(DomainSeparators, PubkeyAuthCxs)
{
  // Pin the separator bytes numerically rather than against ordinary `char`
  // literals: the separator is hashed into an auth address, so it must be the
  // charset-independent ASCII/UTF-8 encoding of "PubkeyAccount" (0x50 'P' ...)
  // regardless of the build's `-fexec-charset`. Comparing against 'P' etc.
  // would spuriously pass on a divergent-charset build.
  constexpr std::array<uint8_t, 15> kExpected{
      0x00, 0x0D, 0x50, 0x75, 0x62, 0x6B, 0x65, 0x79,
      0x41, 0x63, 0x63, 0x6F, 0x75, 0x6E, 0x74,
  };
  static_assert(kPubkeyAuthDomainSeparatorCxs == kExpected);
}

TEST(DomainSeparators, ProposalTxsHashCxs)
{
  // chuckd and the coordinator spell these bytes out as literals, so pin them
  // here the same way.
  constexpr std::array<uint8_t, 13> kExpectedProposalTxs{
      0x00, 0x0B, 0x50, 0x72, 0x6F, 0x70, 0x6F,
      0x73, 0x61, 0x6C, 0x54, 0x78, 0x73,
  };
  static_assert(kProposalTxsDomainSeparatorCxs == kExpectedProposalTxs);
  constexpr std::array<uint8_t, 15> kExpectedParallelBatch{
      0x00, 0x0D, 0x50, 0x61, 0x72, 0x61, 0x6C, 0x6C,
      0x65, 0x6C, 0x42, 0x61, 0x74, 0x63, 0x68,
  };
  static_assert(kParallelBatchDomainSeparatorCxs == kExpectedParallelBatch);
}

TEST(SHA256, BasicUsage)
{
  std::vector<uint8_t> a = {0, 1, 2, 3};
  std::vector<uint8_t> a_same = {0, 1, 2, 3};
  std::vector<uint8_t> b = {3, 2, 1, 0};

  EXPECT_EQ(sha256(a), sha256(a_same));
  EXPECT_NE(sha256(a), sha256(b));
}

TEST(SHA256, IncrementalMatchesOneShot)
{
  std::string_view msg = "incremental sha256 coverage";
  auto msg_bytes = std::as_bytes(std::span(msg));

  SHA256Hasher empty_hasher;
  EXPECT_EQ(empty_hasher.finalize(), sha256(std::span<const std::byte>{}));

  SHA256Hasher single_chunk_hasher;
  single_chunk_hasher.update(msg_bytes);
  EXPECT_EQ(single_chunk_hasher.finalize(), sha256(msg_bytes));

  SHA256Hasher multi_chunk_hasher;
  multi_chunk_hasher.update(msg_bytes.subspan(0, 5));
  multi_chunk_hasher.update(msg_bytes.subspan(5, 7));
  multi_chunk_hasher.update(msg_bytes.subspan(12));
  EXPECT_EQ(multi_chunk_hasher.finalize(), sha256(msg_bytes));
}

TEST(SHA256, IncrementalConcatEquivalence)
{
  std::vector<uint8_t> a = {0x10, 0x20, 0x30};
  std::vector<uint8_t> b = {0x40, 0x50, 0x60, 0x70};
  std::vector<uint8_t> ab = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70};

  auto a_bytes = std::as_bytes(std::span(a));
  auto b_bytes = std::as_bytes(std::span(b));
  auto ab_bytes = std::as_bytes(std::span(ab));

  SHA256Hasher incremental;
  incremental.update(a_bytes);
  incremental.update(b_bytes);
  EXPECT_EQ(incremental.finalize(), sha256(ab_bytes));

  SHA256Hasher with_leading_empty;
  with_leading_empty.update(std::span<const std::byte>{});
  with_leading_empty.update(ab_bytes);
  EXPECT_EQ(with_leading_empty.finalize(), sha256(ab_bytes));

  SHA256Hasher with_trailing_empty;
  with_trailing_empty.update(ab_bytes);
  with_trailing_empty.update(std::span<const std::byte>{});
  EXPECT_EQ(with_trailing_empty.finalize(), sha256(ab_bytes));

  SHA256Hasher with_middle_empty;
  with_middle_empty.update(a_bytes);
  with_middle_empty.update(std::span<const std::byte>{});
  with_middle_empty.update(b_bytes);
  EXPECT_EQ(with_middle_empty.finalize(), sha256(ab_bytes));
}

namespace {

std::string
digest_hex(const SHA256Hash &digest)
{
  return encode_hex(std::as_bytes(std::span(digest)));
}

std::string
sha256_hex(std::string_view msg)
{
  return digest_hex(sha256(std::as_bytes(std::span(msg))));
}

// test_message returns n bytes of a fixed, non-repeating-looking pattern.
std::vector<uint8_t>
test_message(size_t n)
{
  std::vector<uint8_t> msg(n);
  for (size_t i = 0; i < n; i++) {
    msg[i] = static_cast<uint8_t>((i * 131) + 7);
  }
  return msg;
}

} // namespace

// FIPS 180-4 example vectors (NIST CSRC "SHA256.pdf", "SHA256 2-block") and
// the million-'a' message.
TEST(SHA256, KnownAnswers)
{
  EXPECT_EQ(sha256_hex(""),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(sha256_hex("abc"),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_EQ(sha256_hex(
                "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  EXPECT_EQ(sha256_hex("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklm"
                       "nhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrs"
                       "tu"),
            "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
  EXPECT_EQ(sha256_hex(std::string(1'000'000, 'a')),
            "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

// Every length from 0 to 300 bytes, which covers each padding case (the
// length field fitting in the last block or spilling into another) several
// blocks over. The expected value is the SHA-256 of the 301 digests
// concatenated, from Python's hashlib.
TEST(SHA256, EveryLengthUpTo300)
{
  SHA256Hasher outer;
  for (size_t n = 0; n <= 300; n++) {
    outer.update(sha256(test_message(n)));
  }
  EXPECT_EQ(digest_hex(outer.finalize()),
            "7722024365d27836079cbf29de35d060b9383d7c713083199661392f983216d4");
}

// Splitting the input at any point, or into byte-sized pieces, gives the
// one-shot digest.
TEST(SHA256, EverySplitMatchesOneShot)
{
  for (size_t n : {0, 1, 55, 56, 63, 64, 65, 119, 120, 128, 200}) {
    const std::vector<uint8_t> msg = test_message(n);
    const std::span<const std::byte> bytes = std::as_bytes(std::span(msg));
    const SHA256Hash expected = sha256(bytes);
    for (size_t split = 0; split <= n; split++) {
      SHA256Hasher hasher;
      hasher.update(bytes.first(split));
      hasher.update(bytes.subspan(split));
      EXPECT_EQ(hasher.finalize(), expected) << n << " split at " << split;
    }
    SHA256Hasher bytewise;
    for (size_t i = 0; i < n; i++) {
      bytewise.update(bytes.subspan(i, 1));
    }
    EXPECT_EQ(bytewise.finalize(), expected) << n;
  }
}

// Copying a hasher forks it: the copy and the original continue
// independently. The SHA-256 syscall's copy and signed_transaction_hash.h
// rely on this.
TEST(SHA256, CopyForks)
{
  const std::vector<uint8_t> msg = test_message(150);
  const std::span<const std::byte> bytes = std::as_bytes(std::span(msg));
  SHA256Hasher original;
  original.update(bytes.first(70));
  SHA256Hasher copy = original;
  copy.update(bytes.subspan(70));
  EXPECT_EQ(copy.finalize(), sha256(bytes));
  EXPECT_EQ(original.finalize(), sha256(bytes.first(70)));
}

// Sha256, the dependency-free class under SHA256Hasher, gives the same
// digests.
TEST(SHA256, StandaloneMatchesHasher)
{
  for (size_t n : {0, 3, 64, 1000}) {
    const std::vector<uint8_t> msg = test_message(n);
    Sha256 standalone;
    standalone.update(std::span<const uint8_t>(msg));
    const Sha256::Digest digest = standalone.finalize();
    const SHA256Hash expected = sha256(msg);
    EXPECT_TRUE(std::ranges::equal(digest, expected)) << n;
  }
}

// read_random fills buffers larger than getentropy's 256-byte limit.
TEST(ReadRandom, FillsLargeBuffers)
{
  std::vector<std::byte> buf(1000, std::byte{0});
  read_random(buf);
  // Each 256-byte chunk being all zeros has probability 2^-2048.
  for (size_t start = 0; start < buf.size(); start += 256) {
    const auto chunk = std::span(buf).subspan(start).first(
        std::min<size_t>(256, buf.size() - start));
    EXPECT_TRUE(std::ranges::any_of(chunk, [](std::byte b) {
      return b != std::byte{0};
    })) << start;
  }
}

TEST(Blake3, BasicUsage)
{
  std::vector<uint8_t> a = {0, 1, 2, 3};
  std::vector<uint8_t> a_same = {0, 1, 2, 3};
  std::vector<uint8_t> b = {3, 2, 1, 0};

  EXPECT_EQ(blake3(a), blake3(a_same));
  EXPECT_NE(blake3(a), blake3(b));
}

TEST(CRC32C, BasicUsage)
{
  std::vector<uint8_t> a = {0, 1, 2, 3};
  std::vector<uint8_t> a_same = {0, 1, 2, 3};
  std::vector<uint8_t> b = {3, 2, 1, 0};

  // direct calculation
  EXPECT_EQ(crc32c(a), crc32c(a_same));
  EXPECT_NE(crc32c(a), crc32c(b));

  // appended calculation
  uint32_t crc = crc32c(a);
  crc = crc32c_append(crc, b);
  a.insert(a.end(), b.begin(), b.end());
  EXPECT_EQ(crc, crc32c(a));
}

TEST(Siphash24, BasicUsage)
{
  std::vector<uint8_t> a = {0, 1, 2, 3};
  std::vector<uint8_t> a_same = {0, 1, 2, 3};
  std::vector<uint8_t> b = {3, 2, 1, 0};

  // the same key should produce different outputs for different inputs.
  SipHash24 hasher;
  EXPECT_EQ(hasher(a), hasher(a_same));
  EXPECT_NE(hasher(a), hasher(b));

  // different keys should produce different outputs for the same input.
  SipHash24 hasher2;
  EXPECT_NE(hasher.get_key(), hasher2.get_key());
  EXPECT_NE(hasher(a), hasher2(a));
  EXPECT_NE(hasher(b), hasher2(b));
}

TEST(Ed25519, BasicUsage)
{
  auto [pk, sk] = ed25519_keygen();
  EXPECT_EQ(pk.size(), 32);
  EXPECT_EQ(sk.size(), 64);

  std::string_view msg = "test message";
  std::string_view msg_wrong = "wrong message";
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  auto sig = ed25519_sign(sk, std::as_bytes(std::span(msg))).value();
  // NOLINTEND(bugprone-unchecked-optional-access)
  EXPECT_EQ(ed25519_verify(pk, sig, msg), true);
  EXPECT_EQ(ed25519_verify(pk, sig, msg_wrong), false);
}

// Catch an FFI UAF bug.
TEST(Ed25519, FFIBug)
{
  auto [pk, sk] = ed25519_keygen();
  uint64_t v = 0;
  auto msg = sha256(v);
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  auto sig = ed25519_sign(sk, msg).value();
  // NOLINTEND(bugprone-unchecked-optional-access)
  EXPECT_TRUE(ed25519_verify(pk, sig, msg));
}

TEST(Ed25519, BatchUsage)
{
  auto [pk1, sk1] = ed25519_keygen();
  auto [pk2, sk2] = ed25519_keygen();
  auto [pk3, sk3] = ed25519_keygen();

  std::string_view msg1 = "test message";
  std::string_view msg2 = "another message";
  std::string_view msg3 = "yet another message";

  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  auto sig1 = ed25519_sign(sk1, msg1).value();
  auto sig2 = ed25519_sign(sk2, msg2).value();
  auto sig3 = ed25519_sign(sk3, msg3).value();
  // NOLINTEND(bugprone-unchecked-optional-access)

  std::array<std::span<const std::byte>, 3> msgs{std::as_bytes(std::span(msg1)),
                                                 std::as_bytes(std::span(msg2)),
                                                 std::as_bytes(
                                                     std::span(msg3))};
  EXPECT_EQ(ed25519_verify_batch(std::array{pk1, pk2, pk3},
                                 std::array{sig1, sig2, sig3},
                                 std::span<const std::span<const std::byte>>(
                                     msgs)),
            true);
}

TEST(Ed25519, BatchUsageEmpty)
{
  // An empty batch trivially verifies and must not pass null scratch pointers
  // to the FFI (vector::data() may be null when empty on libstdc++).
  EXPECT_EQ(ed25519_verify_batch(std::span<const Ed25519PublicKey>{},
                                 std::span<const Ed25519Signature>{},
                                 std::span<const std::span<const std::byte>>{}),
            true);
}

TEST(Ed25519, RandomKeygen)
{
  auto [pk, sk] = ed25519_keygen();
  auto [pk2, sk2] = ed25519_keygen();
  EXPECT_NE(pk, pk2);
  EXPECT_NE(sk, sk2);
}

TEST(Ed25519, SignReturnsNulloptForMismatchedKeypair)
{
  auto [pk, sk] = ed25519_keygen();
  std::string_view msg = "message signed with mismatched keypair";
  auto msg_bytes = std::as_bytes(std::span(msg));

  auto valid_sig = ed25519_sign(sk, msg_bytes);
  ASSERT_TRUE(valid_sig.has_value());
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  ASSERT_TRUE(ed25519_verify(pk, valid_sig.value(), msg));
  // NOLINTEND(bugprone-unchecked-optional-access)

  auto corrupted_sk = sk;
  corrupted_sk[0] ^= 0x01;

  auto invalid_sig = ed25519_sign(corrupted_sk, msg_bytes);
  EXPECT_FALSE(invalid_sig.has_value());
}

TEST(LtHash16, EmptyState)
{
  LtHash16 h;
  LtHash16::State expected{};
  EXPECT_EQ(h.state(), expected);
}

TEST(LtHash16, AddElement)
{
  std::vector<uint8_t> elem = {1, 2, 3, 4};
  LtHash16 h;
  h.add(elem);
  LtHash16::State zero{};
  EXPECT_NE(h.state(), zero);
}

TEST(LtHash16, Deterministic)
{
  std::vector<uint8_t> elem = {1, 2, 3, 4};
  LtHash16 h1, h2;
  h1.add(elem);
  h2.add(elem);
  EXPECT_EQ(h1, h2);
}

TEST(LtHash16, Commutativity)
{
  std::vector<uint8_t> a = {1, 2, 3};
  std::vector<uint8_t> b = {4, 5, 6};

  LtHash16 h1;
  h1.add(a);
  h1.add(b);

  LtHash16 h2;
  h2.add(b);
  h2.add(a);

  EXPECT_EQ(h1, h2);
}

TEST(LtHash16, AddRemoveIdentity)
{
  std::vector<uint8_t> elem = {10, 20, 30};
  LtHash16 h;
  LtHash16 original = h;

  h.add(elem);
  EXPECT_NE(h, original);
  h.remove(elem);
  EXPECT_EQ(h, original);
}

TEST(LtHash16, PiecewiseKeyLengthFramingIsInjective)
{
  // key || type || value is framed with the key length, so two elements whose
  // unframed concatenation is byte-identical but whose key/value boundary
  // differs hash differently. Without the frame a data-directory attacker could
  // shift an on-disk key/value boundary and preserve the consensus hash
  // (#3912).
  std::vector<uint8_t> key_a = {0x01};
  std::vector<uint8_t> value_a = {0x03, 0x04};
  std::vector<uint8_t> key_b = {0x01, 0x02};
  std::vector<uint8_t> value_b = {0x04};

  LtHash16 a;
  a.add(key_a, 0x02, value_a); // element bytes: 01 | 02 | 03 04
  LtHash16 b;
  b.add(key_b, 0x03, value_b); // same 01 02 03 04, boundary shifted by one
  EXPECT_NE(a, b);
}

TEST(LtHash16, HomomorphicProperty)
{
  std::vector<uint8_t> a = {1, 2, 3};
  std::vector<uint8_t> b = {4, 5, 6};

  LtHash16 hab;
  hab.add(a);
  hab.add(b);

  LtHash16 ha;
  ha.add(a);
  LtHash16 hb;
  hb.add(b);

  EXPECT_EQ(ha + hb, hab);
}

TEST(LtHash16, OperatorMinusInverse)
{
  std::vector<uint8_t> a = {1, 2, 3};
  std::vector<uint8_t> b = {4, 5, 6};

  LtHash16 ha;
  ha.add(a);
  LtHash16 hb;
  hb.add(b);

  LtHash16 combined = ha + hb;
  EXPECT_EQ(combined - hb, ha);
  EXPECT_EQ(combined - ha, hb);
}

TEST(LtHash16, Reset)
{
  std::vector<uint8_t> elem = {1, 2, 3};
  LtHash16 h;
  h.add(elem);
  h.reset();
  EXPECT_EQ(h, LtHash16{});
}

TEST(LtHash16, DifferentInputsDifferentStates)
{
  std::vector<uint8_t> a = {1, 2, 3};
  std::vector<uint8_t> b = {3, 2, 1};

  LtHash16 ha, hb;
  ha.add(a);
  hb.add(b);
  EXPECT_NE(ha, hb);
}

TEST(LtHash16, MultisetProperty)
{
  std::vector<uint8_t> elem = {42};

  LtHash16 once;
  once.add(elem);

  LtHash16 twice;
  twice.add(elem);
  twice.add(elem);

  EXPECT_NE(once, twice);

  twice.remove(elem);
  EXPECT_EQ(once, twice);
}

namespace {
// Serialize v as a fixed-width little-endian uint64, matching the key-length
// frame apply_pieces prepends to each element.
std::vector<uint8_t>
le_u64(uint64_t v)
{
  std::vector<uint8_t> out(sizeof(v));
  for (size_t i = 0; i < out.size(); ++i)
    out[i] = static_cast<uint8_t>(v >> (8 * i));
  return out;
}
} // namespace

// Defense-in-depth: both consensus paths (incremental ChangeSet and full
// rehash) hash state elements through the piecewise overload, so they agree by
// construction. This test pins that streaming encoding -- key_len || key ||
// type || value, with key_len a fixed-width little-endian uint64 (see
// apply_pieces) -- to the raw contiguous add(BufView) primitive, so the format
// cannot silently drift between them.
TEST(LtHash16, PiecewiseEqualsContiguous)
{
  std::vector<uint8_t> key = {1, 2, 3, 4};
  uint8_t type = 0x7;
  std::vector<uint8_t> value = {5, 6, 7, 8, 9};

  std::vector<uint8_t> contiguous = le_u64(key.size());
  contiguous.insert(contiguous.end(), key.begin(), key.end());
  contiguous.push_back(type);
  contiguous.insert(contiguous.end(), value.begin(), value.end());

  LtHash16 piecewise;
  piecewise.add(key, type, value);

  LtHash16 whole;
  whole.add(contiguous);

  EXPECT_EQ(piecewise, whole);

  // remove() must mirror add() the same way.
  piecewise.remove(key, type, value);
  EXPECT_EQ(piecewise, LtHash16{});
}

// Empty key and empty value must still emit the framed key length and the type
// byte, so the piecewise and contiguous encodings stay aligned at the
// boundaries.
TEST(LtHash16, PiecewiseEqualsContiguousEmptyPieces)
{
  std::vector<uint8_t> empty;
  uint8_t type = 0x0;

  std::vector<uint8_t> contiguous = le_u64(0);
  contiguous.push_back(type);

  LtHash16 piecewise;
  piecewise.add(empty, type, empty);

  LtHash16 whole;
  whole.add(contiguous);

  EXPECT_EQ(piecewise, whole);
}

} // namespace hogd

int
main(int argc, char *argv[])
{
  auto ret = hogd::hogd_init(argc, argv, false);
  if (ret != 0)
    return ret;
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
