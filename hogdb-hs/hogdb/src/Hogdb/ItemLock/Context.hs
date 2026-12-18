{-# LANGUAGE NoFieldSelectors #-}

-- | What an item lock is told about the block and item it works for
-- (@hog_db/item_lock/concepts.h@).
module Hogdb.ItemLock.Context
  ( LockContext (..)
  , mkLockContext
  , withSnapshotCost
  , withConflictSink
  , conflict
  ) where

import Data.IORef
import Hogd.Base.Int128
import Hogd.Protocol (BlockHeight, DbConflictCode)
import Hogdb.Dao (Dao)
import Hogdb.NetworkConfigParams (NetworkConfigParams)
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.Types (ItemKey)

-- | Passed to every lock operation.  Some locks read the database through
-- it (a replay cache loads the nonces of a height lazily), some need the
-- height (to tell whether a uniquifier has expired), all need the cost
-- model.
data LockContext = LockContext
  { dao :: !Dao
  , blockHeight :: !BlockHeight
  , key :: !ItemKey
  , costModel :: !StorageCostModel
  , params :: !NetworkConfigParams
    -- ^ The network parameters in force for the block.
  , itemLockSnapshotCost :: !Int128
    -- ^ The storage cost the item carried when the block started.  The
    -- item lock subtracts it from what a typed lock reserves, so a typed
    -- lock that must reserve a full standalone price adds it back.
  , conflictReason :: !(Maybe (IORef (Maybe DbConflictCode)))
    -- ^ Where to record why a request conflicted, if the caller wants to
    -- know.
  }

mkLockContext :: Dao -> BlockHeight -> ItemKey -> StorageCostModel -> NetworkConfigParams -> LockContext
mkLockContext d height k model ps =
  LockContext
    { dao = d
    , blockHeight = height
    , key = k
    , costModel = model
    , params = ps
    , itemLockSnapshotCost = 0
    , conflictReason = Nothing
    }

withSnapshotCost :: Int128 -> LockContext -> LockContext
withSnapshotCost cost ctx = ctx {itemLockSnapshotCost = cost}

withConflictSink :: IORef (Maybe DbConflictCode) -> LockContext -> LockContext
withConflictSink sink ctx = ctx {conflictReason = Just sink}

-- | Record why a request conflicts (if anyone is listening) and fail it
-- with the generic conflict code.
conflict :: LockContext -> DbConflictCode -> IO (HogDbStatus a)
conflict ctx code = do
  mapM_ (\sink -> writeIORef sink (Just code)) ctx.conflictReason
  pure (Left EConflict)
