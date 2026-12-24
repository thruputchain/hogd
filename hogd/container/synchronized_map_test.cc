#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "hogd/base/os.h"
#include "hogd/container/synchronized_map.h"

namespace hogd {

TEST(SynchronizedMap, BasicUsage)
{
  SynchronizedMap<int, std::string> map({{10, "foo"}, {20, "bar"}});

  // check 10
  {
    auto [val, ul] = map[10];
    EXPECT_EQ(val, "foo");
  }

  // check 20
  {
    auto [val, ul] = map[20];
    EXPECT_EQ(val, "bar");
  }

  // modify 10
  {
    auto [val, ul] = map[10];
    val = "baz";
    EXPECT_EQ(val, "baz");
  }

  // recheck 10
  {
    auto [val, ul] = map[10];
    EXPECT_EQ(val, "baz");
  }

  // can't reinsert
  {
    auto [val, ul] = map.insert(10, "foo");
    EXPECT_FALSE(val);
  }

  // test removal
  EXPECT_EQ(map.size(), 2);
  map.remove(10);
  EXPECT_EQ(map.size(), 1);
  {
    auto [val, ul] = map.find(10);
    EXPECT_FALSE(val);
  }
}

// find() then emplace() under the lock find() returned: a caller can decide
// whether to build a value, and build one that cannot be moved, knowing the
// key is absent.
TEST(SynchronizedMap, EmplaceUnderTheLockFromFind)
{
  struct Immovable {
    explicit Immovable(int v) : value(v) {}
    Immovable(Immovable const &) = delete;
    Immovable &operator=(Immovable const &) = delete;
    int value;
  };
  SynchronizedMap<int, Immovable> map;

  {
    auto [found, ul] = map.find(10);
    ASSERT_EQ(found, nullptr);
    Immovable *placed = map.emplace(10, ul, 7);
    ASSERT_NE(placed, nullptr);
    EXPECT_EQ(placed->value, 7);
    // The key is present now, so a second emplace places nothing.
    EXPECT_EQ(map.emplace(10, ul, 8), nullptr);
  }
  auto [found, ul] = map.find(10);
  ASSERT_NE(found, nullptr);
  EXPECT_EQ(found->value, 7);
}

// Counts the allocations a container holds.
template<typename T> struct CountingAllocator {
  using value_type = T;

  explicit CountingAllocator(size_t &live) : live_(&live) {}
  template<typename U>
  // NOLINTNEXTLINE(google-explicit-constructor): rebinding must be implicit.
  CountingAllocator(const CountingAllocator<U> &other) : live_(other.live_)
  {}

  T *allocate(size_t n)
  {
    ++*live_;
    return std::allocator<T>{}.allocate(n);
  }
  void deallocate(T *p, size_t n)
  {
    --*live_;
    std::allocator<T>{}.deallocate(p, n);
  }
  template<typename U> bool operator==(const CountingAllocator<U> &other) const
  {
    return live_ == other.live_;
  }

  size_t *live_;
};

// unsafe_reset() returns everything the map took from its allocator, bucket
// arrays included, and the map can be filled again.
TEST(SynchronizedMap, UnsafeResetReturnsEverythingToTheAllocator)
{
  struct Immovable {
    explicit Immovable(int v) : value(v) {}
    Immovable(Immovable const &) = delete;
    Immovable &operator=(Immovable const &) = delete;
    int value;
  };
  size_t live = 0;
  using Alloc = CountingAllocator<std::pair<const int, Immovable>>;
  SynchronizedMap<int, Immovable, std::hash<int>, std::equal_to<>, Alloc> map{
      scalable_shard_size(), std::hash<int>{}, std::equal_to<>{}, Alloc{live}};

  constexpr int kEntries = 10'000;
  for (int round = 0; round < 2; ++round) {
    for (int i = 0; i < kEntries; ++i) {
      auto [placed, ul] = map.insert(i, i + round);
      ASSERT_NE(placed, nullptr);
    }
    EXPECT_GT(live, static_cast<size_t>(kEntries));
    {
      auto [found, ul] = map.find(kEntries - 1);
      ASSERT_NE(found, nullptr);
      EXPECT_EQ(found->value, kEntries - 1 + round);
    }

    map.unsafe_reset();
    EXPECT_EQ(live, 0U);
    EXPECT_EQ(map.size(), 0U);
  }
}

TEST(SynchronizedMap, Parallel)
{
  constexpr int kThreads = 16;
  constexpr int kInsertions = 1024;

  SynchronizedMap<int, int> map;
  std::vector<std::jthread> threads;
  threads.reserve(kThreads);
  for (int i = 0; i < kThreads; i++) {
    threads.emplace_back([&map] {
      for (int i = 0; i < kInsertions; i++) {
        auto [val, ul] = map[i];
        ++val;
      }
    });
  }
  threads.clear();

  EXPECT_EQ(map.size(), kInsertions);
  int tmp = 0;
  map.for_each([&tmp, kInsertions, kThreads](std::pair<const int, int> value) {
    EXPECT_LT(value.first, kInsertions);
    EXPECT_EQ(value.second, kThreads);
    tmp += value.second;
  });
  EXPECT_EQ(tmp, kInsertions * kThreads);

  std::atomic<int> atmp = 0;
  map.for_each_parallel(
      [&atmp, kInsertions, kThreads](std::pair<const int, int> value) {
        EXPECT_LT(value.first, kInsertions);
        EXPECT_EQ(value.second, kThreads);
        atmp += value.second;
      });
  EXPECT_EQ(atmp, kInsertions * kThreads);
}

} // namespace hogd
