#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <ios>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hogd/base/json.h"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/crypto/mldsa.h"
#include "hogd/crypto/mldsa_portable.h"
#include "hogd/crypto/mldsa_signer.h"
#include "types.hh"

namespace hogd {

namespace {

// NOLINTBEGIN(bugprone-unchecked-optional-access)

using namespace std::string_view_literals;

constexpr std::string_view kMsg = "test message";

TEST(MlDsa65, SignAndVerify)
{
  auto key = MlDsa65SigningKey::generate();
  auto sig = key.sign(kMsg);
  ASSERT_TRUE(sig.has_value());
  EXPECT_TRUE(mldsa65_verify(key.public_key(), *sig, kMsg));
  EXPECT_FALSE(mldsa65_verify(key.public_key(), *sig, "wrong message"sv));
  EXPECT_FALSE(mldsa65_verify(key.public_key(), *sig, {}));

  auto other_key = MlDsa65SigningKey::generate();
  EXPECT_FALSE(mldsa65_verify(other_key.public_key(), *sig, kMsg));
}

TEST(MlDsa65, EmptyMessage)
{
  auto key = MlDsa65SigningKey::generate();
  auto sig = key.sign({});
  ASSERT_TRUE(sig.has_value());
  EXPECT_TRUE(mldsa65_verify(key.public_key(), *sig, {}));
  EXPECT_FALSE(mldsa65_verify(key.public_key(), *sig, "\0"sv));
}

TEST(MlDsa65, ContextIsSigned)
{
  constexpr std::string_view kCtx = "context";
  auto key = MlDsa65SigningKey::generate();
  auto sig = key.sign(kMsg, kCtx);
  ASSERT_TRUE(sig.has_value());
  EXPECT_TRUE(mldsa65_verify(key.public_key(), *sig, kMsg, kCtx));
  EXPECT_FALSE(mldsa65_verify(key.public_key(), *sig, kMsg));
  EXPECT_FALSE(mldsa65_verify(key.public_key(), *sig, kMsg, "other context"sv));

  // The context string is not just prepended to the message.
  std::string ctx_and_msg = std::string(kCtx) + std::string(kMsg);
  EXPECT_FALSE(mldsa65_verify(key.public_key(), *sig, ctx_and_msg));

  auto no_ctx_sig = key.sign(kMsg);
  ASSERT_TRUE(no_ctx_sig.has_value());
  EXPECT_FALSE(mldsa65_verify(key.public_key(), *no_ctx_sig, kMsg, kCtx));
}

TEST(MlDsa65, ContextLengthLimit)
{
  std::string longest(kMlDsaMaxContextBytes, 'c');
  std::string too_long(kMlDsaMaxContextBytes + 1, 'c');
  auto key = MlDsa65SigningKey::generate();

  auto sig = key.sign(kMsg, longest);
  ASSERT_TRUE(sig.has_value());
  EXPECT_TRUE(mldsa65_verify(key.public_key(), *sig, kMsg, longest));

  EXPECT_FALSE(key.sign(kMsg, too_long).has_value());
  EXPECT_FALSE(key.sign_with_rnd(kMsg, too_long, MlDsaRnd{}).has_value());
  EXPECT_FALSE(mldsa65_verify(key.public_key(), *sig, kMsg, too_long));
}

// Hedged signing gives a different signature every time, and they all verify:
// signature bytes do not identify a signed message.
TEST(MlDsa65, HedgedSignaturesDiffer)
{
  auto key = MlDsa65SigningKey::generate();
  auto sig1 = key.sign(kMsg);
  auto sig2 = key.sign(kMsg);
  ASSERT_TRUE(sig1.has_value());
  ASSERT_TRUE(sig2.has_value());
  EXPECT_NE(*sig1, *sig2);
  EXPECT_TRUE(mldsa65_verify(key.public_key(), *sig1, kMsg));
  EXPECT_TRUE(mldsa65_verify(key.public_key(), *sig2, kMsg));
}

TEST(MlDsa65, SigningWithFixedRndRepeats)
{
  auto key = MlDsa65SigningKey::generate();
  MlDsaRnd zero{};
  auto sig1 = key.sign_with_rnd(kMsg, {}, zero);
  auto sig2 = key.sign_with_rnd(kMsg, {}, zero);
  ASSERT_TRUE(sig1.has_value());
  ASSERT_TRUE(sig2.has_value());
  EXPECT_EQ(*sig1, *sig2);
  EXPECT_TRUE(mldsa65_verify(key.public_key(), *sig1, kMsg));

  MlDsaRnd one{};
  one[0] = 1;
  auto sig3 = key.sign_with_rnd(kMsg, {}, one);
  ASSERT_TRUE(sig3.has_value());
  EXPECT_NE(*sig1, *sig3);
  EXPECT_TRUE(mldsa65_verify(key.public_key(), *sig3, kMsg));
}

TEST(MlDsa65, KeysFromSeed)
{
  MlDsaSeed seed{};
  seed.fill(0x2a);
  auto key1 = MlDsa65SigningKey::from_seed(seed);
  auto key2 = MlDsa65SigningKey::from_seed(seed);
  EXPECT_EQ(key1.public_key(), key2.public_key());
  EXPECT_EQ(key1.sign_with_rnd(kMsg, {}, MlDsaRnd{}),
            key2.sign_with_rnd(kMsg, {}, MlDsaRnd{}));

  seed[0] ^= 1;
  auto key3 = MlDsa65SigningKey::from_seed(seed);
  EXPECT_NE(key1.public_key(), key3.public_key());
}

TEST(MlDsa65, MovedKeyStillSigns)
{
  auto key = MlDsa65SigningKey::generate();
  auto pk = key.public_key();
  MlDsa65SigningKey moved(std::move(key));
  EXPECT_EQ(moved.public_key(), pk);
  auto sig = moved.sign(kMsg);
  ASSERT_TRUE(sig.has_value());
  EXPECT_TRUE(mldsa65_verify(pk, *sig, kMsg));
}

// Flipping any bit of a signature, whether in the commitment hash, the
// response z or the hint encoding, makes it invalid.
TEST(MlDsa65, RejectsModifiedSignature)
{
  auto key = MlDsa65SigningKey::generate();
  auto sig = key.sign(kMsg);
  ASSERT_TRUE(sig.has_value());
  for (size_t i = 0; i < sig->size(); i += 97) {
    auto modified = *sig;
    modified[i] ^= uint8_t{1} << (i % 8);
    EXPECT_FALSE(mldsa65_verify(key.public_key(), modified, kMsg))
        << "byte " << i;
  }
  auto modified = *sig;
  modified.back() ^= 0x80;
  EXPECT_FALSE(mldsa65_verify(key.public_key(), modified, kMsg));
}

TEST(MlDsa65, RejectsModifiedPublicKey)
{
  auto key = MlDsa65SigningKey::generate();
  auto sig = key.sign(kMsg);
  ASSERT_TRUE(sig.has_value());
  for (size_t i = 0; i < key.public_key().size(); i += 101) {
    auto modified = key.public_key();
    modified[i] ^= uint8_t{1} << (i % 8);
    EXPECT_FALSE(mldsa65_verify(modified, *sig, kMsg)) << "byte " << i;
  }
}

std::string
read_file(const std::string &path)
{
  std::ifstream in(path, std::ios::binary);
  std::ostringstream contents;
  contents << in.rdbuf();
  return std::move(contents).str();
}

// Copies bytes into an array of exactly N bytes, or returns std::nullopt if
// the length differs, as decoding an XDR fixed-length opaque would.
template<size_t N>
std::optional<std::array<uint8_t, N>>
to_array(std::span<const std::byte> bytes)
{
  if (bytes.size() != N) {
    return std::nullopt;
  }
  std::array<uint8_t, N> out;
  std::memcpy(out.data(), bytes.data(), N);
  return out;
}

std::string_view
string_field(const json::Value &value, std::string_view key)
{
  const json::Value *field = value.find(key);
  if (field == nullptr || !field->as_string()) {
    ADD_FAILURE() << "missing string field " << key;
    return {};
  }
  return *field->as_string();
}

bool
has_flag(const json::Value &test, std::string_view flag)
{
  const json::Value *flags = test.find("flags");
  if (flags == nullptr) {
    return false;
  }
  return std::ranges::any_of(flags->as_array(), [flag](const json::Value &f) {
    return f.as_string() == flag;
  });
}

using VerifyFn = bool (*)(const MlDsa65PublicKey &, const MlDsa65Signature &,
                          x23::BufView, x23::BufView);

// Wycheproof's ML-DSA-65 verification vectors: valid signatures, including
// ones at the edges of the norm and hint bounds, and invalid ones, including
// malformed hint encodings, out-of-bound responses, over-long contexts, and
// keys and signatures of the wrong length. Every vector must verify or fail
// exactly as labeled.
void
check_wycheproof(VerifyFn verify)
{
  std::string path =
      std::string(HOGD_WYCHEPROOF_DIR) + "/mldsa_65_verify_test.json";
  std::string text = read_file(path);
  ASSERT_FALSE(text.empty()) << "cannot read " << path;
  auto doc = json::parse(text);
  ASSERT_TRUE(doc.has_value()) << path << ": " << doc.error().message;
  const json::Value *number_of_tests = doc->find("numberOfTests");
  ASSERT_NE(number_of_tests, nullptr);
  const json::Value *groups = doc->find("testGroups");
  ASSERT_NE(groups, nullptr);

  int64_t count = 0;
  for (const json::Value &group : groups->as_array()) {
    auto public_key = to_array<kMlDsa65PublicKeyBytes>(
        decode_hex(string_field(group, "publicKey")));
    const json::Value *tests = group.find("tests");
    ASSERT_NE(tests, nullptr);
    for (const json::Value &test : tests->as_array()) {
      count++;
      const json::Value *tc_id = test.find("tcId");
      ASSERT_NE(tc_id, nullptr);
      SCOPED_TRACE(testing::Message()
                   << "tcId " << tc_id->as_integer().value_or(-1) << ": "
                   << string_field(test, "comment"));
      std::string_view result = string_field(test, "result");
      ASSERT_TRUE(result == "valid" || result == "invalid") << result;

      auto sig = to_array<kMlDsa65SignatureBytes>(
          decode_hex(string_field(test, "sig")));
      if (!public_key || !sig) {
        // A key or signature of the wrong length has no representation, so
        // it is rejected before it can reach mldsa65_verify.
        EXPECT_TRUE(has_flag(test, "IncorrectPublicKeyLength") ||
                    has_flag(test, "IncorrectSignatureLength"));
        EXPECT_EQ(result, "invalid");
        continue;
      }

      auto msg = decode_hex(string_field(test, "msg"));
      std::vector<std::byte> ctx;
      if (test.find("ctx") != nullptr) {
        ctx = decode_hex(string_field(test, "ctx"));
      }
      EXPECT_EQ(verify(*public_key, *sig, msg, ctx), result == "valid");
    }
  }
  EXPECT_EQ(count, number_of_tests->as_integer().value_or(-1));
}

TEST(MlDsa65, WycheproofVerify)
{
  check_wycheproof(mldsa65_verify);
}

TEST(MlDsa65, WycheproofVerifyPortable)
{
  check_wycheproof(mldsa65_verify_portable);
}

// mldsa65_verify, which uses the AVX2 backends on an x86_64 build for an AVX2
// CPU, and the portable code must agree on every input: valid signatures, and
// signatures, keys, messages and contexts with one bit flipped. Validators on
// builds for different CPUs run different code, and must accept the same
// blocks.
TEST(MlDsa65, PortableAgrees)
{
  constexpr size_t kKeys = 50;
  size_t valid = 0;
  size_t checks = 0;
  for (size_t k = 0; k < kKeys; k++) {
    MlDsaSeed seed{};
    seed[0] = static_cast<uint8_t>(k);
    auto key = MlDsa65SigningKey::from_seed(seed);
    std::vector<uint8_t> msg(k * 37 % 300, static_cast<uint8_t>(k));
    std::vector<uint8_t> ctx(k % 4 == 0 ? 0 : k * 5 % 256,
                             static_cast<uint8_t>(k + 1));
    MlDsaRnd rnd{};
    rnd[0] = static_cast<uint8_t>(k);
    auto sig = key.sign_with_rnd(msg, ctx, rnd);
    ASSERT_TRUE(sig.has_value());
    MlDsa65PublicKey pk = key.public_key();

    auto agree = [&](const MlDsa65PublicKey &p, const MlDsa65Signature &s,
                     std::span<const uint8_t> m, std::span<const uint8_t> c) {
      bool fast = mldsa65_verify(p, s, m, c);
      EXPECT_EQ(fast, mldsa65_verify_portable(p, s, m, c))
          << "key " << k << ", check " << checks;
      checks++;
      return fast;
    };
    valid += agree(pk, *sig, msg, ctx) ? 1 : 0;
    // One bit in each region of the signature (commitment hash, response,
    // hints) and of the key.
    for (size_t i = k % 13; i < sig->size(); i += 211) {
      auto s = *sig;
      s[i] ^= uint8_t{1} << (i % 8);
      agree(pk, s, msg, ctx);
    }
    // The hint encoding is the last omega + k = 61 bytes; the loop above
    // stops short of it.
    for (size_t i = sig->size() - 61 + (k % 7); i < sig->size(); i += 9) {
      auto s = *sig;
      s[i] ^= uint8_t{1} << (k % 8);
      agree(pk, s, msg, ctx);
    }
    for (size_t i = k % 17; i < pk.size(); i += 233) {
      auto p = pk;
      p[i] ^= uint8_t{1} << (i % 8);
      agree(p, *sig, msg, ctx);
    }
    if (!msg.empty()) {
      auto m = msg;
      m[k % m.size()] ^= 1;
      agree(pk, *sig, m, ctx);
    }
    auto c = ctx;
    c.push_back(0);
    agree(pk, *sig, msg, c);
  }
  EXPECT_EQ(valid, kKeys);
  EXPECT_GT(checks, kKeys * 20);
}

// A SHAKE128 instance (FIPS 202), absorbing then squeezing once. Production
// code has no SHAKE outside mldsa-native, whose Keccak is internal to its
// single-file build, so this test carries its own. The CCTV digest below
// checks it along with the signer; SHAKE128 has its own vector further down.
class Shake128 {
public:
  void absorb(std::span<const uint8_t> data)
  {
    for (uint8_t byte : data) {
      xor_byte(offset_++, byte);
      if (offset_ == kRate) {
        keccak_f1600();
        offset_ = 0;
      }
    }
  }

  // squeeze finalizes the instance and returns its first len output bytes.
  std::vector<uint8_t> squeeze(size_t len)
  {
    xor_byte(offset_, 0x1f);
    xor_byte(kRate - 1, 0x80);
    keccak_f1600();
    std::vector<uint8_t> out(len);
    for (size_t i = 0, offset = 0; i < len; i++, offset++) {
      if (offset == kRate) {
        keccak_f1600();
        offset = 0;
      }
      out[i] = static_cast<uint8_t>(state_[offset / 8] >> (8 * (offset % 8)));
    }
    return out;
  }

private:
  static constexpr size_t kRate = 168;

  void xor_byte(size_t offset, uint8_t byte)
  {
    state_[offset / 8] ^= uint64_t{byte} << (8 * (offset % 8));
  }

  void keccak_f1600()
  {
    static constexpr std::array<uint64_t, 24> kRoundConstants = {
        0x0000000000000001, 0x0000000000008082, 0x800000000000808a,
        0x8000000080008000, 0x000000000000808b, 0x0000000080000001,
        0x8000000080008081, 0x8000000000008009, 0x000000000000008a,
        0x0000000000000088, 0x0000000080008009, 0x000000008000000a,
        0x000000008000808b, 0x800000000000008b, 0x8000000000008089,
        0x8000000000008003, 0x8000000000008002, 0x8000000000000080,
        0x000000000000800a, 0x800000008000000a, 0x8000000080008081,
        0x8000000000008080, 0x0000000080000001, 0x8000000080008008};
    // Rotation offsets and lane order for the combined rho and pi steps.
    static constexpr std::array<int, 24> kRho = {1,  3,  6,  10, 15, 21,
                                                 28, 36, 45, 55, 2,  14,
                                                 27, 41, 56, 8,  25, 43,
                                                 62, 18, 39, 61, 20, 44};
    static constexpr std::array<size_t, 24> kPi = {10, 7,  11, 17, 18, 3,
                                                   5,  16, 8,  21, 24, 4,
                                                   15, 23, 19, 13, 12, 2,
                                                   20, 14, 22, 9,  6,  1};
    auto &a = state_;
    for (uint64_t rc : kRoundConstants) {
      std::array<uint64_t, 5> c{};
      for (size_t x = 0; x < 5; x++) {
        c[x] = a[x] ^ a[x + 5] ^ a[x + 10] ^ a[x + 15] ^ a[x + 20];
      }
      for (size_t x = 0; x < 5; x++) {
        const uint64_t d = c[(x + 4) % 5] ^ std::rotl(c[(x + 1) % 5], 1);
        for (size_t y = 0; y < 25; y += 5) {
          a[y + x] ^= d;
        }
      }
      uint64_t lane = a[1];
      for (size_t i = 0; i < 24; i++) {
        const uint64_t next = a[kPi[i]];
        a[kPi[i]] = std::rotl(lane, kRho[i]);
        lane = next;
      }
      for (size_t y = 0; y < 25; y += 5) {
        std::array<uint64_t, 5> row{};
        std::copy_n(a.begin() + y, 5, row.begin());
        for (size_t x = 0; x < 5; x++) {
          a[y + x] = row[x] ^ (~row[(x + 1) % 5] & row[(x + 2) % 5]);
        }
      }
      a[0] ^= rc;
    }
  }

  std::array<uint64_t, 25> state_{};
  size_t offset_ = 0;
};

// SHAKE128 vectors (FIPS 202), to tell a Shake128 bug from a signer bug if
// AccumulatedKnownAnswers fails. The 200-byte message and output each cross
// the 168-byte rate.
TEST(MlDsa65, Shake128KnownAnswers)
{
  const std::vector<uint8_t> empty = Shake128().squeeze(32);
  EXPECT_EQ(encode_hex(std::as_bytes(std::span(empty))),
            "7f9c2ba4e88f827d616045507605853ed73b8093f6efbc88eb1a6eacfa66ef26");
  Shake128 xof;
  xof.absorb(std::vector<uint8_t>(200, 0xa3));
  const std::vector<uint8_t> out = xof.squeeze(200);
  // The first 32 bytes, and the last 32, which follow a second permutation.
  EXPECT_EQ(encode_hex(std::as_bytes(std::span(out).first(32))),
            "131ab8d2b594946b9c81333f9bb6e0ce75c3b93104fa3469d3917457385da037");
  EXPECT_EQ(encode_hex(std::as_bytes(std::span(out).last(32))),
            "09ba9e94f7266122ed7ac24e5e266c42a82fa1bbefb7b8db0066e16a85e0493f");
}

// CCTV's accumulated ML-DSA test
// (https://github.com/C2SP/CCTV/tree/main/ML-DSA/accumulated): derive key
// pairs from seeds read off one SHAKE128 stream, write each public key and its
// deterministic signature of an empty message to another, and compare a
// digest of the second stream with CCTV's for 100 iterations.
TEST(MlDsa65, AccumulatedKnownAnswers)
{
  constexpr size_t kIterations = 100;
  std::vector<uint8_t> seeds = Shake128().squeeze(kIterations * 32);

  Shake128 accumulator;
  for (size_t i = 0; i < kIterations; i++) {
    MlDsaSeed seed;
    std::memcpy(seed.data(), seeds.data() + (i * seed.size()), seed.size());
    auto key = MlDsa65SigningKey::from_seed(seed);
    accumulator.absorb(key.public_key());
    auto sig = key.sign_with_rnd({}, {}, MlDsaRnd{});
    ASSERT_TRUE(sig.has_value());
    accumulator.absorb(*sig);
    EXPECT_TRUE(mldsa65_verify(key.public_key(), *sig, {}));
  }
  std::vector<uint8_t> digest = accumulator.squeeze(32);
  EXPECT_EQ(encode_hex(std::as_bytes(std::span(digest))),
            "8358a1843220194417cadbc2651295cd8fc65125b5a5c1a239a16dc8b57ca199");
}

// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace

} // namespace hogd
