#pragma once

#include <cstddef>
#include <new>

namespace hogd {

// A standard allocator over a byte BumpAllocator. deallocate() returns nothing
// to the arena, and a container must hold nothing from it when it is reset.
template<typename T, typename Arena> class ArenaAllocator {
public:
  using value_type = T;

  explicit ArenaAllocator(Arena &arena) noexcept : arena_(&arena) {}
  template<typename U>
  // NOLINTNEXTLINE(google-explicit-constructor): rebinding must be implicit.
  ArenaAllocator(const ArenaAllocator<U, Arena> &other) noexcept
    : arena_(other.arena_)
  {}

  // A request too large for one arena chunk comes from the heap.
  T *allocate(size_t n)
  {
    const size_t bytes = n * sizeof(T);
    if (!fits_arena(bytes)) {
      return static_cast<T *>(
          ::operator new(bytes, std::align_val_t{alignof(T)}));
    }
    return static_cast<T *>(arena_->alloc_bytes(bytes, alignof(T)));
  }

  void deallocate(T *p, size_t n) noexcept
  {
    if (!fits_arena(n * sizeof(T))) {
      ::operator delete(p, std::align_val_t{alignof(T)});
    }
  }

  template<typename U>
  bool operator==(const ArenaAllocator<U, Arena> &other) const noexcept
  {
    return arena_ == other.arena_;
  }

private:
  template<typename U, typename A> friend class ArenaAllocator;

  // Whether alloc_bytes() accepts the request, alignment padding included.
  static constexpr bool fits_arena(size_t bytes)
  {
    return bytes + alignof(T) - 1 <= Arena::kPerThreadAllocLength;
  }

  Arena *arena_;
};

} // namespace hogd
