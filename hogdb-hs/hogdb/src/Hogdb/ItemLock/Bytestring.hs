-- | The lock for a bytestring item (@item_lock/bytestring_lock.h@): every
-- transaction that writes the item in a block must write the same bytes.
module Hogdb.ItemLock.Bytestring
  ( BytestringLock
  , newBytestringLock
  , tryAtomicChangeLock
  , commitChange
  , stageCommittedChanges
  , storageCostOfCommittedValue
  ) where

import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Hogd.Base.Int128
import Hogd.Protocol (pattern DbConflictCode'ValueMismatch)
import Hogdb.ChangeSet (Writer)
import Hogdb.ChangeSet qualified as ChangeSet
import Hogdb.ItemLock.Context
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.StorageCost qualified as Cost
import Hogdb.Store (kBytes, makeContractDataKey)

newtype BytestringLock = BytestringLock ByteString

newBytestringLock :: ByteString -> BytestringLock
newBytestringLock = BytestringLock

storageCostOfCommittedValue :: BytestringLock -> StorageCostModel -> Int128
storageCostOfCommittedValue (BytestringLock b) model = Cost.bytestringCost model (BS.length b)

tryAtomicChangeLock :: BytestringLock -> Maybe ByteString -> Maybe ByteString -> LockContext -> IO (HogDbStatus Int128)
tryAtomicChangeLock l@(BytestringLock held) _before after ctx = case after of
  Just a | a /= held -> conflict ctx DbConflictCode'ValueMismatch
  _ -> pure (Right (storageCostOfCommittedValue l ctx.costModel))

commitChange :: BytestringLock -> Bool -> Int128 -> LockContext -> Int128
commitChange l didFinalize snapshotCost ctx
  | didFinalize = storageCostOfCommittedValue l ctx.costModel - snapshotCost
  | otherwise = 0

stageCommittedChanges :: BytestringLock -> LockContext -> Writer -> IO (HogDbStatus ())
stageCommittedChanges (BytestringLock held) ctx w = do
  ChangeSet.put w (makeContractDataKey ctx.key) kBytes held
  pure (Right ())
