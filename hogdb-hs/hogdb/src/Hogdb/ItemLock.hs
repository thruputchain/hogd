-- | The lock on one item for the duration of one block (@hog_db/item_lock.h@).
--
-- Transactions of a block run concurrently and optimistically.  Before a
-- transaction may change an item it /reserves/ the change on the item's
-- lock; the reservation succeeds only if the change commutes with every
-- reservation other transactions hold, so that whichever of them commit, in
-- whatever order, the block's outcome is the same.  A lock starts
-- /uncommitted/, with its kind (bytestring, integer, queue, ...) decided by
-- whoever holds it and free to change once nobody does.  The first commit
-- /finalizes/ it: from then on the kind is fixed for the rest of the block.
-- A transaction that asked for the item exclusively finalizes it
-- /permanently exclusive/: every later request in the block is refused.
--
-- Every operation on one lock runs under that lock's mutex.  The C++ takes
-- its mutex only until the first commit and works lock-free afterwards;
-- serialising is one of the interleavings that allows, and the rules a
-- caller can observe are kept as they are.
module Hogdb.ItemLock
  ( ItemLock
  , newItemLock
  , newItemLockWithCost
  , tryAtomicChangeLock
  , commitChange
  , commitBalanceCredit
  , stageCommittedChanges
  , getConcurrentEntry
  , isFinalized
  , getCachedNNInt128Base
  , FinalView (..)
  , finalView
    -- * Inspection, for tests
  , LockPhase (..)
  , lockPhase
  , pendingRefcount
  , LockKind (..)
  , lockKind
  , innerBalanceLock
  , innerNNInt128Lock
  , innerOutboxLock
  ) where

import Control.Concurrent.MVar
import Control.Exception
import Control.Monad
import Data.IORef
import Hogd.Base.Int128
import Hogd.Base.Log
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.ChangeSet (Writer)
import Hogdb.Dao (ItemLockCacheData (..))
import Hogdb.Debug (debugChecks)
import Hogdb.ItemChange
import Hogdb.ItemLock.Auth (AuthLock)
import Hogdb.ItemLock.Auth qualified as Auth
import Hogdb.ItemLock.Balance (BalanceLock)
import Hogdb.ItemLock.Balance qualified as Balance
import Hogdb.ItemLock.Bytestring (BytestringLock)
import Hogdb.ItemLock.Bytestring qualified as Bytestring
import Hogdb.ItemLock.Context
import Hogdb.ItemLock.Deletion qualified as Deletion
import Hogdb.ItemLock.Exclusive qualified as Exclusive
import Hogdb.ItemLock.NNInt128 (NNInt128Lock)
import Hogdb.ItemLock.NNInt128 qualified as NNInt
import Hogdb.ItemLock.NewContract (NewContractLock)
import Hogdb.ItemLock.NewContract qualified as NewContract
import Hogdb.ItemLock.NewDeployment (NewDeploymentLock)
import Hogdb.ItemLock.NewDeployment qualified as NewDeployment
import Hogdb.ItemLock.Outbox (OutboxLock)
import Hogdb.ItemLock.Outbox qualified as Outbox
import Hogdb.ItemLock.ReplayCache (ReplayCacheLock)
import Hogdb.ItemLock.ReplayCache qualified as ReplayCache
import Hogdb.ItemLock.RetrocausalQueue (RetrocausalQueueLock)
import Hogdb.ItemLock.RetrocausalQueue qualified as RetrocausalQueue
import Hogdb.Status
import Hogdb.Types (isAddressBalance)

data LockPhase
  = -- | No change has committed.  The item's kind is not settled.
    Uncommitted
  | -- | A change has committed; the kind is fixed.
    Finalized
  | -- | A change committed with a permanent exclusive lock: no other
    -- transaction may touch the item for the rest of the block.
    FinalizedPermanentExclusive
  deriving (Eq, Show)

-- What the lock remembers of the item as the block found it: a value some
-- kinds of request need, or the fact that it is a queue (whose blocks must
-- be removed if the block changes the item's type).
data Snapshot
  = SnapNone
  | SnapNNInt128Base !Int128
  | -- | The balance, or INT128_MIN for an address without one.  (A balance
    -- is never negative, so the sentinel cannot be mistaken for one.)
    SnapBalance !Int128
  | SnapRCQ

data Contents
  = CNone
  | CExclusive
  | CBytestring !BytestringLock
  | CNNInt128 !NNInt128Lock
  | CBalance !BalanceLock
  | CDeletion
  | CNewContract !NewContractLock
  | CNewDeployment !NewDeploymentLock
  | CAuth !AuthLock
  | CReplayCache !ReplayCacheLock
  | CRetrocausalQueue !RetrocausalQueueLock
  | COutbox !OutboxLock

-- | Which typed lock an item lock currently holds.
data LockKind
  = KindNone
  | KindExclusive
  | KindBytestring
  | KindNNInt128
  | KindBalance
  | KindDeletion
  | KindNewContract
  | KindNewDeployment
  | KindAuth
  | KindReplayCache
  | KindRetrocausalQueue
  | KindOutbox
  deriving (Eq, Show)

data ItemLock = ItemLock
  { ilSnapshotCost :: !Int128
    -- ^ The storage cost the item carried when the block started.
  , ilSnapshot :: !Snapshot
  , ilMutex :: !(MVar ())
  , ilPhase :: !(IORef LockPhase)
  , ilPending :: !(IORef Int)
    -- ^ How many transactions hold a reservation.  Meaningful only while
    -- the lock is uncommitted.
  , ilContents :: !(IORef Contents)
  }

-- | A lock for an item with the given block-start storage cost and cached
-- data.
newItemLock :: (Int128, ItemLockCacheData) -> IO ItemLock
newItemLock (cost, cache) =
  ItemLock cost snapshot <$> newMVar () <*> newIORef Uncommitted <*> newIORef 0 <*> newIORef CNone
  where
    snapshot = case cache of
      CacheNone -> SnapNone
      CachedNNInt128Base b -> SnapNNInt128Base b
      CachedBalance b -> SnapBalance (maybe int128Min id b)
      CachedRCQ -> SnapRCQ

newItemLockWithCost :: Int128 -> IO ItemLock
newItemLockWithCost cost = newItemLock (cost, CacheNone)

-- | The integer the item held when the block started, if it held one.
getCachedNNInt128Base :: ItemLock -> Maybe Int128
getCachedNNInt128Base l = case ilSnapshot l of
  SnapNNInt128Base b -> Just b
  _ -> Nothing

isFinalized :: ItemLock -> IO Bool
isFinalized l = (/= Uncommitted) <$> readIORef (ilPhase l)

lockPhase :: ItemLock -> IO LockPhase
lockPhase = readIORef . ilPhase

pendingRefcount :: ItemLock -> IO Int
pendingRefcount = readIORef . ilPending

lockKind :: ItemLock -> IO LockKind
lockKind l =
  readIORef (ilContents l) >>= \c -> pure $ case c of
    CNone -> KindNone
    CExclusive -> KindExclusive
    CBytestring _ -> KindBytestring
    CNNInt128 _ -> KindNNInt128
    CBalance _ -> KindBalance
    CDeletion -> KindDeletion
    CNewContract _ -> KindNewContract
    CNewDeployment _ -> KindNewDeployment
    CAuth _ -> KindAuth
    CReplayCache _ -> KindReplayCache
    CRetrocausalQueue _ -> KindRetrocausalQueue
    COutbox _ -> KindOutbox

innerBalanceLock :: ItemLock -> IO (Maybe BalanceLock)
innerBalanceLock l = (\case CBalance b -> Just b; _ -> Nothing) <$> readIORef (ilContents l)

innerOutboxLock :: ItemLock -> IO (Maybe OutboxLock)
innerOutboxLock l = (\case COutbox o -> Just o; _ -> Nothing) <$> readIORef (ilContents l)

innerNNInt128Lock :: ItemLock -> IO (Maybe NNInt128Lock)
innerNNInt128Lock l = (\case CNNInt128 n -> Just n; _ -> Nothing) <$> readIORef (ilContents l)

locked :: ItemLock -> IO a -> IO a
locked l = withMVar (ilMutex l) . const

-- What a transaction must be able to pay for a reservation, given what the
-- item already cost at block start.  A shared reservation never yields a
-- credit: another transaction's commit may be what earns it.  A permanently
-- exclusive one is alone on the item and gets the exact difference.
snapshotCostTransform :: Int128 -> Int128 -> Bool -> Int128
snapshotCostTransform localCost snapshotCost permanentExclusive
  | permanentExclusive = localCost - snapshotCost
  | otherwise = max (localCost - snapshotCost) 0

--------------------------------------------------------------------------------
-- Dispatch to the typed locks

-- Run the typed lock's admission on the parts of the two changes that are
-- of its kind.  The change a transaction already holds must be of the
-- lock's kind (it was admitted by it).  The new change need not be: a
-- different kind conflicts -- unless the caller built the lock from that
-- very change, in which case a mismatch is a bug.
typedTry :: Bool -> Contents -> Maybe ItemChange -> Maybe ItemChange -> LockContext -> IO (HogDbStatus Int128)
typedTry afterIsOwn contents before after ctx = case contents of
  CNone -> panicIO "item lock has no contents"
  CExclusive -> panicIO "item lock is held exclusively"
  CBytestring t -> go asBytes (Bytestring.tryAtomicChangeLock t)
  CNNInt128 t -> go asNNInt128 (NNInt.tryAtomicChangeLock t)
  CBalance t -> go asBalance (Balance.tryAtomicChangeLock t)
  CDeletion -> go asDeletion (\_ _ _ -> Deletion.tryAtomicChangeLock)
  CNewContract t -> go asNewContract (NewContract.tryAtomicChangeLock t)
  CNewDeployment t -> go asDeployedContract (NewDeployment.tryAtomicChangeLock t)
  CAuth t -> go asAuthData (Auth.tryAtomicChangeLock t)
  CReplayCache t -> go asReplayCache (ReplayCache.tryAtomicChangeLock t)
  CRetrocausalQueue t -> go asRetrocausalQueue (RetrocausalQueue.tryAtomicChangeLock t)
  COutbox t -> go asOutbox (Outbox.tryAtomicChangeLock t)
  where
    go :: (ItemChange -> Maybe c) -> (Maybe c -> Maybe c -> LockContext -> IO (HogDbStatus Int128)) -> IO (HogDbStatus Int128)
    go project admit = do
      b <- case before of
        Nothing -> pure Nothing
        Just change -> case project change of
          Just inner -> pure (Just inner)
          Nothing -> panicIO "CHECK failed: the change a transaction holds is of the lock's kind"
      case after of
        Nothing -> admit b Nothing ctx
        Just change -> case project change of
          Just inner -> admit b (Just inner) ctx
          Nothing
            | afterIsOwn -> panicIO "CHECK failed: the lock was prepared for this change's kind"
            | otherwise -> conflict ctx DbConflictCode'TypeMismatch

-- Commit a change on the typed lock; the storage cost it locks.
typedCommit :: Contents -> Bool -> Int128 -> ItemChange -> LockContext -> IO Int128
typedCommit contents didFinalize snapshotCost change ctx = case contents of
  CNone -> panicIO "bad finalized state"
  CExclusive -> panicIO "bad finalized state"
  CBytestring t -> with asBytes $ \_ -> pure (Bytestring.commitChange t didFinalize snapshotCost ctx)
  CNNInt128 _ -> with asNNInt128 $ \_ -> pure (NNInt.commitChange didFinalize snapshotCost ctx)
  CBalance _ -> with asBalance $ \_ -> pure Balance.commitChange
  CDeletion -> with asDeletion $ \_ -> pure (Deletion.commitChange didFinalize snapshotCost)
  CNewContract _ -> with asNewContract $ \_ -> pure NewContract.commitChange
  CNewDeployment t -> with asDeployedContract $ \_ -> pure (NewDeployment.commitChange t didFinalize snapshotCost ctx)
  CAuth t -> with asAuthData $ \item -> Auth.commitChange t didFinalize snapshotCost item ctx
  CReplayCache t -> with asReplayCache $ \_ -> ReplayCache.commitChange t snapshotCost ctx
  CRetrocausalQueue t -> with asRetrocausalQueue $ \item -> RetrocausalQueue.commitChange t snapshotCost item ctx
  COutbox t -> with asOutbox $ \item -> Outbox.commitChange t snapshotCost item
  where
    with :: (ItemChange -> Maybe c) -> (c -> IO Int128) -> IO Int128
    with project act = case project change of
      Just inner -> act inner
      Nothing -> panicIO "CHECK failed: the committed change is of the lock's kind"

typedStage :: Contents -> LockContext -> Writer -> IO (HogDbStatus ())
typedStage contents ctx w = case contents of
  CNone -> panicIO "bad finalized state"
  CExclusive -> panicIO "bad finalized state"
  CBytestring t -> Bytestring.stageCommittedChanges t ctx w
  CNNInt128 t -> NNInt.stageCommittedChanges t ctx w
  CBalance t -> Balance.stageCommittedChanges t ctx w
  CDeletion -> Deletion.stageCommittedChanges ctx w
  CNewContract t -> NewContract.stageCommittedChanges t ctx w
  CNewDeployment t -> NewDeployment.stageCommittedChanges t ctx w
  CAuth t -> Auth.stageCommittedChanges t ctx w
  CReplayCache t -> ReplayCache.stageCommittedChanges t ctx w
  CRetrocausalQueue t -> RetrocausalQueue.stageCommittedChanges t ctx w
  COutbox t -> Outbox.stageCommittedChanges t ctx

--------------------------------------------------------------------------------
-- Contents

-- Install the typed lock for a kind of change.  Does not touch the pending
-- count and never installs the exclusive lock.  Mutex held.
prepareLockContents :: ItemLock -> ItemChange -> IO ()
prepareLockContents l after = do
  pending <- readIORef (ilPending l)
  contents <- readIORef (ilContents l)
  let fresh = pending == 0 && (case contents of CNone -> True; _ -> False)
      soleExclusive = pending == 1 && (case contents of CExclusive -> True; _ -> False)
  check (fresh || soleExclusive) "lock contents are replaced only when unheld or held exclusively by one transaction"
  new <- case changePayload after of
    PBytes b -> pure (CBytestring (Bytestring.newBytestringLock b))
    PNNInt128 n -> CNNInt128 <$> NNInt.newNNInt128Lock (nnBase n)
    PBalance _ -> case ilSnapshot l of
      -- Decode the missing-balance sentinel here, explicitly: passed on as
      -- a number it would become the base of the bounds and grant nearly
      -- unlimited add capacity.
      SnapBalance base
        | base >= 0 -> CBalance <$> Balance.newBalanceLock (Just base)
        | otherwise -> do
            check (base == int128Min) "a negative balance snapshot is the missing-balance sentinel"
            CBalance <$> Balance.newBalanceLock Nothing
      _ -> panicIO "CHECK failed: a balance change arrives at a lock with a balance snapshot"
    PDeletion -> pure CDeletion
    PNewContract n -> pure (CNewContract (NewContract.newNewContractLock (newContract n)))
    PDeployedContract d -> pure (CNewDeployment (NewDeployment.newNewDeploymentLock (deployedContractHash d)))
    PAuthData a -> CAuth <$> Auth.newAuthLock (authBase a) (authRowExists a)
    -- These two load what they need from the database on first use.
    PReplayCache _ -> CReplayCache <$> ReplayCache.newReplayCacheLock
    PRetrocausalQueue _ -> CRetrocausalQueue <$> RetrocausalQueue.newRetrocausalQueueLock
    -- Outboxes have no snapshot: every block starts from an empty outbox.
    POutbox _ -> COutbox <$> Outbox.newOutboxLock
    PNone -> panicIO "unsupported change type"
  writeIORef (ilContents l) new

resetLockContents :: ItemLock -> IO ()
resetLockContents l = do
  pending <- readIORef (ilPending l)
  check (pending == 0) "lock contents are reset only when unheld"
  writeIORef (ilContents l) CNone

setExclusiveLock :: ItemLock -> IO ()
setExclusiveLock l = do
  pending <- readIORef (ilPending l)
  check (pending <= 1) "at most one transaction holds an exclusive lock"
  writeIORef (ilContents l) CExclusive

--------------------------------------------------------------------------------
-- Reserving

-- | Change a transaction's reservation on the item from @before@ to
-- @after@: 'Nothing' before means the transaction holds none yet, 'Nothing'
-- after releases the one it holds.  On success with an @after@, the result
-- is a deterministic upper bound on the storage cost of committing it.  A
-- failed call changes nothing.
tryAtomicChangeLock :: ItemLock -> Maybe ItemChange -> Maybe ItemChange -> LockContext -> IO (HogDbStatus Int128)
tryAtomicChangeLock l before after ctx0 = locked l $ do
  let ctx = withSnapshotCost (ilSnapshotCost l) ctx0
  phase <- readIORef (ilPhase l)
  case phase of
    Finalized -> fromFinalized l before after ctx
    FinalizedPermanentExclusive -> conflict ctx DbConflictCode'ExclusiveLockDenied
    Uncommitted -> case (before, after) of
      (Nothing, Nothing) -> panicIO "CHECK failed: a lock request names a change"
      (Nothing, Just a) -> do
        debug_ <- debugChecks
        when (debug_ && isAddressBalance ctx.key) $ check (isBalance a) "a balance key takes balance changes"
        uncommittedTryNewLock l a ctx
      (Just b, Nothing) -> do
        releaseUncommittedLock l b ctx
        -- There is nothing to pay for a release; the value is one no caller
        -- can mistake for a cost.
        pure (Right int128Max)
      (Just _, Just _) -> do
        pending <- readIORef (ilPending l)
        check (pending > 0) "a transaction modifying its reservation holds one"
        -- Both changes are present: the transaction keeps its reference.
        fromPending l before after ctx

fromFinalized :: ItemLock -> Maybe ItemChange -> Maybe ItemChange -> LockContext -> IO (HogDbStatus Int128)
fromFinalized l before after ctx = do
  contents <- readIORef (ilContents l)
  case contents of
    CNone -> panicIO "CHECK failed: a finalized lock has contents"
    CExclusive -> panicIO "CHECK failed: a finalized lock is not exclusive"
    _ -> pure ()
  check (maybe True (not . isExclusive) before) "no exclusive reservation survives finalization"
  if maybe False isExclusive after
    then conflict ctx DbConflictCode'ExclusiveLockDenied
    else
      typedTry False contents before after ctx >>= \case
        Left e -> pure (Left e)
        Right localCost -> do
          check
            (maybe True (not . isPermanentExclusive) before && maybe True (not . isPermanentExclusive) after)
            "a finalized lock admits no permanently exclusive change"
          pure (Right (snapshotCostTransform localCost (ilSnapshotCost l) False))

-- The pending count is the number of transactions holding a reference; it
-- does not include the caller when @before@ is absent.  Mutex held.
fromPending :: ItemLock -> Maybe ItemChange -> Maybe ItemChange -> LockContext -> IO (HogDbStatus Int128)
fromPending l before after ctx = do
  contents <- readIORef (ilContents l)
  pending <- readIORef (ilPending l)
  case contents of
    CNone -> panicIO "CHECK failed: a pending lock has contents"
    _ -> pure ()
  check (maybe True (const (pending > 0)) before) "a transaction with a reservation is counted"
  let beforeExclusive = maybe False isExclusive before
      contentsExclusive = case contents of CExclusive -> True; _ -> False
  if
      | beforeExclusive -> do
          check contentsExclusive "an exclusive reservation is held on the exclusive lock"
          a <- maybe (panicIO "CHECK failed: an exclusive reservation is released elsewhere") pure after
          if isExclusive a
            then
              Exclusive.tryAtomicChangeLock a ctx >>= \case
                Left e -> pure (Left e)
                Right cost -> pure (Right (snapshotCostTransform cost (ilSnapshotCost l) (isPermanentExclusive a)))
            else do
              -- Downgrade.  The reservation being replaced may be of
              -- another kind, which the typed lock could not interpret, so
              -- the new change is admitted as if nothing were held.
              prepareLockContents l a
              typed <- readIORef (ilContents l)
              typedTry True typed Nothing (Just a) ctx >>= \case
                Left e -> pure (Left e)
                Right cost -> do
                  check (not (isPermanentExclusive a)) "a downgraded change is not permanently exclusive"
                  pure (Right (snapshotCostTransform cost (ilSnapshotCost l) False))
      | Just a <- after
      , isExclusive a ->
          -- Upgrade.  Nobody else may hold the item.
          if
              | Nothing <- before, pending > 0 -> conflict ctx DbConflictCode'ExclusiveLockDenied
              | Just _ <- before, pending > 1 -> conflict ctx DbConflictCode'ExclusiveLockDenied
              | otherwise ->
                  -- Validate before replacing the contents, so that a
                  -- refused upgrade leaves the lock as it was: the typed
                  -- lock being replaced cannot be put back.  The exclusive
                  -- lock has no state, so validating needs no installed
                  -- instance.
                  Exclusive.tryAtomicChangeLock a ctx >>= \case
                    Left e -> pure (Left e)
                    Right cost -> do
                      setExclusiveLock l
                      pure (Right (snapshotCostTransform cost (ilSnapshotCost l) (isPermanentExclusive a)))
      | contentsExclusive -> conflict ctx DbConflictCode'ExclusiveLockDenied
      | otherwise ->
          typedTry False contents before after ctx >>= \case
            Left e -> pure (Left e)
            Right localCost ->
              pure (Right (snapshotCostTransform localCost (ilSnapshotCost l) (maybe False isPermanentExclusive after)))

-- No change has committed, and a transaction that holds nothing on the item
-- asks for a reservation.  Mutex held.
uncommittedTryNewLock :: ItemLock -> ItemChange -> LockContext -> IO (HogDbStatus Int128)
uncommittedTryNewLock l after ctx = admit `finally` undoInstall
  where
    admit = do
      pending <- readIORef (ilPending l)
      when (pending == 0) $ do
        contents <- readIORef (ilContents l)
        case contents of
          CNone -> pure ()
          _ -> panicIO "CHECK failed: an unheld lock has no contents"
        prepareLockContents l after
      r <- fromPending l Nothing (Just after) ctx
      case r of
        Right _ -> modifyIORef' (ilPending l) (+ 1)
        Left _ -> pure ()
      pure r
    -- A first admission installs the typed lock before taking a reference.
    -- On any exit that leaves no reference -- an error or an exception --
    -- take it out again, so that the next request for the key does not find
    -- a half-built lock.
    undoInstall = do
      pending <- readIORef (ilPending l)
      when (pending == 0) (resetLockContents l)

releaseUncommittedLock :: ItemLock -> ItemChange -> LockContext -> IO ()
releaseUncommittedLock l before ctx = do
  pending <- readIORef (ilPending l)
  check (pending > 0) "a released reservation was held"
  writeIORef (ilPending l) (pending - 1)
  if pending - 1 == 0
    then resetLockContents l
    else
      fromPending l (Just before) Nothing ctx >>= \case
        Right _ -> pure ()
        Left _ -> panicIO "failed to release uncommitted lock"

--------------------------------------------------------------------------------
-- Committing

-- | Commit a reserved change.  The result is the storage cost the commit
-- locks, never more than the reservation's bound.
--
-- A commit that fails partway cannot be rolled back -- a queue's consume
-- may be recorded without the entries that justify it -- so an unexpected
-- exception is reported as 'EInternal', which makes the caller halt the
-- node rather than act on a half-committed lock.
commitChange :: ItemLock -> ItemChange -> LockContext -> IO (HogDbStatus Int128)
commitChange l change ctx = run `catch` unexpected
  where
    run = locked l $ do
      if isExclusive change
        then do
          pending <- readIORef (ilPending l)
          check (pending == 1) "an exclusive change commits as the item's only holder"
          prepareLockContents l change
          contents <- readIORef (ilContents l)
          typedTry True contents Nothing (Just change) ctx >>= \case
            Left e -> pure (Left e)
            Right _ -> do
              -- The exclusive change must be the typed lock's first commit:
              -- it reserved as the only holder of the item.  The finalized
              -- state is published only afterwards.
              cost <- typedCommit contents True (ilSnapshotCost l) change ctx
              old <- readIORef (ilPhase l)
              check (old == Uncommitted) "an exclusive change commits on an uncommitted lock"
              writeIORef (ilPhase l) (if isPermanentExclusive change then FinalizedPermanentExclusive else Finalized)
              pure (Right cost)
        else do
          old <- readIORef (ilPhase l)
          check (old /= FinalizedPermanentExclusive) "nothing commits after a permanently exclusive change"
          writeIORef (ilPhase l) Finalized
          contents <- readIORef (ilContents l)
          Right <$> typedCommit contents (old == Uncommitted) (ilSnapshotCost l) change ctx
    unexpected :: SomeException -> IO (HogDbStatus Int128)
    unexpected e
      | Just (_ :: SomeAsyncException) <- fromException e = throwIO e
      | Just (_ :: PanicException) <- fromException e = throwIO e
      | otherwise = do
          logError ("ItemLock::commit_change: unrecoverable allocation/internal failure: " ++ displayException e)
          pure (Left EInternal)

-- | Credit a storage refund to the committed value of a balance.
--
-- A refund is not a reservation.  It is not admitted against what other
-- transactions hold on the lock, and it takes no add capacity from them.
-- If nothing has committed on the lock yet, the credit is its first commit,
-- whether or not other transactions hold the lock, and it is refused only
-- if it would take the snapshot balance past INT128_MAX.  A lock holding
-- something other than a balance refuses the credit in any state.  A
-- refused credit changes nothing.
commitBalanceCredit :: ItemLock -> Int128 -> LockContext -> IO (HogDbStatus ())
commitBalanceCredit l delta ctx = locked l $ do
  phase <- readIORef (ilPhase l)
  admitted <-
    if phase /= Uncommitted
      then pure (Right ())
      else do
        unheld <- (== 0) <$> readIORef (ilPending l)
        when unheld $ prepareLockContents l (balanceChange delta)
        readIORef (ilContents l) >>= \case
          CBalance b ->
            Balance.admitFirstCommittedCredit b delta ctx >>= \case
              Left e -> do
                when unheld (resetLockContents l)
                pure (Left e)
              Right () -> Right () <$ writeIORef (ilPhase l) Finalized
          _ -> conflict ctx DbConflictCode'TypeMismatch
  case admitted of
    Left e -> pure (Left e)
    Right () -> do
      now <- readIORef (ilPhase l)
      check (now == Finalized) "a balance credit lands on a finalized, shared lock"
      readIORef (ilContents l) >>= \case
        CBalance b -> Right <$> Balance.addCommittedCredit b delta
        _ -> conflict ctx DbConflictCode'TypeMismatch

--------------------------------------------------------------------------------
-- Block close

-- | Stage the rows the committed changes produce.  The lock must be
-- finalized.
stageCommittedChanges :: ItemLock -> LockContext -> Writer -> IO (HogDbStatus ())
stageCommittedChanges l ctx w = locked l $ do
  finalized <- isFinalized l
  check finalized "only a finalized lock stages changes"
  contents <- readIORef (ilContents l)
  -- A queue keeps its entries in rows of their own.  If the item was a
  -- queue when the block started and commits as something else, those rows
  -- are removed here (the metadata row is about to be overwritten).  A
  -- queue that stays a queue prunes its own blocks, and a deletion looks
  -- the stored type up itself.
  cleaned <- case (ilSnapshot l, contents) of
    (SnapRCQ, CRetrocausalQueue _) -> pure (Right ())
    (SnapRCQ, CDeletion) -> pure (Right ())
    (SnapRCQ, CNone) -> pure (Right ())
    (SnapRCQ, CExclusive) -> pure (Right ())
    (SnapRCQ, _) -> RetrocausalQueue.cleanupOnDeletion ctx w True
    _ -> pure (Right ())
  case cleaned of
    Left e -> pure (Left e)
    Right () -> typedStage contents ctx w

-- | The entry a transaction of this block inserted into the queue at an
-- index, if a later transaction may observe it.
--
-- Only an ordinary finalized lock publishes its entries.  An uncommitted
-- lock has published nothing.  A permanently exclusive one refuses every
-- later request in the block -- including the observation-only delta a
-- validator pushes to replay a read of the entry -- so an entry served
-- from it would let a proposer commit a transaction every validator
-- rejects.
getConcurrentEntry :: ItemLock -> Word32 -> IO (Maybe ByteString)
getConcurrentEntry l index = locked l $ do
  phase <- readIORef (ilPhase l)
  contents <- readIORef (ilContents l)
  case (phase, contents) of
    (Finalized, CRetrocausalQueue q) -> RetrocausalQueue.getConcurrentEntry q index
    _ -> pure Nothing

-- | What block commit needs to know of a finalized lock.
data FinalView
  = -- | An auth lock: the row it wrote, or 'Nothing' if it wrote none.
    FinalAuth !(Maybe AddressAuthData)
  | FinalDeletion
  | -- | A balance lock: the net change to the committed balance.
    FinalBalance !Int128
  | FinalOther
  deriving (Eq, Show)

-- | Only meaningful once every transaction of the block is done.
finalView :: ItemLock -> LockContext -> IO FinalView
finalView l ctx = locked l $ do
  finalized <- isFinalized l
  check finalized "only a finalized lock has a final view"
  readIORef (ilContents l) >>= \case
    CAuth a -> do
      writes <- Auth.writesRow a
      if writes then FinalAuth . Just <$> Auth.buildResult a ctx.blockHeight else pure (FinalAuth Nothing)
    CDeletion -> pure FinalDeletion
    CBalance b -> FinalBalance <$> Balance.committedDelta b ctx
    _ -> pure FinalOther
