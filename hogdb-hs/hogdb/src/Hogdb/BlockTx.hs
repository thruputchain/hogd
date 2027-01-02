-- | Transaction handling at the granularity of a block
-- (@hog_db/block_tx.h@).
--
-- A 'BlockTx' holds the changes a block makes relative to the committed
-- state: one 'ItemLock' per item any of its transactions touched.  Several
-- blocks can be open at once, but only one of them commits; committing one
-- invalidates its siblings, which then answer 'EStaleBlock'.
--
-- The life of a block: transactions 'lock' items and 'commitChange' them;
-- 'close' stages every finalized lock into a 'ChangeSet' and yields the state
-- hash the block would produce; 'commit' applies the change set to the
-- database and hands the block's auth changes and balance deltas to the
-- background publisher.
module Hogdb.BlockTx
  ( BlockTx
  , CommitJob (..)
  , newBlockTx
  , getDao
  , getHeight
  , executionMode
  , blockParams
  , maxSavepointDepth
  , maxOutboxBlockMessages
  , invalidate
  , isInvalidated
  , poison
  , isPoisoned
  , LockResult (..)
  , lock
  , modifyLock
  , unlock
  , commitChange
  , releaseBalance
  , readNNInt128Base
  , readBalanceBase
  , getConcurrentRcqEntry
  , close
  , closeSkipHashForTesting
  , commit
  ) where

import Control.Exception (SomeException, try)
import Control.Monad
import Data.IORef
import Data.Vector qualified as V
import Hogd.Base.Int128
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.ChangeSet (ChangeSet)
import Hogdb.ChangeSet qualified as ChangeSet
import Hogdb.ConcurrentMap (ConcurrentMap)
import Hogdb.ConcurrentMap qualified as CMap
import Hogdb.Dao (Dao, ItemLockCacheData (..))
import Hogdb.Dao qualified as Dao
import Hogdb.ItemChange (ItemChange)
import Hogdb.ItemLock (FinalView (..), ItemLock)
import Hogdb.ItemLock qualified as ItemLock
import Hogdb.ItemLock.Context (LockContext (..))
import Hogdb.NetworkConfigParams (NetworkConfigParams)
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.Types
import Hogdb.XdrUtil (int128ToXdr)

-- | What a committed block leaves for the background publisher: its auth
-- data changes for the auth subscribers and its native-token balance deltas
-- for the scheduler, each as the parts the extracting threads produced.
data CommitJob = CommitJob
  { jobHeight :: !BlockHeight
  , jobKeyChanges :: [Vector KeyChange]
  , jobBalanceDeltas :: [Vector Delta]
  }

data BlockTx = BlockTx
  { btDao :: !Dao
  , btCostModel :: !StorageCostModel
  , btSubmit :: CommitJob -> IO ()
  , btHeight :: !BlockHeight
  , btMode :: !BlockExecutionMode
  , btParams :: !NetworkConfigParams
  , btBalanceLocks :: !(ConcurrentMap Address ItemLock)
  , btItemLocks :: !(ConcurrentMap ItemKey ItemLock)
  , btChangeSet :: !(IORef (Maybe ChangeSet))
  , btInvalidated :: !(IORef Bool)
  , btPoisoned :: !(IORef Bool)
  }

-- | A block at a height, in a mode, under the network parameters in force
-- for it.  The submit action receives the block's 'CommitJob' when it
-- commits.
newBlockTx :: Dao -> StorageCostModel -> (CommitJob -> IO ()) -> BlockHeight -> BlockExecutionMode -> NetworkConfigParams -> IO BlockTx
newBlockTx dao model submit height mode params =
  BlockTx dao model submit height mode params
    <$> CMap.new
    <*> CMap.new
    <*> newIORef Nothing
    <*> newIORef False
    <*> newIORef False

getDao :: BlockTx -> Dao
getDao = btDao

getHeight :: BlockTx -> BlockHeight
getHeight = btHeight

executionMode :: BlockTx -> BlockExecutionMode
executionMode = btMode

blockParams :: BlockTx -> NetworkConfigParams
blockParams = btParams

maxSavepointDepth :: BlockTx -> Word32
maxSavepointDepth = Params.maxSavepointDepth . btParams

-- | Outbound messages one sender may insert in this block.
maxOutboxBlockMessages :: BlockTx -> Word32
maxOutboxBlockMessages = Params.maxOutboundQueueBlockEntries . btParams

invalidate :: BlockTx -> IO ()
invalidate b = atomicWriteIORef (btInvalidated b) True

isInvalidated :: BlockTx -> IO Bool
isInvalidated = readIORef . btInvalidated

-- | Mark the block as unable to commit: one of its transactions failed
-- partway through committing.
poison :: BlockTx -> IO ()
poison b = atomicWriteIORef (btPoisoned b) True

isPoisoned :: BlockTx -> IO Bool
isPoisoned = readIORef . btPoisoned

lockContext :: BlockTx -> ItemKey -> Maybe (IORef (Maybe DbConflictCode)) -> LockContext
lockContext b key sink =
  LockContext
    { dao = btDao b
    , blockHeight = btHeight b
    , key = key
    , costModel = btCostModel b
    , params = btParams b
    , itemLockSnapshotCost = 0
    , conflictReason = sink
    }

-- The storage cost already charged for an item at the start of the block,
-- and what its lock should remember.  An item that does not exist costs
-- nothing.
snapshotCostAndCacheData :: BlockTx -> ItemKey -> IO (HogDbStatus (Int128, ItemLockCacheData))
snapshotCostAndCacheData b key =
  Dao.getChargedStorageCostAndCacheData (btDao b) key (btCostModel b) >>= \case
    Right s -> pure (Right s)
    -- Corrupt persisted state: fail-stop here, with the key, rather than
    -- after the executor round trip.
    Left ECorruption -> panicIO ("corrupt persisted state under key " ++ show key)
    Left ENotFound -> pure (Right (0, CacheNone))
    Left e -> pure (Left e)

-- A lock created on first use must never be built from an error: a failed
-- read must not come to stand for "the item does not exist".
newLockFor :: BlockTx -> ItemKey -> IO ItemLock
newLockFor b key =
  snapshotCostAndCacheData b key >>= \case
    Right s -> ItemLock.newItemLock s
    Left e -> panicIO ("failed to get snapshot cost: " ++ hogDbMessage e)

balanceLockFor :: BlockTx -> Address -> IO ItemLock
balanceLockFor b addr = CMap.getOrInsertWith (btBalanceLocks b) addr (newLockFor b (makeAddressBalanceItemKey addr))

data LockResult = LockResult
  { lockHandle :: !ItemLock
  , storageCost :: !Int128
  }

-- | Reserve the right to apply a change to an item.  On success, the amount
-- of storage tokens returned is at least what the change will need if it
-- commits (always zero for a balance), with the item's lock.
lock :: BlockTx -> ItemKey -> ItemChange -> Maybe (IORef (Maybe DbConflictCode)) -> IO (HogDbStatus LockResult)
lock b key change sink = do
  stale <- isInvalidated b
  if
    | stale -> pure (Left EStaleBlock)
    | btMode b == BlockExecutionMode'kBlockExecutionModeViewing -> pure (Left EInvalidExecutorBehavior)
    | isAddressBalance key -> do
        l <- balanceLockFor b (itemKeyAddress key)
        r <- ItemLock.tryAtomicChangeLock l Nothing (Just change) (lockContext b key sink)
        pure (LockResult l 0 <$ r)
    | otherwise -> do
        l <- CMap.getOrInsertWith (btItemLocks b) key (newLockFor b key)
        r <- ItemLock.tryAtomicChangeLock l Nothing (Just change) (lockContext b key sink)
        pure (LockResult l <$> r)

-- | Replace a change reserved with 'lock' by another.  This can still fail
-- if the new change conflicts.
modifyLock :: BlockTx -> ItemLock -> ItemKey -> ItemChange -> ItemChange -> Maybe (IORef (Maybe DbConflictCode)) -> IO (HogDbStatus Int128)
modifyLock b l key old new sink = do
  r <- ItemLock.tryAtomicChangeLock l (Just old) (Just new) (lockContext b key sink)
  if isAddressBalance key
    then pure (0 <$ r)
    else case r of
      Right _ -> pure r
      Left _ -> do
        -- A sibling that committed while this ran may have pruned rows the
        -- change re-reads (a queue consume's past blocks).  It invalidated
        -- this block first, so the failure is staleness, not a broken
        -- invariant.
        stale <- isInvalidated b
        pure (if stale then Left EStaleBlock else r)

-- | Give up a reserved change.
unlock :: BlockTx -> ItemLock -> ItemKey -> ItemChange -> IO ()
unlock b l key change = do
  r <- ItemLock.tryAtomicChangeLock l (Just change) Nothing (lockContext b key Nothing)
  case r of
    Right _ -> pure ()
    Left e -> panicIO ("CHECK failed: unlocking " ++ show key ++ " failed: " ++ hogDbMessage e)

-- | Mark a change as committed.  Returns the increase in committed storage
-- cost (zero for a balance).
commitChange :: BlockTx -> ItemLock -> ItemKey -> ItemChange -> IO (HogDbStatus Int128)
commitChange b l key change = do
  r <- ItemLock.commitChange l change (lockContext b key Nothing)
  if isAddressBalance key
    then pure (0 <$ r)
    else do
      -- An exclusive queue commit revalidates against the live database; a
      -- sibling that published in the meantime would make the committed cost
      -- exceed the reservation.  The sibling invalidates before it writes,
      -- so reject here and let the caller abandon the block.
      stale <- isInvalidated b
      pure (if stale then Left EStaleBlock else r)

-- | Credit a storage refund to an address's committed balance.  A refund is
-- not a reservation: it is not admitted against what other transactions hold
-- on the balance, even when it is the first change to commit on it.
releaseBalance :: BlockTx -> Address -> Int128 -> IO (HogDbStatus ())
releaseBalance b addr delta = do
  check (delta > 0) "released balance is positive"
  l <- balanceLockFor b addr
  r <- ItemLock.commitBalanceCredit l delta (lockContext b (makeAddressBalanceItemKey addr) Nothing)
  case r of
    Right () -> pure (Right ())
    Left e -> do
      -- A sibling may already have published this refund, so the duplicate
      -- credit can overflow.
      stale <- isInvalidated b
      if stale
        then pure (Left EStaleBlock)
        else panicIO ("CHECK failed: storage refund refused: " ++ hogDbMessage e)

-- | The value a nonnegative integer had at the start of the block; zero if
-- it did not exist or was of another type.
readNNInt128Base :: BlockTx -> ItemKey -> IO (HogDbStatus Int128)
readNNInt128Base b key = do
  stale <- isInvalidated b
  if stale
    then pure (Left EStaleBlock)
    else
      CMap.lookup (btItemLocks b) key >>= \case
        Just l -> pure (Right (baseOf l))
        Nothing
          | not (isContractData key) ->
              Dao.readNNInt128 (btDao b) key >>= \case
                Right v -> pure (Right v)
                Left ENotFound -> pure (Right 0)
                Left ETypeMismatch -> pure (Right 0)
                Left e -> pure (Left e)
          | otherwise ->
              snapshotCostAndCacheData b key >>= \case
                Left e -> pure (Left e)
                Right s -> Right . baseOf <$> CMap.getOrInsertWith (btItemLocks b) key (ItemLock.newItemLock s)
  where
    baseOf l = maybe 0 id (ItemLock.getCachedNNInt128Base l)

readBalanceBase :: BlockTx -> Address -> IO (HogDbStatus Int128)
readBalanceBase b addr = do
  stale <- isInvalidated b
  if stale
    then pure (Left EStaleBlock)
    else
      CMap.lookup (btBalanceLocks b) addr >>= \case
        Nothing -> Dao.readAddressBalance (btDao b) addr
        Just l -> pure (Right (maybe 0 id (ItemLock.getCachedNNInt128Base l)))

-- | An entry some transaction of this block inserted into a retrocausal
-- queue, by index; 'Nothing' past the end, or when the key has no lock (a
-- queue created in this very transaction has no concurrent entries).
getConcurrentRcqEntry :: BlockTx -> ItemKey -> Word32 -> IO (HogDbStatus (Maybe ByteString))
getConcurrentRcqEntry b key index =
  CMap.lookup (btItemLocks b) key >>= \case
    Nothing -> pure (Right Nothing)
    Just l -> Right <$> ItemLock.getConcurrentEntry l index

-- Stage every finalized lock.  The scans run in parallel, each worker
-- staging through a writer of its own.
stageLocks :: BlockTx -> ChangeSet -> IO (HogDbStatus ())
stageLocks b changes = do
  failure <- newIORef Nothing
  let stage keyOf writer k l = do
        finalized <- ItemLock.isFinalized l
        when finalized $
          ItemLock.stageCommittedChanges l (lockContext b (keyOf k) Nothing) writer >>= \case
            Right () -> pure ()
            Left e -> atomicWriteIORef failure (Just e)
  CMap.forEachParallel (btItemLocks b) (ChangeSet.newWriter changes) (stage id)
  readIORef failure >>= \case
    Just e -> pure (Left e)
    Nothing -> do
      CMap.forEachParallel (btBalanceLocks b) (ChangeSet.newWriter changes) (stage makeAddressBalanceItemKey)
      maybe (Right ()) Left <$> readIORef failure

-- | Stage all finalized lock changes and return the state hash the block
-- produces on top of the given base hash.  Must precede 'commit'.
close :: BlockTx -> StorageLongHash -> IO (HogDbStatus StorageLongHash)
close b baseHash = do
  poisoned <- isPoisoned b
  if poisoned
    then pure (Left EInternal)
    else do
      changes <- Dao.createChangeSet (btDao b) True
      stageLocks b changes >>= \case
        Left e -> pure (Left e)
        Right () -> do
          delta <- ChangeSet.close changes
          writeIORef (btChangeSet b) (Just changes)
          pure (Right (ChangeSet.dbHashFromLtHash (ChangeSet.ltHashFromDbHash baseHash <> delta)))

-- | Stage changes without computing the hash.  For tests and benchmarks
-- only: consensus needs the hash.
closeSkipHashForTesting :: BlockTx -> IO (HogDbStatus ())
closeSkipHashForTesting b = do
  poisoned <- isPoisoned b
  if poisoned
    then pure (Left EInternal)
    else do
      changes <- Dao.createChangeSet (btDao b) False
      stageLocks b changes >>= \case
        Left e -> pure (Left e)
        Right () -> Right () <$ writeIORef (btChangeSet b) (Just changes)

-- | Apply the staged change set to the database.
--
-- Applying is the point of no return: it mutates the store in place with no
-- rollback, and the durable commit has not run yet.  A failure from here on,
-- whether an error status or an exception, would leave the store ahead of
-- the published tip while the process kept serving, so it stops the process
-- instead; a restart recovers cleanly at the parent block.
commit :: BlockTx -> IO (HogDbStatus ())
commit b = do
  poisoned <- isPoisoned b
  staged <- readIORef (btChangeSet b)
  let viewing = btMode b == BlockExecutionMode'kBlockExecutionModeViewing
  case staged of
    _ | poisoned -> pure (Left EInternal)
    Just changes | not viewing -> do
      r <- try (applyAndPublish changes)
      case r of
        Right () -> pure (Right ())
        Left (e :: SomeException) ->
          panicIO
            ( "exception during BlockTX::commit(); RAMDB has no rollback and may be ahead of the published DB tip: "
                ++ show e
            )
    _ -> pure (Left (if viewing then EInvalidExecutorBehavior else EInternal))
  where
    applyAndPublish changes = do
      Dao.apply (btDao b) changes >>= \case
        Right () -> pure ()
        Left e ->
          panicIO
            ( "BlockTX::commit(): db_.apply() failed ("
                ++ hogDbMessage e
                ++ "); RAMDB has no rollback and may be ahead of the published DB tip"
            )
      writeIORef (btChangeSet b) Nothing
      keyChanges <- collect (btItemLocks b) $ \k l ->
        if not (isAddressAuthData k)
          then pure Nothing
          else
            ItemLock.finalView l (lockContext b k Nothing) >>= \case
              -- A lock that wrote no row changed nothing auth can see.
              FinalAuth Nothing -> pure Nothing
              FinalAuth (Just auth) -> pure (Just KeyChange {address = toContractAddress k, auth_data = Just auth})
              FinalDeletion -> pure (Just KeyChange {address = toContractAddress k, auth_data = Nothing})
              _ -> panicIO ("unsupported type at auth data key: " ++ show k)
      balanceDeltas <- collect (btBalanceLocks b) $ \addr l ->
        ItemLock.finalView l (lockContext b (makeAddressBalanceItemKey addr) Nothing) >>= \case
          -- The committed delta, which accounts for the storage cost charged
          -- when a balance is first created; the scheduler must see what the
          -- database committed.
          FinalBalance 0 -> pure Nothing
          FinalBalance value -> pure (Just Delta {address = addressBytes addr, native_token_delta = int128ToXdr value})
          _ -> panicIO "CHECK failed: balance lock holds a balance"
      btSubmit b CommitJob {jobHeight = btHeight b, jobKeyChanges = keyChanges, jobBalanceDeltas = balanceDeltas}

    -- What each finalized lock of a table contributes, one part per worker.
    collect :: ConcurrentMap k ItemLock -> (k -> ItemLock -> IO (Maybe a)) -> IO [Vector a]
    collect table extract = do
      parts <- newIORef []
      let newPart = do
            part <- newIORef []
            atomicModifyIORef' parts (\ps -> (part : ps, ()))
            pure part
      CMap.forEachParallel table newPart $ \part k l -> do
        finalized <- ItemLock.isFinalized l
        when finalized $ extract k l >>= mapM_ (\x -> modifyIORef' part (x :))
      readIORef parts >>= mapM (fmap (V.fromList . reverse) . readIORef)
