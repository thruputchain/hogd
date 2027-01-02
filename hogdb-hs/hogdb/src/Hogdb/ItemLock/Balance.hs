-- | The lock for an address's native-token balance
-- (@item_lock/balance_lock.h@).
--
-- A balance is a nonnegative integer with no "set": transactions only add
-- and subtract, so all of them can share the lock as long as the debits a
-- block reserves never exceed the balance the block started from.
module Hogdb.ItemLock.Balance
  ( BalanceLock
  , newBalanceLock
  , tryAtomicChangeLock
  , commitChange
  , admitFirstCommittedCredit
  , addCommittedCredit
  , stageCommittedChanges
  , storageCostOfCommittedValue
  , buildResult
  , committedDelta
  , rawDelta
  , addCapacity
  , subCapacity
  ) where

import Data.Maybe (fromMaybe, isNothing)
import Data.Vector qualified as V
import Hogd.Base.Int128
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.ChangeSet (Writer)
import Hogdb.ChangeSet qualified as ChangeSet
import Hogdb.Dao (nativeTokenAgeValue)
import Hogdb.ItemChange
import Hogdb.ItemLock.Context
import Hogdb.ItemLock.NNInt128 (DeltaBounds, applyCommittedRefund, boundsAddCapacity, boundsDelta, boundsSubCapacity, newDeltaBounds, tryReserveDelta)
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.StorageCost qualified as Cost
import Hogdb.Store (Prefix (..), kNNInt128, makeAddressKey)
import Hogdb.Types
import Hogdb.XdrUtil (int128ToXdrBytes, word128ToXdr)

data BalanceLock = BalanceLock
  { blSnapshot :: !(Maybe Int128)
    -- ^ The balance when the block started; 'Nothing' if the address had
    -- none.
  , blBounds :: !DeltaBounds
  }

-- | A present snapshot is a real, nonnegative balance.  Passing a negative
-- one (such as a missing-balance sentinel) would be taken as the base of
-- the bounds and grant nearly unlimited add capacity.
newBalanceLock :: Maybe Int128 -> IO BalanceLock
newBalanceLock snapshot = BalanceLock snapshot <$> newDeltaBounds (fromMaybe 0 snapshot)

storageCostOfCommittedValue :: StorageCostModel -> Int128
storageCostOfCommittedValue = Cost.balanceCost

tryAtomicChangeLock :: BalanceLock -> Maybe Balance -> Maybe Balance -> LockContext -> IO (HogDbStatus Int128)
tryAtomicChangeLock l before after ctx
  -- A balance that does not exist yet pays for its own row out of the first
  -- credit, so that credit must cover the row's cost.  (Not when after is
  -- absent: that undoes a change.)
  | isNothing (blSnapshot l)
  , Just a <- after
  , balanceDelta a < storageCostOfCommittedValue ctx.costModel =
      conflict ctx DbConflictCode'InsufficientFunds
  -- The committed value, snapshot plus delta, must stay within
  -- [0, INT128_MAX].  Checking it here also keeps the delta arithmetic of
  -- the bounds from overflowing: balance deltas are otherwise unbounded,
  -- because narrowing a balance checks nothing against a base.
  | committedOverflow = conflict ctx DbConflictCode'Overflow
  | committed < 0 = conflict ctx DbConflictCode'InsufficientFunds
  | otherwise = do
      ok <-
        tryReserveDelta
          (blBounds l)
          (part balanceDelta before)
          deltaAfter
          (part balancePlus before)
          (part balancePlus after)
          (part balanceMinus before)
          (part balanceMinus after)
      -- A reservation fails when this block's debits exhaust the balance the
      -- block started with (add capacity cannot run out under the supply
      -- bound), so it is a shortage of funds.
      if ok then pure (Right 0) else conflict ctx DbConflictCode'InsufficientFunds
  where
    part f = maybe 0 f
    deltaAfter = part balanceDelta after
    (committed, committedOverflow) = overflowingAdd (fromMaybe 0 (blSnapshot l)) deltaAfter

-- | Other locks return here the storage a commit locks; a balance accounts
-- for its own row internally ('buildResult').
commitChange :: Int128
commitChange = 0

-- | Whether a credit may be the first change to commit on this balance
-- without having reserved anything.  Decided by the snapshot alone, not by
-- what transactions hold on the lock: the snapshot balance with the credit
-- must stay within INT128_MAX.
admitFirstCommittedCredit :: BalanceLock -> Int128 -> LockContext -> IO (HogDbStatus ())
admitFirstCommittedCredit l delta ctx = do
  check (delta > 0) "a balance credit is positive"
  if snd (overflowingAdd (fromMaybe 0 (blSnapshot l)) delta)
    then conflict ctx DbConflictCode'Overflow
    else pure (Right ())

-- | Credit a storage refund to the committed balance.  It bypasses the
-- capacity counters: a refund reserves nothing, and the total supply bound
-- (which includes storage-locked funds) keeps any one balance plus the
-- storage it reclaims within range.
addCommittedCredit :: BalanceLock -> Int128 -> IO ()
addCommittedCredit l delta = do
  check (delta > 0) "a balance credit is positive"
  applyCommittedRefund (blBounds l) delta

-- | The value this block commits to the database: snapshot plus delta, less
-- the cost of the balance row itself when the block creates it.
buildResult :: BalanceLock -> LockContext -> IO Int128
buildResult l ctx = do
  delta <- boundsDelta (blBounds l)
  let (value, overflow) = overflowingAdd (fromMaybe 0 (blSnapshot l)) delta
  check (not overflow) "a committed balance does not overflow"
  case blSnapshot l of
    Just _ -> pure value
    Nothing -> do
      let net = value - storageCostOfCommittedValue ctx.costModel
      check (net >= 0) "a new balance covers the cost of its row"
      pure net

-- | The net change to the committed balance: what the scheduler is told.
-- For a new balance this is the raw delta less the row's cost.
committedDelta :: BalanceLock -> LockContext -> IO Int128
committedDelta l ctx = subtract (fromMaybe 0 (blSnapshot l)) <$> buildResult l ctx

rawDelta :: BalanceLock -> IO Int128
rawDelta = boundsDelta . blBounds

stageCommittedChanges :: BalanceLock -> LockContext -> Writer -> IO (HogDbStatus ())
stageCommittedChanges l ctx w = do
  check (isAddressBalance ctx.key) "a BalanceLock guards a balance key"
  value <- buildResult l ctx
  check (value >= 0) "a committed balance is nonnegative"
  let addr = itemKeyAddress ctx.key
  -- A balance created in this block gets a native-token-age row.  (It is
  -- not blockchain state, so it stays out of the state hash.)  Every group
  -- starts at zero tokens: the scheduler adds the transferred amount to the
  -- "received" group when it hears of the transfer, and counting it here
  -- too would double it.
  case blSnapshot l of
    Just _ -> pure ()
    Nothing -> do
      let zero = word128ToXdr 0
          age =
            NativeTokenAge
              { address = toContractAddress ctx.key
              , num_native_tokens = V.replicate kNativeTokenAgeNumGroups zero
              , average_ages = V.replicate kNativeTokenAgeNumGroups 0
              }
      ChangeSet.put w (makeAddressKey addr PrefixNativeTokenAge) 0 (nativeTokenAgeValue age)
  ChangeSet.put w (makeAddressKey addr PrefixBalance) kNNInt128 (int128ToXdrBytes value)
  pure (Right ())

-- | For tests.
addCapacity :: BalanceLock -> IO Word128
addCapacity = boundsAddCapacity . blBounds

-- | For tests.
subCapacity :: BalanceLock -> IO Int128
subCapacity = boundsSubCapacity . blBounds
