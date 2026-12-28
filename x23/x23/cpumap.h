// -*- C++ -*-

#pragma once

#include <algorithm>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstring>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <ranges>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <x23/cleanup.h>
#include <x23/config.h>
#include <x23/err.h>
#include <x23/nodestroy.h>
#include <x23/utility.h>
#include <x23/vec.h>

#if HAVE_SCHED_GETCPU
#include <sched.h>
#endif // HAVE_SCHED_GETCPU

namespace x23 {

// Return the number of available hardware threads.  Tries to figure
// it out from Cpus_allowed in /proc/self/status, which works on
// modern linux distributions, but then falls back to
// std::thread::hardware_concurrency().
unsigned nproc();

// Get the current CPU number. Uses sched_getcpu() if available,
// otherwise falls back to hashing the thread ID.
inline unsigned
cpuid() noexcept
{
#if HAVE_SCHED_GETCPU
  return sched_getcpu();
#else  // !HAVE_SCHED_GETCPU
  static const std::hash<std::thread::id> hasher;
  return hasher(std::this_thread::get_id());
#endif // !HAVE_SCHED_GETCPU
}

// If field is "MyField", then returns "Value" from the first line in
// file of the form "MyField: Value".
std::string get_field(std::string_view field, std::filesystem::path file);

#if HAVE_SCHED_SETAFFINITY

class CpuSet;
extern Unconstructed<const CpuSet> allowed_cpus;

// CPU affinity set wrapper around Linux cpu_set_t.  Provides bitwise
// &, |, ^ operators.  The size is set at compile time and defaults to
// CPU_SETSIZE, but for exotic machines with more than this many cores
// can be increased by defining X23_CPUSET_NCPUS.
class CpuSet {
public:
  static constexpr unsigned kNCPUs =
      X23_CPUSET_NCPUS ? X23_CPUSET_NCPUS : CPU_SETSIZE;
  static constexpr auto kSize = CPU_ALLOC_SIZE(kNCPUs);
  // Tag type to construct uninitialized CpuSet for performance.
  struct uninitialized {};

  constexpr CpuSet(uninitialized) noexcept {}
  constexpr CpuSet() noexcept : CpuSet(uninitialized{}) { zero(); }

  cpu_set_t *set() noexcept { return reinterpret_cast<cpu_set_t *>(buf_); }
  const cpu_set_t *set() const noexcept
  {
    return reinterpret_cast<const cpu_set_t *>(buf_);
  }

  // Size of the cpu_set_t in bytes.
  static constexpr size_t size() noexcept { return kSize; }
  // Maximum number of CPUs this set can represent.
  static constexpr unsigned num_cpus() noexcept { return kNCPUs; }

  // Clear all CPUs from the set.
  void zero() noexcept { CPU_ZERO_S(kSize, set()); }
  // Add a CPU to the set.
  void set(unsigned cpu) noexcept
  {
    assert(cpu < kNCPUs);
    CPU_SET_S(cpu, kSize, set());
  }
  // Remove a CPU from the set.
  void clr(unsigned cpu) noexcept
  {
    assert(cpu < kNCPUs);
    CPU_CLR_S(cpu, kSize, set());
  }
  // Check if a CPU is in the set.
  bool isset(unsigned cpu) const noexcept
  {
    assert(cpu < kNCPUs);
    return CPU_ISSET_S(cpu, kSize, set());
  }
  // Count the number of CPUs in the set.
  int count() const noexcept { return CPU_COUNT_S(kSize, set()); }

  // clang-format off
// clang21 changes op##=( to op## = (
#define MAKE_BITOP(op, text)                                                   \
  CpuSet &operator op##=(const CpuSet &o) noexcept                             \
  {                                                                            \
    CPU_##text##_S(kSize, set(), set(), o.set());                              \
    return *this;                                                              \
  }                                                                            \
  friend CpuSet operator op(const CpuSet &a, const CpuSet &b) noexcept         \
  {                                                                            \
    CpuSet ret{uninitialized{}};                                               \
    CPU_##text##_S(kSize, ret.set(), a.set(), b.set());                        \
    return ret;                                                                \
  }
  MAKE_BITOP(&, AND)
  MAKE_BITOP(|, OR)
  MAKE_BITOP(^, XOR)
#undef MAKE_BITOP
  // clang-format on

  friend bool operator==(const CpuSet &a, const CpuSet &b) noexcept
  {
    return CPU_EQUAL_S(kSize, a.set(), b.set());
  }

  // True if the set contains at least one CPU we are allowed to run
  // on in our cgroup (or in the specified CpuSet).
  bool valid(const CpuSet *allowed = allowed_cpus.get()) const noexcept
  {
    return allowed ? (*this & *allowed).count() : count();
  }

  // Set thread to run in a particular CpuSet.  If pid == 0, affects
  // the current thread.  Otherwise, pid must be the value returned by
  // gettid() in the thread, which you might not be able to obtain
  // from a std::thread.
  Errno set_affinity(pid_t pid = 0) const;

private:
  alignas(cpu_set_t) char buf_[kSize];
};

} // namespace x23

template<> struct std::formatter<x23::CpuSet> {
  static constexpr auto parse(std::format_parse_context &ctx)
  {
    return ctx.begin();
  }

  auto format(const x23::CpuSet &cs, auto &ctx) const
  {
    auto out = ctx.out();
    bool first = true;
    for (int i = 0, n = cs.num_cpus(); i < n;) {
      if (!cs.isset(i)) {
        ++i;
        continue;
      }
      int start = i;
      do {
        ++i;
      } while (i < n && cs.isset(i));
      if (first)
        first = false;
      else
        *out++ = ',';
      if (start == i - 1)
        out = std::format_to(out, "{}", start);
      else
        out = std::format_to(out, "{}-{}", start, i - 1);
    }
    return out;
  }
};

namespace x23 {

// Parse CPU list string (e.g., "0,2-4,6") into a CpuSet.
CpuSet parse_cpuset(std::string_view list);

// Get the CpuSet of CPUs this process is allowed to run on.
inline CpuSet
get_allowed_cpus()
{
  return parse_cpuset(get_field("Cpus_allowed_list", "/proc/self/status"));
}

#else // !HAVE_SCHED_SETAFFINITY

class CpuSet {
public:
  static constexpr unsigned kNCPUs = 1;
  static constexpr unsigned num_cpus() noexcept { return kNCPUs; }
  // NOLINTBEGIN(readability-convert-member-functions-to-static)
  bool valid() const noexcept { return true; }
  Errno set_affinity() const { return 0; }
  // NOLINTEND(readability-convert-member-functions-to-static)
};

#endif // !HAVE_SCHED_SETAFFINITY

// Maps CPU numbers to logical buckets for CPU-aware data structures.
// Supports grouping CPUs by cache topology (L1, L2, L3) or core
// sharing.  Provides CpuSet objects for each bucket to enable CPU
// affinity control.
class CpuMap {
public:
  // Construct CpuMap from a vector mapping CPU numbers to bucket IDs.
  explicit CpuMap(Vec<int> map) noexcept
    : map_(std::move(map)), nbuckets_(1 + std::ranges::max(map_))
  {
#if HAVE_SCHED_SETAFFINITY
    compute_cpusets();
#endif // HAVE_SCHED_SETAFFINITY
  }
  // Construct invalid/null CpuMap.
  explicit constexpr CpuMap(std::nullptr_t) : nbuckets_(-1) {}

  // Number of distinct buckets in this mapping.
  unsigned nbuckets() const { return nbuckets_; }
  // Get the raw CPU-to-bucket mapping vector.
  const Vec<int> &get_map() const { return map_; }
  // Get the bucket ID for a given CPU (defaults to current CPU).
  int bucket(int n = cpuid()) const noexcept
  {
#if HAVE_SCHED_GETCPU
    if (size_t(n) < map_.size()) [[likely]]
      return map_[n];
#endif // HAVE_SCHED_GETCPU
    return map_[size_t(n) % map_.size()];
  }

  // Get the CpuSet containing all CPUs in the given bucket.
  const CpuSet &cpuset(int i) const
  {
    assert(i >= 0 && i < nbuckets_);
#if HAVE_SCHED_SETAFFINITY
    return cpusets_[i];
#else  // !HAVE_SCHED_SETAFFINITY
    static const CpuSet dummy;
    return dummy;
#endif // !HAVE_SCHED_SETAFFINITY
  }

private:
  Vec<int> map_;
  int nbuckets_;
#if HAVE_SCHED_SETAFFINITY
  Vec<CpuSet> cpusets_;

  // Populate cpusets_ based on the CPU-to-bucket mapping.
  void compute_cpusets();
#endif // HAVE_SCHED_SETAFFINITY
};

// NOLINTBEGIN(readability-identifier-naming)
struct populate_t {};
constexpr populate_t populate;
// NOLINTEND(readability-identifier-naming)

// Construct one instance of type T for each CpuSet in a CpuMap.  If
// ValidOnly is false, then it will only construct a T for CpuSets on
// which we can actually be scheduled.
template<typename T, bool ValidOnly = false> class PerCpuSet {
public:
  using value_type = T;

  const CpuMap &map_;

  explicit PerCpuSet(const CpuMap &map) : map_(map), values_(a.allocate(size()))
  {
    if constexpr (ValidOnly)
      constructed_.resize(map_.nbuckets());
  }
  template<typename... Args>
  explicit PerCpuSet(const CpuMap &map, populate_t, Args &&...args)
    : PerCpuSet(map)
  {
    populate(std::forward<Args>(args)...);
  }

  ~PerCpuSet()
  {
    for (auto i : valid_indices_)
      std::destroy_at(values_ + i);
    a.deallocate(values_, map_.nbuckets());
  }

  size_t size() const { return map_.nbuckets(); }

  // Supply either constructor arguments or invocable arguments that
  // take a const CpuSet & as the final argument.  E.g.,
  //
  //   // default construct all elements
  //   percpu.populate();
  //
  //   // create each per-CpuSet object with a lambda
  //   percpu.populate([](const CpuSet &cs) { return create(cs); });
  template<typename... Args> void populate(Args &&...args)
  {
    // If this assert fails, you probably tried to populate twice
    assert(!valid_indices_.size());
    unsigned i;
    [[maybe_unused]] auto _d = [&] {
      if constexpr (ValidOnly)
        return std::tuple{};
      else
        return Defer{
            [this, &i] { valid_indices_ = decltype(valid_indices_)(0, i); }};
    }();
    for (i = 0; i < map_.nbuckets(); ++i) {
      const auto &s = map_.cpuset(i);
      if (!ValidOnly || s.valid())
        construct(i, std::forward<Args>(args)...);
    }
  }

  // On failure, constructed entries remain owned by this container.
  template<typename F>
  [[nodiscard]] auto try_populate(F &&fn) -> std::expected<
      void, typename std::invoke_result_t<F, const CpuSet &>::error_type>
  {
    assert(!valid_indices_.size());
    for (unsigned i = 0; i < map_.nbuckets(); ++i) {
      const auto &set = map_.cpuset(i);
      if (ValidOnly && !set.valid())
        continue;
      auto value = std::invoke(std::forward<F>(fn), set);
      if (!value)
        return std::unexpected{std::move(value).error()};
      construct(i, *std::move(value));
      if constexpr (!ValidOnly)
        valid_indices_ = decltype(valid_indices_)(0, i + 1);
    }
    return {};
  }

  value_type &lookup() { return lookup(map_.bucket()); }
  value_type &lookup(int bucket)
  {
    assert(unsigned(bucket) < map_.nbuckets());
    if constexpr (ValidOnly)
      if (!constructed_[bucket]) {
        assert(valid_indices_.size());
        return values_[valid_indices_[bucket % valid_indices_.size()]];
      }
    return values_[bucket];
  }

  // Minimal support to allow range-for
  struct iterator {
    PerCpuSet *cs_;
    size_t idx_;

    T &operator*() const { return cs_->values_[cs_->valid_indices_[idx_]]; }
    iterator &operator++()
    {
      ++idx_;
      return *this;
    }
    friend bool operator==(const iterator &a, const iterator &b) = default;
  };
  iterator begin() { return iterator{.cs_ = this, .idx_ = 0}; }
  iterator end()
  {
    return iterator{.cs_ = this, .idx_ = valid_indices_.size()};
  }

private:
  static inline std::allocator<T> a;

  // Record which indices of values_ have been constructed
  [[no_unique_address]] std::conditional_t<ValidOnly, std::vector<bool>,
                                           std::tuple<>> constructed_;
  value_type *values_; // Per-CpuSet values
  std::conditional_t<ValidOnly, Vec<unsigned>,
                     std::ranges::iota_view<unsigned, unsigned>>
      valid_indices_; // List of valid indices to values_

  // Simple emplace
  template<typename... Args>
  void construct(size_t i, Args &&...args)
      requires std::constructible_from<value_type, Args...>
  {
    std::construct_at(values_ + i, std::forward<Args>(args)...);
    if constexpr (ValidOnly) {
      assert(!constructed_[i]);
      constructed_[i] = true;
      valid_indices_.push_back(i);
    }
  }

  // Emplace from invocation result on CpuSet
  template<typename F, typename... Args>
  requires std::invocable<F, Args..., const CpuSet &> &&
           std::constructible_from<
               value_type, std::invoke_result_t<F, Args..., const CpuSet &>>
  void construct(size_t i, F &&f, Args &&...args)
  {
    assert(!constructed_[i]);
    std::construct_at(values_ + i,
                      std::invoke(std::forward<F>(f),
                                  std::forward<Args>(args)..., map_.cpuset(i)));
    if constexpr (ValidOnly)
      constructed_[i] = true;
    valid_indices_.push_back(i);
  }
};

constexpr inline std::string_view kCpuRoot = "/sys/devices/system/cpu";

// Return a mapping of CPU numbers to buckets on linux.  For a given
// argument PATH, iterates over the following file for each CPU N:
//
//     /sys/devices/system/cpu/cpuN/PATH
//
// The file is expected to contain a unique string by which CPUs
// should be bucketed.  The following PATHs are useful:
//
//          core - "topology/core_id"
//     L1d cache - "cache/index0/shared_cpu_map"
//     L1i cache - "cache/index1/shared_cpu_map"
//      L2 cache - "cache/index2/shared_cpu_map"
//      L3 cache - "cache/index3/shared_cpu_map"
//
// Note that it doesn't actually parse the shared_cpu_map files, just
// expects them to be unique per bucket.  Some linux machines have a
// "cache/index[0-3]/id", but this seems to be relatively recent, so
// it's safer to go by the shared_cpu_map file.
//
// Returns a dummy single-bucket mapping if the id files do not exist.
CpuMap make_cpu_map(std::string_view path);

// Calls make_cpu_map for the last level cache, which is generally
// cache/index3/shared_cpu_map or cache/index2/shared_cpu_map.
CpuMap make_llc_map();

// Create a single-bucket mapping that groups all CPUs into a single bucket
CpuMap make_single_bucket_map();

// Global CPU topology mappings initialized at startup.
extern Unconstructed<const CpuMap> core_map; // Groups CPUs by physical core
extern Unconstructed<const CpuMap> llc_map;  // Groups CPUs by last-level cache
extern Unconstructed<const CpuMap>
    single_bucket_map; // Groups all CPUs into a single bucket

// Reified type representing a specific CpuMap
template<const Unconstructed<const CpuMap> &Map> struct cpu_map_t {
  static constexpr const Unconstructed<const CpuMap> &map = Map;
  consteval cpu_map_t() noexcept = default;
  constexpr operator const CpuMap &() const noexcept { return *map; }
};
template<typename T> concept is_cpu_map = std::same_as<T, cpu_map_t<T::map>>;
using CoreMap = cpu_map_t<core_map>;
using LLCMap = cpu_map_t<llc_map>;
using SingleBucketMap = cpu_map_t<single_bucket_map>;

// Initialize global CPU topology mappings during static
// initialization.  Called automatically before main() starts, but can
// be called explicitly to ensure early initialization.
std::tuple<> init_cpumaps();

/*
// Wrapper that aligns type T to cache line boundaries to prevent
// false sharing between CPU cores.
template<typename T>
struct alignas(hardware_destructive_interference_size) CacheAligned : T {
  using T::T;
};
*/

} // namespace x23
