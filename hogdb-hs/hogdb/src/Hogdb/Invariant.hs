-- | The checks a block commit runs over the rows it changes when debug
-- checks are on (@HogDbDAO::enable_debug_invariants@).
module Hogdb.Invariant
  ( enableDebugInvariants
  , kSingleShardIdentity
  , module Hogdb.Invariant.NativeTokenAge
  , module Hogdb.Invariant.NativeTokenConservation
  , module Hogdb.Invariant.ShardOwnership
  ) where

import Hogd.Protocol (ShardIdentity (..))
import Hogdb.Dao (Dao, installInvariants)
import Hogdb.Invariant.NativeTokenAge
import Hogdb.Invariant.NativeTokenConservation
import Hogdb.Invariant.ShardOwnership
import Hogdb.StorageCost (StorageCostModel)

-- | A database that is not split is shard 0 of 1.
kSingleShardIdentity :: ShardIdentity
kSingleShardIdentity = ShardIdentity {shard_id = 0, total_shards = 1}

-- | Turn the checks on for the next block commit.
--
-- The native-token conservation check needs every balance.  A shard has only
-- some of them, so that check runs only when there is one shard; with more,
-- a check runs instead that this shard writes only its own keys.
enableDebugInvariants :: Dao -> StorageCostModel -> ShardIdentity -> IO ()
enableDebugInvariants dao model identity = do
  first <-
    if identity.total_shards == 1
      then nativeTokenConservationInvariant model
      else shardOwnershipInvariant identity
  age <- nativeTokenAgeInvariant
  installInvariants dao [first, age]
