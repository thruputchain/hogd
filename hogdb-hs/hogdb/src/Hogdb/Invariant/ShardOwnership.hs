-- | The shard ownership check (@hog_db/invariant_shard_ownership.h@): a
-- block changes no key that belongs to another shard.  If a shard writes
-- another shard's key, the hash of the whole database is wrong.
module Hogdb.Invariant.ShardOwnership
  ( shardOwnershipInvariant
  ) where

import Data.ByteString qualified as BS
import Data.IORef
import Hogd.Base.Log
import Hogd.Protocol (ShardIdentity (..))
import Hogdb.Dao (Invariant (..))
import Hogdb.Store

shardOwnershipInvariant :: ShardIdentity -> IO Invariant
shardOwnershipInvariant identity = do
  wrongShardChanges <- newIORef (0 :: Int)
  pure
    Invariant
      { invLogItemChange = \key _before _after ->
          case owningShard key (fromIntegral identity.total_shards) of
            Just owner | owner /= fromIntegral identity.shard_id -> do
              logError $
                "shard "
                  ++ show identity.shard_id
                  ++ " changed a key with prefix "
                  ++ show (BS.head key)
                  ++ " that belongs to shard "
                  ++ show owner
              atomicModifyIORef' wrongShardChanges (\n -> (n + 1, ()))
            _ -> pure ()
      , invCheck = do
          count <- readIORef wrongShardChanges
          if count == 0
            then pure True
            else do
              logError $
                "shard "
                  ++ show identity.shard_id
                  ++ " of "
                  ++ show identity.total_shards
                  ++ " changed "
                  ++ show count
                  ++ " keys of other shards"
              pure False
      }
