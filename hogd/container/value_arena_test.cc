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
#include "hogd/container/value_arena.h"

namespace hogd {

namespace {

bool
is_aligned(const void *p, size_t align)
{
  return reinterpret_cast<uintptr_t>(p) % align == 0;
}

// Fills [p, p + n) with a pattern derived from tag, so overlapping
// allocations show up as a mismatch.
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

TEST(ValueArena, AllocationsAreAlignedAndDisjoint)
{
  ValueArena arena;
  struct Allocation {
    void *p;
    size_t n;
    uint8_t tag;
  };
  std::vector<Allocation> allocations;
  uint8_t tag = 1;
  // Small, chunk-sized, large and over-aligned requests.
  for (size_t n : {size_t{1}, size_t{3}, size_t{64}, size_t{1000},
                   ValueArena::kMaxChunkedSize, ValueArena::kMaxChunkedSize + 1,
                   ValueArena::kChunkSize * 3}) {
    for (size_t align : {size_t{1}, size_t{8}, size_t{64}, size_t{256}}) {
      void *p = arena.allocate(n, align);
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

TEST(ValueArena, CopyRoundTrips)
{
  ValueArena arena;
  EXPECT_TRUE(arena.copy({}).empty());

  std::vector<std::byte> big(ValueArena::kChunkSize * 2);
  for (size_t i = 0; i < big.size(); i++) {
    big[i] = static_cast<std::byte>(i * 7);
  }
  std::vector<std::byte> small = {std::byte{1}, std::byte{2}, std::byte{3}};
  for (const auto &src : {small, big}) {
    auto copy = arena.copy(src);
    ASSERT_EQ(copy.size(), src.size());
    EXPECT_NE(copy.data(), src.data());
    EXPECT_EQ(std::memcmp(copy.data(), src.data(), src.size()), 0);
  }
}

// Memory belongs to the arena, not to the thread that allocated it.
TEST(ValueArena, MemoryOutlivesTheAllocatingThread)
{
  ValueArena arena;
  std::span<const std::byte> copy;
  std::vector<std::byte> src(100, std::byte{42});
  std::thread([&] { copy = arena.copy(src); }).join();
  ASSERT_EQ(copy.size(), src.size());
  EXPECT_EQ(std::memcmp(copy.data(), src.data(), src.size()), 0);
}

TEST(ValueArena, ConcurrentAllocationsAreDisjoint)
{
  ValueArena arena;
  constexpr int kAllocations = 20'000;
  std::vector<std::pair<void *, size_t>> allocations(kAllocations);
  WorkerPool::get_default_pool().for_each_parallel(
      std::ranges::iota_view{0, kAllocations},
      [&](int i) {
        // Mostly small, with an occasional large one.
        size_t n = (i % 97 == 0) ? ValueArena::kMaxChunkedSize * 2
                                 : 1 + static_cast<size_t>(i % 200);
        void *p = arena.allocate(n, 8);
        fill(p, n, static_cast<uint8_t>(i));
        allocations[i] = {p, n};
      },
      64);
  for (int i = 0; i < kAllocations; i++) {
    auto [p, n] = allocations[i];
    ASSERT_TRUE(holds(p, n, static_cast<uint8_t>(i))) << i;
  }
}

// clear() hands the same chunks out again instead of allocating new ones.
TEST(ValueArena, ClearReusesChunks)
{
  ValueArena arena;
  void *first = arena.allocate(16, 8);
  for (int i = 0; i < 10; i++) {
    arena.allocate(ValueArena::kMaxChunkedSize, 8);
  }
  arena.clear();
  EXPECT_EQ(arena.allocate(16, 8), first);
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
// a map that reuses the storage starts from a cleared arena.
TEST(ValueArena, MapValuesKeepStateInTheMapsArena)
{
  using map_t = ConcurrentMap<uint64_t, ArenaOwningValue, ArenaKeyHasher,
                              ValueDisposal::kSkipDestructors>;
  constexpr uint64_t kEntries = 1000;
  void *first_allocation = nullptr;
  for (int round = 0; round < 2; round++) {
    map_t map(1024);
    for (uint64_t i = 0; i < kEntries; i++) {
      std::vector<std::byte> src(1 + (i % 50),
                                 static_cast<std::byte>(i + round));
      auto bytes = map.value_arena().copy(src);
      if (i == 0) {
        if (round == 0) {
          first_allocation = const_cast<std::byte *>(bytes.data());
        }
        else {
          // The recycled arena was cleared, so it starts over.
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
