#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

#include "hogd/container/arena_allocator.h"
#include "hogd/container/merkle/allocator.h"

namespace hogd {
namespace {

using Arena = BumpAllocator<std::byte, 64 * 1024>;
template<typename T> using Alloc = ArenaAllocator<T, Arena>;

// Once a container has let go of its memory, the arena can be rewound and the
// container filled again.
TEST(ArenaAllocator, ContainerRefillsAfterTheArenaIsReset)
{
  Arena arena;
  using Map = std::unordered_map<uint64_t, uint64_t, std::hash<uint64_t>,
                                 std::equal_to<>,
                                 Alloc<std::pair<const uint64_t, uint64_t>>>;
  constexpr uint64_t kEntries = 10'000;

  for (int round = 0; round < 2; ++round) {
    {
      Map map{Map::allocator_type{arena}};
      for (uint64_t i = 0; i < kEntries; ++i) {
        map.emplace(i, i * 3);
      }
      ASSERT_EQ(map.size(), kEntries);
      for (uint64_t i = 0; i < kEntries; ++i) {
        ASSERT_EQ(map.at(i), i * 3);
      }
    }
    arena.reset_all_regions();
  }
}

// alloc_bytes() refuses a request larger than a chunk; a container that makes
// one still works.
TEST(ArenaAllocator, RequestsLargerThanAChunkComeFromTheHeap)
{
  Arena arena;
  constexpr size_t kElements =
      (4 * Arena::kPerThreadAllocLength) / sizeof(uint64_t);

  std::vector<uint64_t, Alloc<uint64_t>> values{Alloc<uint64_t>{arena}};
  for (size_t i = 0; i < kElements; ++i) {
    values.push_back(i);
  }
  for (size_t i = 0; i < kElements; ++i) {
    ASSERT_EQ(values[i], i);
  }
}

// Allocators are interchangeable exactly when they share an arena.
TEST(ArenaAllocator, ComparesByArena)
{
  Arena a;
  Arena b;
  const Alloc<int> ints{a};
  const Alloc<char> chars{ints};
  EXPECT_TRUE(ints == chars);
  EXPECT_FALSE(ints == Alloc<int>{b});
}

} // namespace
} // namespace hogd
