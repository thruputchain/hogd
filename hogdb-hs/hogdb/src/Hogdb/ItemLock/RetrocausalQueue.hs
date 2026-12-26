-- | The lock for a retrocausal queue (@item_lock/retrocausal_queue_lock.h@).
--
-- A retrocausal queue is a multi-producer, single-consumer queue.  Entries
-- are stored in blocks, one per chain block that inserted; a metadata row
-- records how far the queue has been consumed, the newest block, and the
-- number of live entries.  Within one chain block any number of
-- transactions may insert, at most one may consume, and the consumer may
-- consume entries inserted in the same chain block ("current-block"
-- entries) -- including, for a validator replaying a proposal, entries
-- whose inserter has not committed yet.  The lock admits such deltas
-- optimistically and verifies at block close that every entry consumed or
-- observed was in fact inserted.
module Hogdb.ItemLock.RetrocausalQueue
  ( RetrocausalQueueLock
  , newRetrocausalQueueLock
  , tryAtomicChangeLock
  , commitChange
  , stageCommittedChanges
  , getConcurrentEntry
  , getMeta
  , claimsConsumer
  , liveBlockCount
  , cleanupOnDeletion
  ) where

import Control.Monad
import Data.Foldable (toList)
import Data.IORef
import Data.List (sort)
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as M
import Data.Maybe (isJust)
import Data.Sequence (Seq)
import Data.Sequence qualified as Seq
import Data.Vector qualified as V
import Hogd.Base.Int128
import Hogd.Base.Log
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.ChangeSet (Writer)
import Hogdb.ChangeSet qualified as ChangeSet
import Hogdb.Dao
import Hogdb.ItemChange
import Hogdb.ItemLock.Context
import Hogdb.Status
import Hogdb.StorageCost qualified as Cost
import Hogdb.Store (kRetrocausalQueue, makeContractDataKey, makeRetrocausalQueueBlockKey)

-- | Per-entry counts across the block's committed transactions.  Inserts
-- and consumes are summed; @observes@ is the largest demand any single
-- transaction made of the entry (its consumes plus its observations: a
-- consumed entry cannot also cover an observation in the same
-- transaction).  At block close every entry must have been inserted at
-- least as often as it was consumed, and as often as it was demanded.
data EntryTracking = EntryTracking
  { etInserts :: !Word32
  , etConsumes :: !Word32
  , etObserves :: !Word32
  }

data RetrocausalQueueLock = RetrocausalQueueLock
  { rlMeta :: !(IORef (Maybe RetrocausalQueueMetadata))
    -- ^ The queue's metadata when the block started, loaded on first use.
  , rlBaseWasDifferentType :: !(IORef Bool)
    -- ^ The key held an item of another type when the block started (for
    -- example a bytestring), so staging must remove that item even though
    -- there was no queue.
  , rlConsumed :: !(IORef Bool)
    -- ^ Some transaction holds the block's single consumer slot.
  , rlReservedEntries :: !(IORef Word64)
    -- ^ Inserts reserved by transactions of this block, against the limit
    -- on entries per queue block.
  , rlAddedEntries :: !(IORef (Seq QueueEntry))
  , rlConsumeDelta :: !(IORef (Maybe RetrocausalQueueConsumeDelta))
  , rlElementCountDelta :: !(IORef Int64)
    -- ^ The change in the queue's entry count over the committed deltas.
  , rlHasCommitted :: !(IORef Bool)
  , rlEntryTracking :: !(IORef (Map QueueEntry EntryTracking))
  }

newRetrocausalQueueLock :: IO RetrocausalQueueLock
newRetrocausalQueueLock =
  RetrocausalQueueLock
    <$> newIORef Nothing
    <*> newIORef False
    <*> newIORef False
    <*> newIORef 0
    <*> newIORef Seq.empty
    <*> newIORef Nothing
    <*> newIORef 0
    <*> newIORef False
    <*> newIORef M.empty

zeroMetadata :: RetrocausalQueueMetadata
zeroMetadata =
  RetrocausalQueueMetadata
    { consume_state = RetrocausalQueuePastBlockConsumeDelta {max_fully_consumed_block_number = 0, partial_consumed_number = 0}
    , max_live_block_num = 0
    , live_entries = 0
    }

-- | The block-start metadata.  The first call needs a context to read it;
-- a missing row, or a row of another type, reads as an empty queue.
getMeta :: RetrocausalQueueLock -> Maybe LockContext -> IO (HogDbStatus RetrocausalQueueMetadata)
getMeta l mctx =
  readIORef (rlMeta l) >>= \case
    Just meta -> pure (Right meta)
    Nothing -> case mctx of
      Nothing -> panicIO "CHECK failed: retrocausal queue metadata is loaded before it is used without a context"
      Just ctx ->
        readRetrocausalQueueMetadata ctx.dao ctx.key >>= \case
          Right meta -> Right meta <$ writeIORef (rlMeta l) (Just meta)
          Left e
            | e == ENotFound || e == ETypeMismatch -> do
                trace ("RCQ metadata not found for " ++ show ctx.key ++ "; creating new zero metadata.")
                when (e == ETypeMismatch) $ writeIORef (rlBaseWasDifferentType l) True
                Right zeroMetadata <$ writeIORef (rlMeta l) (Just zeroMetadata)
            | otherwise -> pure (Left e)

-- | Whether a change makes its transaction the block's consumer: it holds
-- the slot once it has consumed, and a replace consumes the committed
-- queue, so even a bare replace takes the slot whenever that queue still
-- has live entries.
claimsConsumer :: RetrocausalQueueIt -> RetrocausalQueueMetadata -> Bool
claimsConsumer change meta =
  rcqHoldsConsumerSlot change
    || case (rcqDelta change).consume of
      RetrocausalQueueConsume'kRcqReplace -> meta.live_entries > 0
      _ -> False

liveBlockCount :: RetrocausalQueueMetadata -> Word64
liveBlockCount meta = meta.max_live_block_num - meta.consume_state.max_fully_consumed_block_number

-- The past-block position a replace resolves to: past every entry of the
-- committed queue.
replacedPastConsume :: RetrocausalQueueMetadata -> RetrocausalQueuePastBlockConsumeDelta
replacedPastConsume meta
  | meta.live_entries == 0 = meta.consume_state
  | otherwise =
      RetrocausalQueuePastBlockConsumeDelta
        { max_fully_consumed_block_number = meta.max_live_block_num
        , partial_consumed_number = 0
        }

-- | Admit, modify (both changes given) or release (@after@ absent) a
-- transaction's delta.  A failed call leaves the lock as it was.
tryAtomicChangeLock :: RetrocausalQueueLock -> Maybe RetrocausalQueueIt -> Maybe RetrocausalQueueIt -> LockContext -> IO (HogDbStatus Int128)
tryAtomicChangeLock l before mafter ctx =
  getMeta l (Just ctx) >>= \case
    Left e -> pure (Left e)
    Right meta -> case mafter of
      Nothing -> release meta
      Just after -> do
        undo <- newIORef []
        r <- admit meta after (\act -> modifyIORef' undo (act :))
        case r of
          Right _ -> pure ()
          -- Most recent first, as a scope unwinds.
          Left _ -> sequence_ =<< readIORef undo
        pure r
  where
    release meta = case before of
      Nothing -> panicIO "CHECK failed: releasing a queue lock needs the change that holds it"
      Just b -> do
        when (claimsConsumer b meta) $ writeIORef (rlConsumed l) False
        let unreserve = fromIntegral (rcqMaxInsertCount b)
        when (unreserve > 0) $ modifyIORef' (rlReservedEntries l) (subtract unreserve)
        pure (Right (Cost.retrocausalQueueCost ctx.costModel (toInteger meta.live_entries)))

    admit :: RetrocausalQueueMetadata -> RetrocausalQueueIt -> (IO () -> IO ()) -> IO (HogDbStatus Int128)
    admit meta after onFailure = do
      let delta = rcqDelta after
          alreadyConsumer = maybe False (`claimsConsumer` meta) before
      consumed <- readIORef (rlConsumed l)
      let claims = claimsConsumer after meta
      if claims && consumed && not alreadyConsumer
        then -- Another transaction of this block consumes already; a second
        -- consumer would break the queue's single-consumer semantics.
          conflict ctx DbConflictCode'QueueConsumer
        else do
          if claims
            then unless alreadyConsumer $ do
              writeIORef (rlConsumed l) True
              onFailure (writeIORef (rlConsumed l) False)
            else when alreadyConsumer $ do
              -- The update dropped the consume.  Only a rollback gets here,
              -- and nothing after this point fails for one; the undo keeps
              -- the rule that every mutation is undone on failure.
              writeIORef (rlConsumed l) False
              onFailure (writeIORef (rlConsumed l) True)
          -- The executor never consumes from a block not yet inserted to.
          check
            (meta.max_live_block_num >= meta.consume_state.max_fully_consumed_block_number)
            "max_live_block_num >= max_fully_consumed_block_number"
          reserveThenPrice meta after delta onFailure

    reserveThenPrice :: RetrocausalQueueMetadata -> RetrocausalQueueIt -> RetrocausalQueueDelta -> (IO () -> IO ()) -> IO (HogDbStatus Int128)
    reserveThenPrice meta after delta onFailure = do
      -- Reserve room in the queue block this chain block will produce.
      let newCount = fromIntegral (rcqMaxInsertCount after) :: Word64
          previousCount = maybe 0 (fromIntegral . rcqMaxInsertCount) before :: Word64
      reserved <-
        if
            | newCount > previousCount ->
                -- No inserts once the committed queue has reached its size
                -- bound.  The block-start size decides, which keeps the
                -- outcome the same for every interleaving of this block's
                -- transactions.
                if meta.live_entries >= kMaxRetrocausalQueueLiveEntries
                  then conflict ctx DbConflictCode'CapacityExceeded
                  else do
                    let additional = newCount - previousCount
                    reservedBefore <- readIORef (rlReservedEntries l)
                    writeIORef (rlReservedEntries l) (reservedBefore + additional)
                    onFailure (modifyIORef' (rlReservedEntries l) (subtract additional))
                    if reservedBefore + additional > kRetrocausalQueueBlockEntriesMaxLen
                      then conflict ctx DbConflictCode'CapacityExceeded
                      else pure (Right ())
            | newCount < previousCount -> do
                -- A rollback returns entries it no longer needs.  The
                -- validation below re-reads block sizes from the live
                -- database and can still fail if a sibling chain block
                -- committed and pruned them; that sibling invalidated this
                -- block first, so the failure only ever hits a doomed
                -- block, and the block layer reports it as stale.
                let unreserve = previousCount - newCount
                modifyIORef' (rlReservedEntries l) (subtract unreserve)
                onFailure (modifyIORef' (rlReservedEntries l) (+ unreserve))
                pure (Right ())
            | otherwise -> pure (Right ())
      case reserved of
        Left e -> pure (Left e)
        Right () -> do
          counted <-
            if rcqIsReplace after
              then -- The executor replaced the key without reading the
              -- committed queue, so the database places the consume: past
              -- every committed entry.
                Right <$> setRcqConsumedPastEntries after meta.live_entries
              else case rcqConsume after of
                Nothing -> pure (Right ())
                Just consume ->
                  countPastConsumed meta consume.past_block_consume >>= \case
                    Left e -> pure (Left e)
                    Right n -> Right <$> setRcqConsumedPastEntries after n
          case counted of
            Left e -> pure (Left e)
            Right () -> do
              -- Reserve as if inserting into an empty queue.  The credit
              -- for entries of earlier blocks cannot be relied on: another
              -- transaction of this block may delete the item or change
              -- its type.  Entries this delta consumes from the current
              -- block reduce the count; past-block consumes do not (an
              -- empty queue has none).  Adding the snapshot cost makes the
              -- item lock's subtraction of it come out at exactly this
              -- standalone price; commit charges the true marginal cost
              -- and the excess is refunded.
              let inserted = V.length delta.insert.added_entries
                  currentConsumed = V.length (rcqCurrentBlockConsumed after)
                  net = max 0 (inserted - currentConsumed)
              pure (Right (Cost.retrocausalQueueCost ctx.costModel (toInteger net) + ctx.itemLockSnapshotCost))

    -- How many entries of earlier blocks a consume position takes, counted
    -- from the block-start position.  Commit must not consult the database,
    -- but this depends on the sizes of stored blocks, so it is worked out
    -- here.  Positions no honest executor could produce are refused.
    countPastConsumed :: RetrocausalQueueMetadata -> RetrocausalQueuePastBlockConsumeDelta -> IO (HogDbStatus Word64)
    countPastConsumed meta new
      -- Beyond the newest block: those blocks do not exist yet.
      | new.max_fully_consumed_block_number > meta.max_live_block_num = invalid
      -- Backwards: an executor only consumes forward from the snapshot.
      | new.max_fully_consumed_block_number < snapshot.max_fully_consumed_block_number = invalid
      -- With every live block consumed there is no next block to be
      -- partway into.
      | new.max_fully_consumed_block_number == meta.max_live_block_num && new.partial_consumed_number > 0 = invalid
      | new.max_fully_consumed_block_number == snapshot.max_fully_consumed_block_number =
          if
              | new.partial_consumed_number < snapshot.partial_consumed_number -> invalid
              | new.partial_consumed_number > snapshot.partial_consumed_number ->
                  -- The partial position must not exceed the block's size.
                  blockSize (snapshot.max_fully_consumed_block_number + 1) >>= \case
                    Left e -> pure (Left e)
                    Right size
                      | new.partial_consumed_number > size -> invalid
                      | otherwise -> pure (Right (new.partial_consumed_number - snapshot.partial_consumed_number))
              | otherwise -> pure (Right 0)
      | otherwise = do
          -- The rest of the block the snapshot was partway into, every
          -- block after it up to the new fully-consumed one, and the
          -- partial position in the block after that.
          let firstBlock = snapshot.max_fully_consumed_block_number + 1
          blockSize firstBlock >>= \case
            Left e -> pure (Left e)
            Right firstSize -> do
              let go acc b
                    | b > new.max_fully_consumed_block_number = pure (Right acc)
                    | otherwise =
                        blockSize b >>= \case
                          Left e -> pure (Left e)
                          Right size -> go (acc + size) (b + 1)
              fmap (+ new.partial_consumed_number)
                <$> go (firstSize - snapshot.partial_consumed_number) (firstBlock + 1)
      where
        snapshot = meta.consume_state
        invalid = pure (Left EInvalidExecutorBehavior)
        blockSize :: Word64 -> IO (HogDbStatus Word64)
        blockSize n = fmap (\(b :: RetrocausalQueueBlock) -> fromIntegral (V.length b.entries)) <$> readRetrocausalQueueBlock ctx.dao ctx.key n

-- | Fold a transaction's delta into the committed state of the queue and
-- return the change in storage cost.
commitChange :: RetrocausalQueueLock -> Int128 -> RetrocausalQueueIt -> LockContext -> IO Int128
commitChange l snapshotCost change ctx = do
  meta <-
    getMeta l Nothing >>= \case
      Right m -> pure m
      Left _ -> panicIO "CHECK failed: retrocausal queue metadata is loaded before a commit"
  consumedPast <- rcqConsumedPastEntries change
  -- Spell out the consume a replace leaves to the database, so that the
  -- rest of the lock sees an ordinary consume of the whole committed queue.
  let delta = rcqDelta change
      resolved :: Maybe RetrocausalQueueConsumeDelta
      resolved = case delta.consume of
        RetrocausalQueueConsume'kRcqConsume d -> Just d
        RetrocausalQueueConsume'kRcqReplaceConsume entries ->
          Just RetrocausalQueueConsumeDelta {past_block_consume = replacedPastConsume meta, current_block_consumed = entries}
        RetrocausalQueueConsume'kRcqReplace
          | meta.live_entries > 0 ->
              Just RetrocausalQueueConsumeDelta {past_block_consume = replacedPastConsume meta, current_block_consumed = V.empty}
        _ -> Nothing
      currentConsumed = maybe V.empty (\(d :: RetrocausalQueueConsumeDelta) -> d.current_block_consumed) resolved
      added = delta.insert.added_entries
      -- What this transaction demands of each entry: its observations plus
      -- its current-block consumes.
      demand = M.fromListWith (+) [(e, 1 :: Word32) | e <- V.toList delta.observed_concurrent_entries ++ V.toList currentConsumed]
      calculateCost = do
        countDelta <- readIORef (rlElementCountDelta l)
        -- A validator may commit a consumer before the inserter it consumes
        -- from, which takes the count below zero for a while.  Clamping
        -- can only make the "before" cost larger, so the charge stays
        -- within the reservation; the entry tracking checked at block
        -- close is what guards the data.
        let live = max 0 (fromIntegral meta.live_entries + countDelta)
        pure (Cost.retrocausalQueueCost ctx.costModel (toInteger live))
  -- The first commit on the lock replaces the snapshot item, so its cost
  -- starts from the snapshot's; later commits start from the queue's
  -- current cost, even if earlier ones only recorded observations.
  firstCommit <- not <$> readIORef (rlHasCommitted l)
  writeIORef (rlHasCommitted l) True
  costBefore <- if firstCommit then pure snapshotCost else calculateCost

  -- Give back the reservation the high-water mark held beyond the final
  -- insert count, and a consumer slot kept only for rollback.
  let excess = fromIntegral (rcqMaxInsertCount change) - fromIntegral (V.length added) :: Word64
  when (excess > 0) $ modifyIORef' (rlReservedEntries l) (subtract excess)
  when (rcqHoldsConsumerSlot change && not (isJust resolved)) $ writeIORef (rlConsumed l) False

  let bump f = M.alter (Just . f . maybe (EntryTracking 0 0 0) id)
  forM_ added $ \e -> modifyIORef' (rlEntryTracking l) (bump (\t -> t {etInserts = etInserts t + 1}) e)
  forM_ currentConsumed $ \e -> modifyIORef' (rlEntryTracking l) (bump (\t -> t {etConsumes = etConsumes t + 1}) e)
  forM_ (M.toList demand) $ \(e, n) -> modifyIORef' (rlEntryTracking l) (bump (\t -> t {etObserves = max (etObserves t) n}) e)

  modifyIORef' (rlAddedEntries l) (<> Seq.fromList (V.toList added))
  forM_ resolved $ \d -> do
    existing <- readIORef (rlConsumeDelta l)
    check (not (isJust existing)) "one consumer per block"
    writeIORef (rlConsumeDelta l) (Just d)

  let elementDelta = fromIntegral (V.length added) - fromIntegral consumedPast - fromIntegral (V.length currentConsumed) :: Int64
  modifyIORef' (rlElementCountDelta l) (+ elementDelta)
  costAfter <- calculateCost
  pure (costAfter - costBefore)

-- Whether some entry was consumed or observed more often than inserted.
hasUnmatchedEntries :: RetrocausalQueueLock -> IO Bool
hasUnmatchedEntries l = any unmatched . M.elems <$> readIORef (rlEntryTracking l)
  where
    unmatched t = etConsumes t > etInserts t || etObserves t > etInserts t

stageCommittedChanges :: RetrocausalQueueLock -> LockContext -> Writer -> IO (HogDbStatus ())
stageCommittedChanges l ctx w = do
  -- A violation here means a dishonest proposer.  It is reported before
  -- anything is staged, so the block can be rejected cleanly.
  unmatched <- hasUnmatchedEntries l
  if unmatched
    then pure (Left EInvalidExecutorBehavior)
    else
      getMeta l (Just ctx) >>= \case
        Left _ -> panicIO "CHECK failed: retrocausal queue metadata is available at block close"
        Right base -> do
          consumeDelta <- readIORef (rlConsumeDelta l)
          added <- toList <$> readIORef (rlAddedEntries l)
          countDelta <- readIORef (rlElementCountDelta l)
          -- Prune the blocks the consume has moved past.
          consumeState <- case consumeDelta of
            Nothing -> pure base.consume_state
            Just d -> do
              let from = base.consume_state.max_fully_consumed_block_number
                  to = d.past_block_consume.max_fully_consumed_block_number
              when (from < to) $
                forM_ (blockRange (from + 1) to) $ \b ->
                  ChangeSet.remove w (makeRetrocausalQueueBlockKey ctx.key b)
              pure d.past_block_consume
          -- The new block holds the inserted entries the consumer did not
          -- take, sorted.  Consumed entries are cancelled by value, one
          -- inserted copy per consumed copy: the consumer need not have
          -- taken them from the front.
          let consumed = maybe [] (\d -> V.toList d.current_block_consumed) consumeDelta
              remaining = cancel (sort added) (sort consumed)
              newBlockNumber = base.max_live_block_num + 1
          unless (null remaining) $
            ChangeSet.put
              w
              (makeRetrocausalQueueBlockKey ctx.key newBlockNumber)
              0
              (encode RetrocausalQueueBlock {entries = V.fromList remaining, block_number = newBlockNumber})
          let maxLive = if null remaining then base.max_live_block_num else newBlockNumber
              newLive = fromIntegral base.live_entries + countDelta :: Int64
              metaKey = makeContractDataKey ctx.key
          if newLive < 0
            then pure (Left EInvalidExecutorBehavior)
            else do
              baseWasDifferentType <- readIORef (rlBaseWasDifferentType l)
              if
                  | newLive > 0 ->
                      ChangeSet.put w metaKey kRetrocausalQueue $
                        encode
                          RetrocausalQueueMetadata
                            { consume_state = consumeState
                            , max_live_block_num = maxLive
                            , live_entries = fromIntegral newLive
                            }
                  -- A queue that existed and is now empty: drop the blocks
                  -- the consume did not already prune, and the metadata.
                  | base.live_entries > 0 -> do
                      forM_ (blockRange (consumeState.max_fully_consumed_block_number + 1) base.max_live_block_num) $ \b ->
                        ChangeSet.remove w (makeRetrocausalQueueBlockKey ctx.key b)
                      ChangeSet.remove w metaKey
                  -- The key held another type, deleted and replaced by a
                  -- queue within this block: the old item must go.
                  | baseWasDifferentType -> ChangeSet.remove w metaKey
                  | otherwise -> pure ()
              pure (Right ())
  where
    -- Remove one copy from the sorted first list for each element of the
    -- sorted second.  Block close has verified the second is a
    -- sub-multiset of the first.
    cancel xs [] = xs
    cancel (x : xs) cs@(c : cs')
      | x < c = x : cancel xs cs
      | x == c = cancel xs cs'
      | otherwise = panic "CHECK failed: a consumed queue entry has a matching insert"
    cancel [] (_ : _) = panic "CHECK failed: a consumed queue entry has a matching insert"

blockRange :: Word64 -> Word64 -> [Word64]
blockRange from to
  | from > to = []
  | otherwise = from : if from == to then [] else blockRange (from + 1) to

-- | The entry a transaction of this block inserted at an index, if there
-- is one.
getConcurrentEntry :: RetrocausalQueueLock -> Word32 -> IO (Maybe QueueEntry)
getConcurrentEntry l index = Seq.lookup (fromIntegral index) <$> readIORef (rlAddedEntries l)

-- | Stage the removal of a queue's storage: its unconsumed blocks and,
-- unless the caller is about to overwrite it with an item of another type,
-- its metadata.
cleanupOnDeletion :: LockContext -> Writer -> Bool -> IO (HogDbStatus ())
cleanupOnDeletion ctx w keepMetadata =
  readRetrocausalQueueMetadata ctx.dao ctx.key >>= \case
    -- Deleting a queue that does not exist does nothing.
    Left ENotFound -> pure (Right ())
    Left e -> pure (Left e)
    Right meta -> do
      forM_ (blockRange (meta.consume_state.max_fully_consumed_block_number + 1) meta.max_live_block_num) $ \b ->
        ChangeSet.remove w (makeRetrocausalQueueBlockKey ctx.key b)
      unless keepMetadata $ ChangeSet.remove w (makeContractDataKey ctx.key)
      pure (Right ())
