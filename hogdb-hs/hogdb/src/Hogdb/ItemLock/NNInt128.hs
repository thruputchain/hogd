-- | The lock for a nonnegative 128-bit integer item, and the bounds
-- bookkeeping it shares with balances (@item_lock/nnint128_lock.h@).
--
-- Transactions in one block may add to and subtract from the same integer
-- concurrently, as long as no subset of them committing could take the
-- value below zero or past the top of the range.  The lock therefore hands
-- out /capacity/: each transaction reserves the largest increase and the
-- largest decrease it may cause, and a reservation is refused once the
-- remaining capacity cannot cover it.
module Hogdb.ItemLock.NNInt128
  ( -- * Delta bounds
    DeltaBounds
  , newDeltaBounds
  , tryReserveDelta
  , boundsDelta
  , applyCommittedRefund
  , boundsAddCapacity
  , boundsSubCapacity
    -- * The lock
  , NNInt128Lock
  , newNNInt128Lock
  , tryAtomicChangeLock
  , commitChange
  , stageCommittedChanges
  , storageCostOfCommittedValue
  , isCommittedValueInBounds
  , baseAndDelta
  , addCapacity
  , subCapacity
  ) where

import Control.Monad (when)
import Data.IORef
import Hogd.Base.Int128
import Hogd.Base.Panic
import Hogd.Protocol (pattern DbConflictCode'BoundsExceeded, pattern DbConflictCode'ValueMismatch)
import Hogdb.ChangeSet (Writer)
import Hogdb.ChangeSet qualified as ChangeSet
import Hogdb.ItemChange
import Hogdb.ItemLock.Context
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.StorageCost qualified as Cost
import Hogdb.Store (kNNInt128, makeContractDataKey)
import Hogdb.Types (isAddressBalance)
import Hogdb.XdrUtil (int128ToXdrBytes)

-- | The committed delta of an item and the capacity left for reservations:
-- how much may still be added before the value overflows, and how much may
-- still be subtracted before it goes negative.
data DeltaBounds = DeltaBounds
  { dbDelta :: !(IORef Int128)
  , dbAdd :: !(IORef Word128)
  , dbSub :: !(IORef Int128)
  }

newDeltaBounds :: Int128 -> IO DeltaBounds
newDeltaBounds base =
  DeltaBounds
    <$> newIORef 0
    -- INT128_MAX - base, in unsigned arithmetic: a negative base leaves more
    -- than INT128_MAX of room.
    <*> newIORef (int128ToWord128 int128Max - int128ToWord128 base)
    <*> newIORef (if base <= 0 then 0 else base)

boundsDelta :: DeltaBounds -> IO Int128
boundsDelta = readIORef . dbDelta

boundsAddCapacity :: DeltaBounds -> IO Word128
boundsAddCapacity = readIORef . dbAdd

boundsSubCapacity :: DeltaBounds -> IO Int128
boundsSubCapacity = readIORef . dbSub

-- | Add to the committed delta without touching the capacity counters.  A
-- refund is not a reservation and must not consume add-capacity, which can
-- be exhausted near INT128_MAX; the caller guarantees the resulting value
-- stays in range.
applyCommittedRefund :: DeltaBounds -> Int128 -> IO ()
applyCommittedRefund b amount = modifyIORef' (dbDelta b) (+ amount)

-- | Replace a transaction's reservation (its delta and its add/sub bounds
-- before) with a new one (after).  Returns 'False', changing nothing, when
-- the remaining capacity cannot cover the growth.
tryReserveDelta :: DeltaBounds -> Int128 -> Int128 -> Int128 -> Int128 -> Int128 -> Int128 -> IO Bool
tryReserveDelta b deltaBefore deltaAfter addBefore addAfter subBefore subAfter = do
  let addDelta = addAfter - addBefore
      subDelta = subAfter - subBefore
      deltaDelta = deltaAfter - deltaBefore
      addLock = max addDelta 0
      subLock = min subDelta 0
      addRelease = min addDelta 0
      subRelease = max subDelta 0
  currentAdd <- readIORef (dbAdd b)
  if addLock /= 0 && currentAdd < int128ToWord128 addLock
    then pure False
    else do
      currentSub <- readIORef (dbSub b)
      if subLock /= 0 && currentSub + subLock < 0
        then pure False
        else do
          when (addLock /= 0) $ writeIORef (dbAdd b) (currentAdd - int128ToWord128 addLock)
          when (subLock /= 0) $ writeIORef (dbSub b) (currentSub + subLock)
          when (deltaDelta /= 0) $ modifyIORef' (dbDelta b) (+ deltaDelta)
          when (addRelease /= 0) $ modifyIORef' (dbAdd b) (+ int128ToWord128 (negate addRelease))
          when (subRelease /= 0) $ modifyIORef' (dbSub b) (+ subRelease)
          pure True

data NNInt128Lock = NNInt128Lock
  { nlBase :: !Int128
  , nlBounds :: !DeltaBounds
  }

newNNInt128Lock :: Int128 -> IO NNInt128Lock
newNNInt128Lock base = NNInt128Lock base <$> newDeltaBounds base

storageCostOfCommittedValue :: StorageCostModel -> Int128
storageCostOfCommittedValue = Cost.nnintCost

-- | On success, an upper bound on the storage cost of committing @after@.
-- Changes nothing on failure.
tryAtomicChangeLock :: NNInt128Lock -> Maybe NNInt128 -> Maybe NNInt128 -> LockContext -> IO (HogDbStatus Int128)
tryAtomicChangeLock l before after ctx
  | Just a <- after, nnBase a /= nlBase l = conflict ctx DbConflictCode'ValueMismatch
  | otherwise = do
      let part f = maybe 0 f
      ok <-
        tryReserveDelta
          (nlBounds l)
          (part nnDelta before)
          (part nnDelta after)
          (part nnPlus before)
          (part nnPlus after)
          (part nnMinus before)
          (part nnMinus after)
      if ok
        then pure (Right (storageCostOfCommittedValue ctx.costModel))
        else conflict ctx DbConflictCode'BoundsExceeded

-- | The storage this commit is responsible for locking, relative to what
-- was committed before it: the first commit pays for the item (less what
-- the snapshot already paid), later ones pay nothing.
commitChange :: Bool -> Int128 -> LockContext -> Int128
commitChange didFinalize snapshotCost ctx
  | didFinalize = storageCostOfCommittedValue ctx.costModel - snapshotCost
  | otherwise = 0

-- | A committed value may be negative only if the base already was, and
-- then no lower than the base.
isCommittedValueInBounds :: Int128 -> Int128 -> Bool
isCommittedValueInBounds base delta = wrappingAdd base delta >= min base 0

stageCommittedChanges :: NNInt128Lock -> LockContext -> Writer -> IO (HogDbStatus ())
stageCommittedChanges l ctx w = do
  check (not (isAddressBalance ctx.key)) "an NNInt128Lock never guards a balance"
  delta <- boundsDelta (nlBounds l)
  check (isCommittedValueInBounds (nlBase l) delta) "is_committed_value_in_bounds(base_, delta)"
  ChangeSet.put w (makeContractDataKey ctx.key) kNNInt128 (int128ToXdrBytes (wrappingAdd (nlBase l) delta))
  pure (Right ())

-- | Only meaningful once every transaction in the block is done.
baseAndDelta :: NNInt128Lock -> IO (Int128, Int128)
baseAndDelta l = (,) (nlBase l) <$> boundsDelta (nlBounds l)

-- | For tests.
addCapacity :: NNInt128Lock -> IO Word128
addCapacity = boundsAddCapacity . nlBounds

-- | For tests.
subCapacity :: NNInt128Lock -> IO Int128
subCapacity = boundsSubCapacity . nlBounds
