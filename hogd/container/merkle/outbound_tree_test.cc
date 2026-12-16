#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstring>
#include <latch>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include "hogd/base/log.h"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/container/merkle/outbound_tree.h"
#include "hogd/container/merkle/rfc6962.h"
#include "hogd/crypto/crypto.h"
#include "hogd/crypto/domain_separators.h"
#include "outbound_queue.hh"
#include "types.hh"
#include "x23/serialize_cxs.h"

namespace hogd {

namespace {

constexpr size_t kNumThreads = 8;

SHA256Hash
hash_from_hex(std::string_view hex)
{
  const std::vector<std::byte> bytes = decode_hex(hex);
  SHA256Hash hash;
  CHECK_EQ(bytes.size(), hash.size());
  std::memcpy(hash.data(), bytes.data(), hash.size());
  return hash;
}

// A message whose sender and id are each one byte repeated.
OutboundMessage
filled_message(uint8_t sender, uint8_t message_id)
{
  OutboundMessage message;
  message.sender.fill(sender);
  message.message_id.fill(message_id);
  return message;
}

OutboundMessage
random_message(std::mt19937_64 &rng)
{
  OutboundMessage message;
  for (uint8_t &b : message.sender) {
    b = static_cast<uint8_t>(rng());
  }
  for (uint8_t &b : message.message_id) {
    b = static_cast<uint8_t>(rng());
  }
  return message;
}

std::vector<OutboundMessage>
random_messages(size_t n, uint64_t seed)
{
  std::mt19937_64 rng(seed);
  std::vector<OutboundMessage> messages;
  messages.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    messages.push_back(random_message(rng));
  }
  return messages;
}

// The 64 bytes of a message with only bit pos set, counted from the most
// significant bit of the first byte.
OutboundMessage
one_bit_message(size_t pos)
{
  OutboundMessage message{};
  const auto mask = static_cast<uint8_t>(0x80U >> (pos % 8));
  if (pos < 256) {
    message.sender[pos / 8] = mask;
  }
  else {
    message.message_id[(pos - 256) / 8] = mask;
  }
  return message;
}

// cxs(DomainSeparator("OutboundMessage")): the ext, 0, in one byte, then the
// name's length, 15, in one byte, then the name.
constexpr std::string_view kDomainSeparatorHex =
    "000f4f7574626f756e644d657373616765";

// OutboundHash as protocol/outbound_queue.x specifies it, computed without
// OutboundTree: from the serializer's encoding of each message and the
// definition of the RFC's tree.
SHA256Hash
reference_leaf_hash(const OutboundMessage &message)
{
  std::vector<std::byte> leaf = decode_hex(kDomainSeparatorHex);
  const auto cxs = x23::serialize_cxs(message);
  CHECK(cxs.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  for (uint8_t b : *cxs) {
    leaf.push_back(static_cast<std::byte>(b));
  }
  return rfc6962_leaf_hash(leaf);
}

// MTH of RFC 6962, section 2.1, over leaf hashes. The RFC's definition is
// recursive, and this is that definition.
// NOLINTBEGIN(misc-no-recursion)
SHA256Hash
reference_tree_hash(std::span<const SHA256Hash> leaf_hashes)
{
  const size_t n = leaf_hashes.size();
  if (n == 0) {
    return sha256(x23::BufView());
  }
  if (n == 1) {
    return leaf_hashes[0];
  }
  const size_t k = std::bit_floor(n - 1);
  return rfc6962_node_hash(reference_tree_hash(leaf_hashes.first(k)),
                           reference_tree_hash(leaf_hashes.subspan(k)));
}
// NOLINTEND(misc-no-recursion)

SHA256Hash
reference_root(const std::set<OutboundMessage> &messages)
{
  std::vector<SHA256Hash> leaf_hashes;
  leaf_hashes.reserve(messages.size());
  for (const OutboundMessage &message : messages) {
    leaf_hashes.push_back(reference_leaf_hash(message));
  }
  return reference_tree_hash(leaf_hashes);
}

// Checks everything the tree reports against the set of messages it should
// hold.
void
expect_tree_holds(const OutboundTree &tree,
                  const std::set<OutboundMessage> &expected)
{
  EXPECT_EQ(tree.size(), expected.size());
  EXPECT_EQ(tree.empty(), expected.empty());

  const std::vector<OutboundMessage> sorted(expected.begin(), expected.end());
  EXPECT_EQ(tree.messages(), sorted);

  std::vector<SHA256Hash> expected_hashes;
  expected_hashes.reserve(sorted.size());
  for (const OutboundMessage &message : sorted) {
    expected_hashes.push_back(reference_leaf_hash(message));
  }
  EXPECT_EQ(tree.leaf_hashes(), expected_hashes);

  size_t visited = 0;
  tree.for_each(
      [&](const OutboundMessage &message, const SHA256Hash &leaf_hash) {
        ASSERT_LT(visited, sorted.size());
        EXPECT_EQ(message, sorted[visited]);
        EXPECT_EQ(leaf_hash, expected_hashes[visited]);
        ++visited;
      });
  EXPECT_EQ(visited, sorted.size());

  const SHA256Hash root = reference_tree_hash(expected_hashes);
  EXPECT_EQ(tree.root_hash(/*num_threads=*/1), root);
  EXPECT_EQ(tree.root_hash(kNumThreads), root);
}

// Runs func(thread_index) on num_threads threads that all start together.
template<typename F>
void
run_threads(size_t num_threads, F func)
{
  std::latch start(1);
  std::vector<std::jthread> threads;
  threads.reserve(num_threads);
  for (size_t t = 0; t < num_threads; ++t) {
    threads.emplace_back([&start, &func, t] {
      start.wait();
      func(t);
    });
  }
  start.count_down();
}

TEST(OutboundTree, DomainSeparator)
{
  EXPECT_EQ(encode_hex(
                std::as_bytes(std::span(kOutboundMessageDomainSeparatorCxs))),
            kDomainSeparatorHex);
}

TEST(OutboundTree, Empty)
{
  OutboundTree tree;
  EXPECT_TRUE(tree.empty());
  EXPECT_EQ(tree.size(), 0UL);
  EXPECT_TRUE(tree.messages().empty());
  EXPECT_TRUE(tree.leaf_hashes().empty());
  EXPECT_FALSE(tree.contains(filled_message(1, 2)));
  EXPECT_EQ(tree.prove(filled_message(1, 2)), std::nullopt);

  // SHA-256 of the empty string.
  const SHA256Hash expected = hash_from_hex(
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(tree.root_hash(), expected);
  EXPECT_EQ(tree.root_hash(/*num_threads=*/1), expected);
}

// gtest's ASSERT_TRUE(x.has_value()) is not a check that clang-tidy sees.
// NOLINTBEGIN(bugprone-unchecked-optional-access)

// The expected values in the three tests below come from a transcription of
// the protocol's definition into Python (hashlib and the RFC's recursion),
// not from this code.

TEST(OutboundTree, OneMessage)
{
  const OutboundMessage message = filled_message(0x01, 0xa0);
  const SHA256Hash expected = hash_from_hex(
      "60af80df7a0668bad1951dd857c98de678cd0fc1bbeaefa1cb3e86026af02f30");
  EXPECT_EQ(OutboundTree::leaf_hash(message), expected);
  EXPECT_EQ(reference_leaf_hash(message), expected);

  OutboundTree tree;
  EXPECT_TRUE(tree.insert(message));
  EXPECT_FALSE(tree.empty());
  EXPECT_EQ(tree.size(), 1UL);
  EXPECT_TRUE(tree.contains(message));
  EXPECT_FALSE(tree.contains(filled_message(0x01, 0xa1)));
  // The root of a tree of one leaf is that leaf's hash.
  EXPECT_EQ(tree.root_hash(), expected);

  const std::optional<OutboundTree::Proof> proof = tree.prove(message);
  ASSERT_TRUE(proof.has_value());
  EXPECT_EQ(*proof, (OutboundTree::Proof{.leaf_index = 0,
                                         .tree_size = 1,
                                         .audit_path = {}}));
  EXPECT_TRUE(OutboundTree::verify(expected, message, *proof));
}

TEST(OutboundTree, FiveMessages)
{
  OutboundTree tree;
  // Not in ascending order, and two senders with several messages each.
  EXPECT_TRUE(tree.insert(filled_message(0x02, 0xa1)));
  EXPECT_TRUE(tree.insert(filled_message(0x01, 0xa3)));
  EXPECT_TRUE(tree.insert(filled_message(0x01, 0xa0)));
  EXPECT_TRUE(tree.insert(filled_message(0x03, 0xa0)));
  EXPECT_TRUE(tree.insert(filled_message(0x02, 0xa0)));

  const SHA256Hash root = hash_from_hex(
      "193a63f5825532e17305e3fa4572dda0f3ced9b8ef795ebe54c1017c07ad1d50");
  EXPECT_EQ(tree.root_hash(), root);

  // Ascending by sender, then by message id.
  const std::vector<OutboundMessage> expected = {filled_message(0x01, 0xa0),
                                                 filled_message(0x01, 0xa3),
                                                 filled_message(0x02, 0xa0),
                                                 filled_message(0x02, 0xa1),
                                                 filled_message(0x03, 0xa0)};
  EXPECT_EQ(tree.messages(), expected);

  const OutboundMessage message = filled_message(0x02, 0xa0);
  const std::optional<OutboundTree::Proof> proof = tree.prove(message);
  ASSERT_TRUE(proof.has_value());
  EXPECT_EQ(proof->leaf_index, 2UL);
  EXPECT_EQ(proof->tree_size, 5UL);
  const std::vector<SHA256Hash> path = {
      hash_from_hex(
          "cc468b44d9f4f0267f9c5e2d48f6fb9023f1ffb023a57e4174d3af0784afdbac"),
      hash_from_hex(
          "62b1f47cf54837f6d32a8015feff8a6e428047f14a428db4a398241677923b83"),
      hash_from_hex(
          "408956318a8b1aa8a1113390b9c742e74a064b9e22cc6c38b129cc04bc7624d2"),
  };
  EXPECT_EQ(proof->audit_path, path);
  EXPECT_TRUE(OutboundTree::verify(root, message, *proof));
}

TEST(OutboundTree, ThousandMessages)
{
  // Message i is from sender SHA-256("s" || be32(i % 37)) with id
  // SHA-256("m" || be32(i)).
  const auto digest = [](char tag, uint32_t i) {
    const std::array<uint8_t, 5> preimage = {static_cast<uint8_t>(tag),
                                             static_cast<uint8_t>(i >> 24),
                                             static_cast<uint8_t>(i >> 16),
                                             static_cast<uint8_t>(i >> 8),
                                             static_cast<uint8_t>(i)};
    return sha256(x23::BufView(preimage));
  };
  OutboundTree tree;
  std::set<OutboundMessage> expected;
  for (uint32_t i = 0; i < 1000; ++i) {
    const OutboundMessage message{.sender = digest('s', i % 37),
                                  .message_id = digest('m', i)};
    EXPECT_TRUE(tree.insert(message));
    expected.insert(message);
  }
  EXPECT_EQ(tree.root_hash(),
            hash_from_hex("5b88301c97f7e612826586dbb9198a94"
                          "fd98b2d7a720ef3d62adc00025b42047"));
  expect_tree_holds(tree, expected);
}

TEST(OutboundTree, LeafOrderIsTheOrderOfTheEncoding)
{
  // The tree orders a message by the bytes of sender, then of message_id.
  // Those are the 64 bytes the leaf hashes, and their order is
  // OutboundMessage's own.
  std::mt19937_64 rng(7);
  for (size_t i = 0; i < 100; ++i) {
    const OutboundMessage a = random_message(rng);
    OutboundMessage b = a;
    // Differ in one byte only, anywhere in the message.
    const size_t pos = rng() % 64;
    uint8_t &byte = pos < 32 ? b.sender[pos] : b.message_id[pos - 32];
    byte ^= static_cast<uint8_t>(1 + (rng() % 255));

    const auto cxs_a = x23::serialize_cxs(a);
    const auto cxs_b = x23::serialize_cxs(b);
    ASSERT_TRUE(cxs_a.has_value());
    ASSERT_TRUE(cxs_b.has_value());
    ASSERT_EQ(cxs_a->size(), 64UL);
    const bool a_first = std::ranges::lexicographical_compare(*cxs_a, *cxs_b);
    EXPECT_EQ(a_first, a < b);

    OutboundTree tree;
    EXPECT_TRUE(tree.insert(a));
    EXPECT_TRUE(tree.insert(b));
    const std::vector<OutboundMessage> expected =
        a_first ? std::vector{a, b} : std::vector{b, a};
    EXPECT_EQ(tree.messages(), expected);
  }
}

TEST(OutboundTree, RepeatedMessageHasOneLeaf)
{
  OutboundTree tree;
  std::set<OutboundMessage> expected;
  for (const OutboundMessage &message : random_messages(200, /*seed=*/1)) {
    EXPECT_TRUE(tree.insert(message));
    expected.insert(message);
  }
  const SHA256Hash root = tree.root_hash();

  for (const OutboundMessage &message : expected) {
    EXPECT_FALSE(tree.insert(message));
  }
  EXPECT_EQ(tree.root_hash(), root);
  expect_tree_holds(tree, expected);

  // The same id from another sender, and another id from the same sender,
  // are other messages.
  const OutboundMessage &first = *expected.begin();
  OutboundMessage other_sender = first;
  other_sender.sender[31] ^= 0x01;
  OutboundMessage other_id = first;
  other_id.message_id[31] ^= 0x01;
  EXPECT_TRUE(tree.insert(other_sender));
  EXPECT_TRUE(tree.insert(other_id));
  expected.insert(other_sender);
  expected.insert(other_id);
  EXPECT_NE(tree.root_hash(), root);
  expect_tree_holds(tree, expected);
}

TEST(OutboundTree, RootDoesNotDependOnInsertOrder)
{
  std::vector<OutboundMessage> messages = random_messages(500, /*seed=*/2);
  // Several messages per sender.
  for (size_t i = 0; i < messages.size(); ++i) {
    messages[i].sender = messages[i % 20].sender;
  }
  const std::set<OutboundMessage> expected(messages.begin(), messages.end());
  const SHA256Hash root = reference_root(expected);

  std::mt19937_64 rng(3);
  for (size_t round = 0; round < 10; ++round) {
    std::ranges::shuffle(messages, rng);
    OutboundTree tree;
    for (const OutboundMessage &message : messages) {
      tree.insert(message);
    }
    EXPECT_EQ(tree.root_hash(), root);
  }

  std::ranges::sort(messages);
  OutboundTree ascending;
  for (const OutboundMessage &message : messages) {
    ascending.insert(message);
  }
  expect_tree_holds(ascending, expected);

  std::ranges::reverse(messages);
  OutboundTree descending;
  for (const OutboundMessage &message : messages) {
    descending.insert(message);
  }
  expect_tree_holds(descending, expected);
}

TEST(OutboundTree, RandomInsertsMatchASet)
{
  std::mt19937_64 rng(4);
  // Drawn from a small pool, so that most inserts repeat a message.
  const std::vector<OutboundMessage> pool = random_messages(300, /*seed=*/5);
  OutboundTree tree;
  std::set<OutboundMessage> expected;
  for (size_t i = 0; i < 5000; ++i) {
    const OutboundMessage &message = pool[rng() % pool.size()];
    EXPECT_EQ(tree.contains(message), expected.contains(message));
    EXPECT_EQ(tree.insert(message), expected.insert(message).second);
    EXPECT_TRUE(tree.contains(message));
    EXPECT_EQ(tree.size(), expected.size());
  }
  expect_tree_holds(tree, expected);
}

// The longest path the tree can have: the message of all zero bits and the
// 512 messages with one bit set. Each of those shares a different number of
// leading bits with the zero message, so every inner node is on one path.
TEST(OutboundTree, LongestPath)
{
  std::vector<OutboundMessage> messages;
  messages.push_back(OutboundMessage{});
  for (size_t pos = 0; pos < 512; ++pos) {
    messages.push_back(one_bit_message(pos));
  }
  const std::set<OutboundMessage> expected(messages.begin(), messages.end());
  ASSERT_EQ(expected.size(), 513UL);

  // The path grows from the bottom, from the top, and from the middle.
  std::mt19937_64 rng(6);
  for (size_t round = 0; round < 4; ++round) {
    if (round == 1) {
      std::ranges::reverse(messages);
    }
    else if (round > 1) {
      std::ranges::shuffle(messages, rng);
    }
    OutboundTree tree;
    for (const OutboundMessage &message : messages) {
      EXPECT_TRUE(tree.insert(message));
    }
    for (const OutboundMessage &message : messages) {
      EXPECT_TRUE(tree.contains(message));
      EXPECT_FALSE(tree.insert(message));
    }
    expect_tree_holds(tree, expected);
  }
}

TEST(OutboundTree, MessagesThatDifferInOneBit)
{
  std::mt19937_64 rng(8);
  const OutboundMessage base = random_message(rng);
  OutboundTree tree;
  std::set<OutboundMessage> expected;
  EXPECT_TRUE(tree.insert(base));
  expected.insert(base);
  for (size_t pos = 0; pos < 512; ++pos) {
    OutboundMessage message = base;
    const OutboundMessage flip = one_bit_message(pos);
    for (size_t i = 0; i < 32; ++i) {
      message.sender[i] ^= flip.sender[i];
      message.message_id[i] ^= flip.message_id[i];
    }
    EXPECT_FALSE(tree.contains(message));
    EXPECT_TRUE(tree.insert(message));
    expected.insert(message);
  }
  expect_tree_holds(tree, expected);
}

TEST(OutboundTree, ProofsVerify)
{
  for (size_t n : {1, 2, 3, 4, 5, 7, 8, 9, 64, 100}) {
    const std::vector<OutboundMessage> messages =
        random_messages(n, /*seed=*/100 + n);
    OutboundTree tree;
    for (const OutboundMessage &message : messages) {
      ASSERT_TRUE(tree.insert(message));
    }
    const SHA256Hash root = tree.root_hash();
    const std::vector<OutboundMessage> sorted = tree.messages();

    for (size_t i = 0; i < sorted.size(); ++i) {
      const std::optional<OutboundTree::Proof> proof = tree.prove(sorted[i]);
      ASSERT_TRUE(proof.has_value());
      EXPECT_EQ(proof->leaf_index, i);
      EXPECT_EQ(proof->tree_size, n);
      EXPECT_TRUE(OutboundTree::verify(root, sorted[i], *proof));

      // Not a proof of any other message of the block, at its own position
      // or at this one.
      const OutboundMessage &other = sorted[(i + 1) % n];
      if (n > 1) {
        EXPECT_FALSE(OutboundTree::verify(root, other, *proof));
        OutboundTree::Proof moved = *proof;
        moved.leaf_index = (i + 1) % n;
        EXPECT_FALSE(OutboundTree::verify(root, sorted[i], moved));
      }
      // Nor against another block's root.
      SHA256Hash other_root = root;
      other_root[0] ^= 0x01;
      EXPECT_FALSE(OutboundTree::verify(other_root, sorted[i], *proof));
    }

    // A message that is not in the block has no proof, and no proof of
    // another message passes for it.
    std::mt19937_64 rng(200 + n);
    const OutboundMessage absent = random_message(rng);
    EXPECT_EQ(tree.prove(absent), std::nullopt);
    const std::optional<OutboundTree::Proof> proof = tree.prove(sorted[0]);
    ASSERT_TRUE(proof.has_value());
    EXPECT_FALSE(OutboundTree::verify(root, absent, *proof));
  }
}

TEST(OutboundTree, ClearStartsANewBlock)
{
  OutboundTree tree;
  const SHA256Hash empty_root = tree.root_hash();

  // More messages than one thread's allocator chunk holds, so that later
  // blocks reuse memory from earlier ones.
  for (size_t block = 0; block < 5; ++block) {
    const std::vector<OutboundMessage> messages =
        random_messages(3000, /*seed=*/300 + block);
    const std::set<OutboundMessage> expected(messages.begin(), messages.end());
    for (const OutboundMessage &message : messages) {
      EXPECT_TRUE(tree.insert(message));
    }
    expect_tree_holds(tree, expected);

    tree.clear();
    EXPECT_TRUE(tree.empty());
    EXPECT_EQ(tree.size(), 0UL);
    EXPECT_EQ(tree.root_hash(), empty_root);
    EXPECT_TRUE(tree.messages().empty());
    EXPECT_FALSE(tree.contains(messages[0]));
  }
}

TEST(OutboundTree, LargeBlockHashesInParallel)
{
  // Enough leaves for root_hash() to split the hashing across threads.
  const std::vector<OutboundMessage> messages =
      random_messages(20'000, /*seed=*/9);
  const std::set<OutboundMessage> expected(messages.begin(), messages.end());
  OutboundTree tree;
  for (const OutboundMessage &message : messages) {
    EXPECT_TRUE(tree.insert(message));
  }
  expect_tree_holds(tree, expected);
  const SHA256Hash root = tree.root_hash(/*num_threads=*/1);
  for (size_t num_threads : {0, 2, 3, 16}) {
    EXPECT_EQ(tree.root_hash(num_threads), root) << num_threads;
  }
}

TEST(OutboundTree, ConcurrentInsertsOfDifferentMessages)
{
  constexpr size_t kPerThread = 20'000;
  const std::vector<OutboundMessage> messages =
      random_messages(kNumThreads * kPerThread, /*seed=*/10);
  const std::set<OutboundMessage> expected(messages.begin(), messages.end());
  ASSERT_EQ(expected.size(), messages.size());

  OutboundTree tree;
  std::atomic<size_t> failed = 0;
  run_threads(kNumThreads, [&](size_t t) {
    for (size_t i = t * kPerThread; i < (t + 1) * kPerThread; ++i) {
      if (!tree.insert(messages[i]) || !tree.contains(messages[i])) {
        failed.fetch_add(1, std::memory_order_relaxed);
      }
    }
  });
  EXPECT_EQ(failed.load(), 0UL);
  expect_tree_holds(tree, expected);
}

// Every thread inserts every message, so each message is raced for.
TEST(OutboundTree, ConcurrentInsertsOfTheSameMessages)
{
  constexpr size_t kNumMessages = 20'000;
  const std::vector<OutboundMessage> messages =
      random_messages(kNumMessages, /*seed=*/11);
  const std::set<OutboundMessage> expected(messages.begin(), messages.end());

  OutboundTree tree;
  std::vector<std::atomic<uint32_t>> added(kNumMessages);
  run_threads(kNumThreads, [&](size_t t) {
    // Each thread goes through the messages from a different starting point,
    // half of them backwards.
    const size_t start = t * kNumMessages / kNumThreads;
    for (size_t i = 0; i < kNumMessages; ++i) {
      const size_t step = (t % 2 == 0) ? i : kNumMessages - i;
      const size_t index = (start + step) % kNumMessages;
      if (tree.insert(messages[index])) {
        added[index].fetch_add(1, std::memory_order_relaxed);
      }
    }
  });
  // Exactly one insert of each message reported adding it.
  for (size_t i = 0; i < kNumMessages; ++i) {
    ASSERT_EQ(added[i].load(), 1U) << i;
  }
  expect_tree_holds(tree, expected);
}

// One sender whose message ids differ only in their last two bytes: every
// insert goes down the same long path and competes for the pointers at its
// end.
TEST(OutboundTree, ConcurrentInsertsBelowOneLongPrefix)
{
  constexpr size_t kPerThread = 30'000;
  std::mt19937_64 rng(12);
  const OutboundMessage base = random_message(rng);
  const auto message_at = [&base](uint16_t suffix) {
    OutboundMessage message = base;
    message.message_id[30] = static_cast<uint8_t>(suffix >> 8);
    message.message_id[31] = static_cast<uint8_t>(suffix);
    return message;
  };

  OutboundTree tree;
  std::vector<std::atomic<uint32_t>> added(1 << 16);
  run_threads(kNumThreads, [&](size_t t) {
    std::mt19937_64 thread_rng(1000 + t);
    for (size_t i = 0; i < kPerThread; ++i) {
      const auto suffix = static_cast<uint16_t>(thread_rng());
      if (tree.insert(message_at(suffix))) {
        added[suffix].fetch_add(1, std::memory_order_relaxed);
      }
    }
  });

  std::set<OutboundMessage> expected;
  for (size_t suffix = 0; suffix < added.size(); ++suffix) {
    ASSERT_LE(added[suffix].load(), 1U) << suffix;
    if (added[suffix].load() == 1) {
      expected.insert(message_at(static_cast<uint16_t>(suffix)));
    }
  }
  // Each thread drew its own suffixes, so what was added is what the tree
  // must hold: a message none of them drew is absent.
  expect_tree_holds(tree, expected);
  for (size_t suffix = 0; suffix < added.size(); ++suffix) {
    EXPECT_EQ(tree.contains(message_at(static_cast<uint16_t>(suffix))),
              added[suffix].load() == 1)
        << suffix;
  }
}

// The longest path, built by threads that each extend it at different
// depths.
TEST(OutboundTree, ConcurrentInsertsOnTheLongestPath)
{
  std::vector<OutboundMessage> messages;
  messages.push_back(OutboundMessage{});
  for (size_t pos = 0; pos < 512; ++pos) {
    messages.push_back(one_bit_message(pos));
  }
  const std::set<OutboundMessage> expected(messages.begin(), messages.end());

  for (size_t round = 0; round < 20; ++round) {
    OutboundTree tree;
    std::vector<std::atomic<uint32_t>> added(messages.size());
    run_threads(kNumThreads, [&](size_t t) {
      std::vector<size_t> order(messages.size());
      for (size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
      }
      std::mt19937_64 thread_rng((round * 100) + t);
      std::ranges::shuffle(order, thread_rng);
      for (size_t index : order) {
        if (tree.insert(messages[index])) {
          added[index].fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
    for (size_t i = 0; i < messages.size(); ++i) {
      ASSERT_EQ(added[i].load(), 1U) << i;
    }
    expect_tree_holds(tree, expected);
  }
}

// Reads of the whole tree while it grows see a sorted subset of the block
// that includes everything inserted before the read began.
TEST(OutboundTree, ReadsDuringInserts)
{
  constexpr size_t kPerThread = 20'000;
  constexpr size_t kWriters = 6;
  const std::vector<OutboundMessage> messages =
      random_messages(kWriters * kPerThread, /*seed=*/13);
  const std::set<OutboundMessage> expected(messages.begin(), messages.end());

  OutboundTree tree;
  // Inserted before any thread starts.
  const std::vector<OutboundMessage> before_list =
      random_messages(1000, /*seed=*/14);
  const std::set<OutboundMessage> before(before_list.begin(),
                                         before_list.end());
  for (const OutboundMessage &message : before) {
    ASSERT_TRUE(tree.insert(message));
  }

  std::atomic<size_t> writers_done = 0;
  std::atomic<size_t> errors = 0;
  run_threads(kWriters + 2, [&](size_t t) {
    if (t < kWriters) {
      for (size_t i = t * kPerThread; i < (t + 1) * kPerThread; ++i) {
        if (!tree.insert(messages[i])) {
          errors.fetch_add(1, std::memory_order_relaxed);
        }
      }
      writers_done.fetch_add(1, std::memory_order_release);
      return;
    }
    // A reader.
    size_t last_size = 0;
    while (writers_done.load(std::memory_order_acquire) < kWriters) {
      const std::vector<OutboundMessage> seen = tree.messages();
      bool ok = std::ranges::is_sorted(seen) &&
                std::ranges::adjacent_find(seen) == seen.end() &&
                seen.size() >= before.size() && seen.size() >= last_size;
      for (const OutboundMessage &message : seen) {
        ok = ok && (expected.contains(message) || before.contains(message));
      }
      for (const OutboundMessage &message : before) {
        ok = ok && tree.contains(message) &&
             std::ranges::binary_search(seen, message);
      }
      // Hashing a tree that is still growing is safe, whatever it returns.
      tree.root_hash(/*num_threads=*/1);
      last_size = seen.size();
      if (!ok) {
        errors.fetch_add(1, std::memory_order_relaxed);
      }
    }
  });
  EXPECT_EQ(errors.load(), 0UL);

  std::set<OutboundMessage> all = expected;
  all.insert(before.begin(), before.end());
  expect_tree_holds(tree, all);
}

// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace

} // namespace hogd
