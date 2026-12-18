-- | The lock for a deleted item (@item_lock/deletion_lock.h@): any number
-- of transactions may delete the same item.
module Hogdb.ItemLock.Deletion
  ( tryAtomicChangeLock
  , commitChange
  , stageCommittedChanges
  ) where

import Hogd.Base.Int128
import Hogd.Base.Log
import Hogdb.ChangeSet (Writer)
import Hogdb.ChangeSet qualified as ChangeSet
import Hogdb.Dao (getItemType)
import Hogdb.ItemLock.Context
import Hogdb.ItemLock.RetrocausalQueue qualified as RetrocausalQueue
import Hogdb.Status
import Hogdb.Store (Prefix (..), kRetrocausalQueue, makeAddressKey, makeContractDataKey)
import Hogdb.Types

tryAtomicChangeLock :: IO (HogDbStatus Int128)
tryAtomicChangeLock = pure (Right 0)

-- | The first commit gives back everything the item cost.
commitChange :: Bool -> Int128 -> Int128
commitChange didFinalize snapshotCost
  | didFinalize = negate snapshotCost
  | otherwise = 0

stageCommittedChanges :: LockContext -> Writer -> IO (HogDbStatus ())
stageCommittedChanges ctx w
  | isAddressAuthData ctx.key = do
      ChangeSet.remove w (makeAddressKey (itemKeyAddress ctx.key) PrefixAddressAuthData)
      pure (Right ())
  | not (isContractData ctx.key) = do
      logError ("unhandled item key type in DeletionLock: " ++ show (itemKeyType ctx.key))
      pure (Left EInvalidExecutorBehavior)
  | otherwise =
      getItemType ctx.dao ctx.key >>= \case
        Left ENotFound -> pure (Right ())
        Left e -> pure (Left e)
        Right ty
          -- A queue's blocks live under other keys and go with it.
          | ty == kRetrocausalQueue -> RetrocausalQueue.cleanupOnDeletion ctx w False
          | otherwise -> do
              ChangeSet.remove w (makeContractDataKey ctx.key)
              pure (Right ())
