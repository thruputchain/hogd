// -*-C++-*-

#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "auth_rpc.hh"
#include "hogd/base/compiler.h"
#include "hogd/base/perthread.h"
#include "hogd/crypto/lthash16.h"
#include "hogd/hog_db/byte_arena.h"
#include "hogd/hog_db/materialized_change.h"
#include "rpc_types.hh"

namespace hogd {

class HogDbDAO;

// Encapsulates the stage/hash/flush lifecycle for block finalization.
// Owns per-thread arenas and change vectors. Lock code and BlockTX
// interact through ChangeSet's public API.
class ChangeSet {
  friend class HogDbDAO;
  friend class RAMDB;

public:
  ChangeSet(HogDbDAO &dao, bool compute_hash);

  // Called by locks during block close to stage changes.
  // Reads old value from RAMDB for item construction.
  void put(std::span<const std::byte> key, uint8_t type,
           std::span<const std::byte> value);
  void remove(std::span<const std::byte> key);

  // Both close and commit publish the changes staged with the writes.
  void stage_auth(KeyChange change);
  KeyChangeBatch snapshot_key_changes();
  PerThread<KeyChangeBatch> take_key_changes()
  {
    return std::move(key_changes_);
  }

  // Template overloads that serialize key/value via std::as_bytes(std::span).
  // Explicit std::span<const std::byte> casts avoid infinite recursion when
  // K is a fixed-extent span of bytes (e.g. std::span<const std::byte, 33>).
  template<typename K, typename V>
  void put(const K &key, uint8_t type, const V &value)
  {
    put(std::span<const std::byte>(std::as_bytes(std::span(key))), type,
        std::span<const std::byte>(std::as_bytes(std::span(value))));
  }

  template<typename K>
  void put(const K &key, uint8_t type, std::span<const std::byte> value)
  {
    put(std::span<const std::byte>(std::as_bytes(std::span(key))), type, value);
  }

  template<typename K> void remove(const K &key)
  {
    remove(std::span<const std::byte>(std::as_bytes(std::span(key))));
  }

  // Reserve capacity in the calling thread's change vector.
  void reserve(size_t n);

  // Finalize the ChangeSet and return the hash delta.
  // Hash deltas are accumulated inline during put()/remove(); close()
  // merges the per-thread partial hashes.
  LtHash16 close();

private:
  // Assign cache-line-sized groups of Bloom words to the same writer.
  static constexpr size_t kIndexShards = 32;
  static constexpr size_t kWordsPerLine = kCacheLineSize / sizeof(uint64_t);
  static constexpr size_t kParallelWords = kIndexShards * kWordsPerLine;
  static_assert(std::has_single_bit(kParallelWords));
  static size_t index_shard(uint64_t hash)
  {
    return (hash / kWordsPerLine) % kIndexShards;
  }
  struct IndexEntry {
    uint64_t hash;
    const std::byte *bytes;
    uint32_t item_len;
    uint16_t key_len;
  };
  using IndexParts = std::array<std::vector<IndexEntry>, kIndexShards>;
  PerThread<IndexParts> index_parts_;
  void stage(const MaterializedChange &change, uint64_t hash);

  HogDbDAO *dao_;
  bool compute_hash_;
  PerThread<ByteArena> alloc_;
  PerThread<std::vector<MaterializedChange>> changes_;
  PerThread<LtHash16> hash_delta_;
  PerThread<KeyChangeBatch> key_changes_;
};

} // namespace hogd
