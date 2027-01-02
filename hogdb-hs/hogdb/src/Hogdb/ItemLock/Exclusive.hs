-- | The exclusive lock (@item_lock/exclusive_lock.h@).
--
-- An item is held exclusively when one transaction has made changes to it
-- that cannot share a reservation (a write of one type after a write of
-- another, say).  This state never reaches the database: before the
-- transaction ends, a release or a commit turns it back into one of the
-- typed locks.  All the exclusive lock itself does is price the change.
module Hogdb.ItemLock.Exclusive
  ( tryAtomicChangeLock
  ) where

import Data.ByteString qualified as BS
import Data.Map.Strict qualified as M
import Data.Vector qualified as V
import Hogd.Base.Int128
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.ItemChange
import Hogdb.ItemLock.Context
import Hogdb.ItemLock.RetrocausalQueue qualified as RetrocausalQueue
import Hogdb.Status
import Hogdb.StorageCost qualified as Cost

-- | The cost of storing the change.  It fails only where the typed lock's
-- admission would fail too (an invalid queue delta, a duplicate signer), so
-- that a transaction is refused when it reserves rather than when it
-- commits.
tryAtomicChangeLock :: ItemChange -> LockContext -> IO (HogDbStatus Int128)
tryAtomicChangeLock after ctx = case changePayload after of
  PBytes b -> pure (Right (Cost.bytestringCost ctx.costModel (BS.length b)))
  PNNInt128 _ -> pure (Right (Cost.nnintCost ctx.costModel))
  PDeletion -> pure (Right 0)
  PDeployedContract d -> pure (Right (Cost.deploymentCost ctx.costModel (deployedContractHash d)))
  PAuthData item
    -- Refused here, at reservation: the typed admission that commit runs
    -- comes after the transaction's balance changes are committed, and a
    -- conflict there would poison the block.
    | authIntroducesDuplicateSigner item -> conflict ctx DbConflictCode'DuplicateSigner
    -- A change that leaves no row reserves nothing.
    | not (authWritesRow item) -> pure (Right 0)
    | otherwise -> pure (Right (Cost.authDataCost ctx.costModel (authCountActiveKeys item)))
  PRetrocausalQueue inner -> do
    -- Validation and the count of consumed entries are the typed lock's.
    lock <- RetrocausalQueue.newRetrocausalQueueLock
    RetrocausalQueue.tryAtomicChangeLock lock Nothing (Just inner) ctx >>= \case
      Left e -> pure (Left e)
      Right cost
        -- A change that is exclusive only because it was narrowed reserves
        -- the shared-lock price: a validator takes a shared lock for the
        -- same change and has to afford it.  Only a permanently exclusive
        -- change, which no other transaction can join, gets the tight
        -- price below.
        | not (isPermanentExclusive after) -> pure (Right cost)
        | not (consumedAreOwn inner) -> pure (Left EInvalidExecutorBehavior)
        | otherwise ->
            RetrocausalQueue.getMeta lock Nothing >>= \case
              Left _ -> panicIO "CHECK failed: the queue's metadata was loaded by admission"
              Right meta -> do
                consumedPast <- rcqConsumedPastEntries inner
                let live = toInteger meta.live_entries
                    added = toInteger (V.length (rcqDelta inner).insert.added_entries)
                    consumed = toInteger consumedPast + toInteger (V.length (rcqCurrentBlockConsumed inner))
                    total = live + added - consumed
                pure $
                  if
                      | consumed > live + added -> Left EInvalidExecutorBehavior
                      | total == 0 -> Right 0
                      | otherwise -> Right (Cost.retrocausalQueueCost ctx.costModel total)
  PBalance _ -> unimplemented
  PNewContract _ -> unimplemented
  PReplayCache _ -> unimplemented
  -- Never exclusive: the request refuses the flag, and an outbox key only
  -- ever sees outbox changes.
  POutbox _ -> unimplemented
  PNone -> unimplemented
  where
    unimplemented = panicIO "unimplemented"
    -- With the item held exclusively there is no concurrency, so every
    -- current-block entry the change consumes must be one it added itself:
    -- the consumed entries form a sub-multiset of the added ones.
    consumedAreOwn inner =
      let count = M.fromListWith (+) . map (\e -> (e, 1 :: Int)) . V.toList
          added = count (rcqDelta inner).insert.added_entries
          consumed = count (rcqCurrentBlockConsumed inner)
       in M.isSubmapOfBy (<=) consumed added
