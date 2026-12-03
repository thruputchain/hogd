// value_arena.h - block-scoped memory for state that a map's values own.

#pragma once

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <vector>

#include <x23/testlock.h>

#include "hogd/base/perthread.h"

namespace hogd {

// Bump-allocated memory that stays valid until clear(), for state the values
// of a ConcurrentMap own (see ConcurrentMap::value_arena()). Nothing is freed
// on its own, so a value that keeps all of its memory here needs no
// destructor.
//
// Any thread may allocate concurrently: each bumps through its own chunk and
// takes a new one under a lock when it runs out. Chunks belong to the arena,
// not to a thread, so memory outlives the thread that allocated it.
class ValueArena {
public:
  static constexpr size_t kChunkSize = 64 * 1024;
  // Allocations larger than this get a block of their own, so a chunk wastes
  // at most this much of its tail.
  static constexpr size_t kMaxChunkedSize = kChunkSize / 4;
  static constexpr size_t kChunkAlign = 64;
  // clear() keeps at most this many chunks (16MB) for reuse.
  static constexpr size_t kMaxRetainedChunks = 256;

  ValueArena() = default;
  ValueArena(const ValueArena &) = delete;
  ValueArena &operator=(const ValueArena &) = delete;

  // Returns n bytes aligned to align, a power of two.
  void *allocate(size_t n, size_t align)
  {
    assert(std::has_single_bit(align));
    Cursor &cursor = *cursors_;
    void *p = cursor.next;
    size_t space = cursor.end - cursor.next;
    if (p != nullptr && std::align(align, n, p, space) != nullptr) {
      cursor.next = static_cast<std::byte *>(p) + n;
      return p;
    }
    return allocate_slow(cursor, n, align);
  }

  std::span<const std::byte> copy(std::span<const std::byte> bytes)
  {
    if (bytes.empty()) {
      return {};
    }
    auto *dest = static_cast<std::byte *>(allocate(bytes.size(), 1));
    std::memcpy(dest, bytes.data(), bytes.size());
    return {dest, bytes.size()};
  }

  // Makes all memory available again, keeping chunks for reuse. Nothing may
  // allocate concurrently or still use memory from the arena.
  void clear() noexcept
  {
    {
      std::unique_lock ul = cursors_.lock_threads();
      cursors_.for_each(ul, [](Cursor &cursor) { cursor = Cursor{}; });
    }
    std::scoped_lock g(lock_);
    used_chunks_ = 0;
    large_.clear();
    if (chunks_.size() > kMaxRetainedChunks) {
      chunks_.erase(chunks_.begin() + kMaxRetainedChunks, chunks_.end());
    }
  }

private:
  struct Cursor {
    std::byte *next = nullptr;
    std::byte *end = nullptr;
  };

  struct AlignedDelete {
    size_t align;
    void operator()(std::byte *p) const
    {
      ::operator delete(p, std::align_val_t{align});
    }
  };
  using Block = std::unique_ptr<std::byte, AlignedDelete>;

  static Block new_block(size_t n, size_t align)
  {
    return Block(static_cast<std::byte *>(
                     ::operator new(n, std::align_val_t{align})),
                 AlignedDelete{align});
  }

  void *allocate_slow(Cursor &cursor, size_t n, size_t align)
  {
    std::scoped_lock g(lock_);
    if (n > kMaxChunkedSize || align > kChunkAlign) {
      return large_.emplace_back(new_block(n, std::max(align, kChunkAlign)))
          .get();
    }
    if (used_chunks_ == chunks_.size()) {
      chunks_.push_back(new_block(kChunkSize, kChunkAlign));
    }
    std::byte *chunk = chunks_[used_chunks_++].get();
    // The chunk is aligned to kChunkAlign >= align, so its start fits.
    cursor.next = chunk + n;
    cursor.end = chunk + kChunkSize;
    return chunk;
  }

  PerThread<Cursor> cursors_;
  x23::TestLock lock_;
  // Chunks [0, used_chunks_) have been handed out since the last clear().
  std::vector<Block> chunks_;
  size_t used_chunks_ = 0;
  std::vector<Block> large_;
};

} // namespace hogd
