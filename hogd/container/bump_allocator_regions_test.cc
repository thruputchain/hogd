#include <gtest/gtest.h>

#include <cstddef>
#include <vector>

#include "hogd/base/types.h"
#include "hogd/container/merkle/allocator.h"

namespace hogd {
namespace {

// reset_all_regions() keeps every region the allocator has mapped.
// release_regions_past() hands the extra ones back, and the allocator maps
// them again when it next needs them.
TEST(BumpAllocatorRegions, ReleasedRegionsAreMappedAgainOnDemand)
{
  using Arena = BumpAllocator<std::byte, 64 * 1024>;
  Arena arena;

  // Whole chunks, and enough of them to need a second region.
  const size_t chunks = (Arena::kMmapLength / Arena::kPerThreadAllocLength) + 2;
  const auto fill_and_check = [&arena, chunks] {
    std::vector<std::byte *> firsts;
    firsts.reserve(chunks);
    for (size_t i = 0; i < chunks; ++i) {
      auto *chunk = static_cast<std::byte *>(
          arena.alloc_bytes(Arena::kPerThreadAllocLength, 1));
      *chunk = static_cast<std::byte>(i);
      firsts.push_back(chunk);
    }
    for (size_t i = 0; i < chunks; ++i) {
      ASSERT_EQ(*firsts[i], static_cast<std::byte>(i));
    }
  };

  fill_and_check();
  arena.reset_all_regions();
  arena.release_regions_past(1);
  fill_and_check();
}

} // namespace
} // namespace hogd
