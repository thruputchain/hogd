#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstring>
#include <ranges>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/container/concurrent_map.h"
#include "hogd/container/merkle/allocator.h"

namespace hogd {

namespace {

bool
is_aligned(const void *p, size_t align)
{
  return reinterpret_cast<uintptr_t>(p) % align == 0;
}

// Fills [p, p + n) with tag, so overlapping allocations show up as a
// mismatch.
void
fill(void *p, size_t n, uint8_t tag)
{
  std::memset(p, tag, n);
}

bool
holds(const void *p, size_t n, uint8_t tag)
{
  const auto *bytes = static_cast<const uint8_t *>(p);
  for (size_t i = 0; i < n; i++) {
    if (bytes[i] != tag) {
      return false;
    }
  }
  return true;
}

} // namespace

TEST(BumpAllocator, ByteAllocationsAreAlignedAndDisjoint)
{
  ValueArena arena;
  struct Allocation {
    void *p;
    size_t n;
    uint8_t tag;
  };
  std::vector<Allocation> allocations;
  uint8_t tag = 1;
  // Within a chunk, larger than a chunk (carved from a region), and
  // over-aligned.
  for (size_t n : {size_t{1}, size_t{3}, size_t{64}, size_t{1000},
                   ValueArena::kPerThreadAllocLength - 1,
                   ValueArena::kPerThreadAllocLength * 3}) {
    for (size_t align : {size_t{1}, size_t{8}, size_t{64}, size_t{256}}) {
      void *p = arena.alloc_bytes(n, align);
      ASSERT_NE(p, nullptr);
      EXPECT_TRUE(is_aligned(p, align)) << n << " " << align;
      fill(p, n, tag);
      allocations.push_back({p, n, tag++});
    }
  }
  for (const auto &a : allocations) {
    EXPECT_TRUE(holds(a.p, a.n, a.tag)) << a.n;
  }
}

// A request larger than a region gets a mapping of its own.
TEST(BumpAllocator, ByteAllocationLargerThanARegion)
{
  ValueArena arena;
  const size_t n = ValueArena::kMmapLength + 1;
  auto *p = static_cast<std::byte *>(arena.alloc_bytes(n, 64));
  ASSERT_NE(p, nullptr);
  // Touch only the ends, so the test does not fault in 64MB.
  p[0] = std::byte{1};
  p[n - 1] = std::byte{2};
  auto *small = static_cast<std::byte *>(arena.alloc_bytes(16, 8));
  EXPECT_TRUE(small + 16 <= p || small >= p + n);
  EXPECT_EQ(p[0], std::byte{1});
  EXPECT_EQ(p[n - 1], std::byte{2});
  arena.reset_all_regions();
}

TEST(BumpAllocator, AllocCopyRoundTrips)
{
  ValueArena arena;
  EXPECT_TRUE(arena.alloc_copy({}).empty());

  std::vector<std::byte> big(ValueArena::kPerThreadAllocLength * 2);
  for (size_t i = 0; i < big.size(); i++) {
    big[i] = static_cast<std::byte>(i * 7);
  }
  std::vector<std::byte> small = {std::byte{1}, std::byte{2}, std::byte{3}};
  for (const auto &src : {small, big}) {
    auto copy = arena.alloc_copy(src);
    ASSERT_EQ(copy.size(), src.size());
    EXPECT_NE(copy.data(), src.data());
    EXPECT_EQ(std::memcmp(copy.data(), src.data(), src.size()), 0);
  }
}

// Memory belongs to the allocator, not to the thread that allocated it.
TEST(BumpAllocator, MemoryOutlivesTheAllocatingThread)
{
  ValueArena arena;
  std::span<const std::byte> copy;
  std::vector<std::byte> src(100, std::byte{42});
  std::thread([&] { copy = arena.alloc_copy(src); }).join();
  ASSERT_EQ(copy.size(), src.size());
  EXPECT_EQ(std::memcmp(copy.data(), src.data(), src.size()), 0);
}

TEST(BumpAllocator, ConcurrentByteAllocationsAreDisjoint)
{
  ValueArena arena;
  constexpr int kAllocations = 20'000;
  std::vector<std::pair<void *, size_t>> allocations(kAllocations);
  WorkerPool::get_default_pool().for_each_parallel(
      std::ranges::iota_view{0, kAllocations},
      [&](int i) {
        // Mostly small, with an occasional one larger than a chunk.
        size_t n = (i % 97 == 0) ? ValueArena::kPerThreadAllocLength * 2
                                 : 1 + static_cast<size_t>(i % 200);
        void *p = arena.alloc_bytes(n, 8);
        fill(p, n, static_cast<uint8_t>(i));
        allocations[i] = {p, n};
      },
      64);
  for (int i = 0; i < kAllocations; i++) {
    auto [p, n] = allocations[i];
    ASSERT_TRUE(holds(p, n, static_cast<uint8_t>(i))) << i;
  }
}

// reset_all_regions() hands the same memory out again.
TEST(BumpAllocator, ResetReusesByteMemory)
{
  ValueArena arena;
  void *first = arena.alloc_bytes(16, 8);
  for (int i = 0; i < 10; i++) {
    arena.alloc_bytes(ValueArena::kPerThreadAllocLength, 8);
  }
  arena.reset_all_regions();
  EXPECT_EQ(arena.alloc_bytes(16, 8), first);
}

namespace {

// A map value whose state lives in the map's arena, so it needs no
// destructor.
struct ArenaOwningValue {
  std::span<const std::byte> bytes;
};

struct ArenaKeyHasher {
  uint64_t operator()(uint64_t key) const
  {
    return key * 0x9e37'79b9'7f4a'7c15;
  }
};

} // namespace

// Values can keep state in the map's arena for as long as the map lives, and
// a map that reuses the storage starts from a reset arena.
TEST(BumpAllocator, MapValuesKeepStateInTheMapsArena)
{
  using map_t = ConcurrentMap<uint64_t, ArenaOwningValue, ArenaKeyHasher,
                              ValueDisposal::kSkipDestructors>;
  constexpr uint64_t kEntries = 1000;
  const std::byte *first_allocation = nullptr;
  for (int round = 0; round < 2; round++) {
    map_t map(1024);
    for (uint64_t i = 0; i < kEntries; i++) {
      std::vector<std::byte> src(1 + (i % 50),
                                 static_cast<std::byte>(i + round));
      auto bytes = map.value_arena().alloc_copy(src);
      if (i == 0) {
        if (round == 0) {
          first_allocation = bytes.data();
        }
        else {
          // The recycled arena was reset, so it starts over.
          EXPECT_EQ(bytes.data(), first_allocation);
        }
      }
      ASSERT_NE(map.insert_or_get(i, ArenaOwningValue{bytes}), nullptr);
    }
    std::atomic<uint64_t> visited{0};
    map.for_each_parallel_destructive(
        [&](std::pair<const uint64_t &, ArenaOwningValue &> kv) {
          const auto &bytes = kv.second.bytes;
          EXPECT_EQ(bytes.size(), 1 + (kv.first % 50));
          for (auto b : bytes) {
            EXPECT_EQ(b, static_cast<std::byte>(kv.first + round));
          }
          visited.fetch_add(1, std::memory_order_relaxed);
        });
    EXPECT_EQ(visited.load(), kEntries);
  }
}

} // namespace hogd
