// -*-C++-*-

#pragma once

#include <cstddef>
#include <span>

#include "sched_db.hh"
#include "types.hh"

#include "hogd/base/log.h"
#include "hogd/crypto/crypto.h"

namespace hogd {

// A validator can split its database across several hogdb processes. Each
// process is a shard. The code in this file decides which shard holds a key.

// A database that is not split is shard 0 of 1.
inline constexpr ShardIdentity kSingleShardIdentity{.shard_id = 0,
                                                    .total_shards = 1};

// The key of a contract code item is the hash of the code. Shard 0 holds all
// contract code.
inline constexpr size_t kContractCodeShard = 0;

// SipHash24 needs a key. This key never changes, so every process maps an
// address to the same shard. A restart does not move an address to another
// shard. SipHash24::get_default() uses a random key in each process.
inline constexpr SipHash24Key kShardHashKey{0, 0};

// shard_of_address returns the shard that holds the data of `address`. All data
// of one address is on one shard.
inline size_t
shard_of_address(std::span<const std::byte, sizeof(ContractAddress)> address,
                 size_t shard_count)
{
  CHECK_GT(shard_count, 0U);
  SipHash24 hash(kShardHashKey);
  return static_cast<size_t>(hash(address) % shard_count);
}

} // namespace hogd
