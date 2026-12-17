-- | Transactions for contract invocations (@hog_db/invoke_tx.h@).
--
-- An 'InvokeTx' is the transaction of one root invocation and its children.
-- Each change it requests is reserved on the block at once (the first phase
-- of a two-phase commit) and kept as a stack of versions, one per savepoint
-- depth that touched the item, so that a nested invocation can be rolled
-- back.  'commit' makes the latest versions final on the block; 'abort'
-- releases every reservation.
--
-- Storage has a price, paid from the balance of the address that owns the
-- item.  Reserving a change locks an upper bound of its cost against that
-- balance; the transaction's net effect on each balance (explicit transfers
-- minus locked storage) is itself reserved as a balance change by
-- 'syncBalanceLocks'.
--
-- An 'InvokeTx' is not synchronised: its caller issues one operation at a
-- time.
module Hogdb.InvokeTx
  ( InvokeTx
  , newInvokeTx
  , invokeBlock
  , commit
  , abort
  , createSavepoint
  , rollbackToSavepoint
  , getSavepointHead
  , maxSavepointDepth
  , executionMode
    -- * Reads
  , readNNInt128
  , readBytes
    -- * Requests
  , requestNNInt128SetAdd
  , requestNNInt128Add
  , requestBytes
  , requestDeletion
  , requestDeployContract
  , requestNewContract
  , requestAuthData
  , requestConsumeUniquifier
  , requestRetrocausalQueue
  , requestOutbox
    -- * Balances
  , BalanceConflict (..)
  , SyncFailure (..)
  , syncBalanceLocks
  , lastConflictReason
  , conflictReasonFor
    -- * Checks
  , assertIsValid
  , changeEntryCountForTesting
  , balanceEntryCountForTesting
  ) where

import Control.Monad
import Data.Bits ((.&.))
import Data.ByteString qualified as BS
import Data.HashMap.Strict (HashMap)
import Data.HashMap.Strict qualified as HM
import Data.IORef
import Data.Vector qualified as V
import Hogd.Base.Int128
import Hogd.Base.Log
import Hogd.Base.Panic
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.BlockTx (BlockTx, LockResult (..))
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.Dao qualified as Dao
import Hogdb.Debug
import Hogdb.Genesis (kMaxSerializedContractBytes)
import Hogdb.ItemChange (ItemChange)
import Hogdb.ItemChange qualified as Change
import Hogdb.ItemLock (ItemLock)
import Hogdb.Status
import Hogdb.Types

-- | One version of a pending change: the change, the savepoint depth it was
-- made at, the block's lock on the item, and the storage cost locked for it.
data ItemVersion = ItemVersion
  { ivChange :: !ItemChange
  , ivDepth :: !Int
  , ivLock :: !ItemLock
  , ivLockedStorageCost :: !Int128
  }

-- | One version of an address's balance accounting.
data StorageBalanceVersion = StorageBalanceVersion
  { sbManualTransferAmount :: !Int128
    -- ^ What explicit contract calls moved in or out of the address.
  , sbTotalLockedStorageAmount :: !Int128
    -- ^ Storage cost locked against the address by all of the transaction's
    -- operations, as of this depth.
  , sbDepth :: !Int
  }

data InvokeTx = InvokeTx
  { itBlock :: !BlockTx
  , itDepth :: !(IORef Int)
  , itLastConflict :: !(IORef (Maybe DbConflictCode))
  , itChanges :: !(IORef (HashMap ItemKey [ItemVersion]))
    -- ^ Version stacks, latest first; never empty.
  , itBalanceDeltas :: !(IORef (HashMap Address [StorageBalanceVersion]))
    -- ^ Latest first; never empty.
  }

-- | A transaction in a block.  The caller keeps the block alive for as long
-- as the transaction exists.
newInvokeTx :: BlockTx -> IO InvokeTx
newInvokeTx block = InvokeTx block <$> newIORef 0 <*> newIORef Nothing <*> newIORef HM.empty <*> newIORef HM.empty

invokeBlock :: InvokeTx -> BlockTx
invokeBlock = itBlock

-- | The depth of the most recent savepoint.
getSavepointHead :: InvokeTx -> IO Int
getSavepointHead = readIORef . itDepth

-- | The chain's savepoint limit for the block this transaction runs in.
maxSavepointDepth :: InvokeTx -> Word32
maxSavepointDepth = BlockTx.maxSavepointDepth . itBlock

executionMode :: InvokeTx -> BlockExecutionMode
executionMode = BlockTx.executionMode . itBlock

-- | Save the transaction's state; returns the new depth, to roll back to
-- one below it.
createSavepoint :: InvokeTx -> IO Int
createSavepoint tx = do
  depth <- readIORef (itDepth tx)
  check (fromIntegral depth < maxSavepointDepth tx) "tx_depth_ < max_savepoint_depth()"
  writeIORef (itDepth tx) (depth + 1)
  pure (depth + 1)

readChange :: InvokeTx -> ItemKey -> IO (Maybe ItemChange)
readChange tx key = do
  changes <- readIORef (itChanges tx)
  pure $ case HM.lookup key changes of
    Just (v : _) -> Just (ivChange v)
    _ -> Nothing

-- | The item's value as this transaction sees it: its own pending change if
-- it has one, the committed value otherwise.  'ENotFound' if it does not
-- exist (or the transaction deleted it), 'ETypeMismatch' if it is not a
-- nonnegative integer.
readNNInt128 :: InvokeTx -> ItemKey -> IO (HogDbStatus Int128)
readNNInt128 tx key =
  readChange tx key >>= \case
    Nothing -> Dao.readNNInt128 (BlockTx.getDao (itBlock tx)) key
    Just c
      | Change.isDeletion c -> pure (Left ENotFound)
      | otherwise -> pure (maybe (Left ETypeMismatch) Right (Change.toNNInt128 c))

readBytes :: InvokeTx -> ItemKey -> IO (HogDbStatus ByteString)
readBytes tx key =
  readChange tx key >>= \case
    Nothing -> Dao.readBytes (BlockTx.getDao (itBlock tx)) key
    Just c
      | Change.isDeletion c -> pure (Left ENotFound)
      | otherwise -> pure (maybe (Left ETypeMismatch) Right (Change.toBytes c))

--------------------------------------------------------------------------------
-- Balance accounting

-- Lock storage cost against an address at the current depth.  The cost may
-- be negative: a later change can need less than an earlier one locked.
lockStorage :: InvokeTx -> Address -> Int128 -> IO ()
lockStorage tx addr cost = do
  depth <- readIORef (itDepth tx)
  modifyIORef' (itBalanceDeltas tx) $ \m ->
    let versions = case HM.lookup addr m of
          Nothing -> [StorageBalanceVersion 0 cost depth]
          Just [] -> [StorageBalanceVersion 0 cost depth]
          Just vs@(top : rest)
            | sbDepth top < depth ->
                StorageBalanceVersion (sbManualTransferAmount top) (sbTotalLockedStorageAmount top + cost) depth : vs
            | otherwise -> top {sbTotalLockedStorageAmount = sbTotalLockedStorageAmount top + cost} : rest
     in HM.insert addr versions m

-- Record the transaction's explicit transfer to or from an address; the
-- amount is the cumulative one and replaces any recorded at this depth.
requestBalanceChange :: InvokeTx -> Address -> Int128 -> IO ()
requestBalanceChange tx addr delta = do
  depth <- readIORef (itDepth tx)
  modifyIORef' (itBalanceDeltas tx) $ \m ->
    let versions = case HM.lookup addr m of
          Nothing -> [StorageBalanceVersion delta 0 depth]
          Just [] -> [StorageBalanceVersion delta 0 depth]
          Just vs@(top : rest)
            | sbDepth top < depth -> StorageBalanceVersion delta (sbTotalLockedStorageAmount top) depth : vs
            | otherwise -> top {sbManualTransferAmount = delta} : rest
     in HM.insert addr versions m

-- The balance change an address needs: transfers minus locked storage.
storageBalanceChange :: InvokeTx -> Address -> IO (HogDbStatus Int128)
storageBalanceChange tx addr = do
  deltas <- readIORef (itBalanceDeltas tx)
  case HM.lookup addr deltas of
    Just (top : _) -> do
      let (delta, overflow) = overflowingSub (sbManualTransferAmount top) (sbTotalLockedStorageAmount top)
      if overflow
        then do
          trace ("subtraction overflow when computing balance change for address " ++ show addr)
          pure (Left EOverflow)
        else pure (Right delta)
    _ -> pure (Right 0)

-- Bring the block's lock on one balance in line with the transaction's
-- accounting for that address.
updateBalanceLock :: InvokeTx -> Address -> IO (HogDbStatus ())
updateBalanceLock tx addr = do
  writeIORef (itLastConflict tx) Nothing
  storageBalanceChange tx addr >>= \case
    Left e -> pure (Left e)
    Right delta -> do
      let key = makeAddressBalanceItemKey addr
          newItem = Change.balanceChange delta
          sink = Just (itLastConflict tx)
      depth <- readIORef (itDepth tx)
      changes <- readIORef (itChanges tx)
      case HM.lookup key changes of
        Just (lastV : rest) -> case Change.narrow newItem (ivChange lastV) of
          Left e -> pure (Left e)
          Right narrowed
            -- Same reservation as before: nothing to update.
            | Change.toBalance (ivChange lastV) == Change.toBalance narrowed -> pure (Right ())
            | otherwise ->
                BlockTx.modifyLock (itBlock tx) (ivLock lastV) key (ivChange lastV) narrowed sink >>= \case
                  Left e -> do
                    trace ("failed to modify lock for address " ++ show addr)
                    pure (Left e)
                  Right _ -> do
                    let version = ItemVersion narrowed depth (ivLock lastV) 0
                        stack
                          | ivDepth lastV == depth = version : rest
                          | otherwise = version : lastV : rest
                    modifyIORef' (itChanges tx) (HM.insert key stack)
                    pure (Right ())
        _ ->
          -- First change to this balance.  A rejected lock holds nothing,
          -- so nothing is recorded for it.
          BlockTx.lock (itBlock tx) key newItem sink >>= \case
            Left e -> do
              trace ("failed to lock balance item for address " ++ show addr ++ ": " ++ show newItem)
              pure (Left e)
            Right res -> do
              modifyIORef' (itChanges tx) (HM.insert key [ItemVersion newItem depth (lockHandle res) 0])
              pure (Right ())

-- | A balance whose lock could not be brought up to date, and why.
data BalanceConflict = BalanceConflict
  { conflictAddress :: !ContractAddress
  , conflictCode :: !DbConflictCode
  }
  deriving (Eq, Show)

-- | How 'syncBalanceLocks' failed.
data SyncFailure = SyncFailure
  { syncError :: !HogDbCode
    -- ^ The first error.
  , syncFirstAddress :: !(Maybe ContractAddress)
    -- ^ The address that failed, when stopping at the first failure.
  , syncConflicts :: [BalanceConflict]
    -- ^ Every conflict, when collecting all of them.
  }

-- | Synchronise the balance locks of every address touched at the current
-- savepoint depth.
--
-- Stopping at the first failure reports its address.  Collecting all
-- conflicts keeps going past conflict and overflow failures, best effort,
-- and reports each; any other failure (a stale block, say) stops at once
-- without being listed.  The reason of a conflict is left in
-- 'lastConflictReason'.
syncBalanceLocks :: InvokeTx -> Bool -> IO (Either SyncFailure ())
syncBalanceLocks tx collectAll = do
  depth <- readIORef (itDepth tx)
  deltas <- readIORef (itBalanceDeltas tx)
  let addrs = [addr | (addr, top : _) <- HM.toList deltas, sbDepth top == depth]
      go [] acc firstErr = case firstErr of
        Just e -> pure (Left (SyncFailure e Nothing (reverse acc)))
        Nothing -> Right () <$ assertIsValid tx
      go (addr : rest) acc firstErr =
        updateBalanceLock tx addr >>= \case
          Right () -> go rest acc firstErr
          Left code
            | collectAll && (code == EConflict || code == EOverflow) -> do
                reason <- conflictReasonFor tx code
                go rest (BalanceConflict (addressBytes addr) reason : acc) (maybe (Just code) Just firstErr)
            | otherwise ->
                pure (Left (SyncFailure code (if collectAll then Nothing else Just (addressBytes addr)) (reverse acc)))
  go addrs [] Nothing

-- | The reason of the most recent 'EConflict' from a request or from
-- 'syncBalanceLocks'.  Meaningful only immediately after one.
lastConflictReason :: InvokeTx -> IO (Maybe DbConflictCode)
lastConflictReason = readIORef . itLastConflict

-- | The conflict code to report to the executor for a failed request:
-- overflow maps directly; a conflict reports the recorded reason.  A
-- conflict with no recorded reason is a bug, not something to default.
conflictReasonFor :: InvokeTx -> HogDbCode -> IO DbConflictCode
conflictReasonFor tx = \case
  EOverflow -> pure DbConflictCode'Overflow
  EConflict ->
    readIORef (itLastConflict tx) >>= \case
      Just reason -> pure reason
      Nothing -> panicIO "CHECK failed: last_conflict_reason_.has_value()"
  other -> panicIO ("CHECK failed: conflict_reason_for called with " ++ hogDbMessage other)

--------------------------------------------------------------------------------
-- Requests

setConflict :: InvokeTx -> DbConflictCode -> IO (HogDbStatus a)
setConflict tx code = Left EConflict <$ writeIORef (itLastConflict tx) (Just code)

flagged :: StorageDeltaFlagSet -> ItemChange -> ItemChange
flagged flags c
  | wantsExclusive flags = Change.setPermanentExclusive c
  | otherwise = c

wantsExclusive :: StorageDeltaFlagSet -> Bool
wantsExclusive flags = flags .&. exclusiveBit /= 0
  where
    exclusiveBit = case StorageDeltaFlags'ExclusiveLock of StorageDeltaFlags v -> fromIntegral v

-- Apply a change to the transaction: reserve it on the block (the first
-- change to an item) or narrow it against the item's current change and
-- move the block's reservation over.
requestChange :: InvokeTx -> ItemKey -> ItemChange -> IO (HogDbStatus ())
requestChange tx key change = do
  writeIORef (itLastConflict tx) Nothing
  depth <- readIORef (itDepth tx)
  changes <- readIORef (itChanges tx)
  let sink = Just (itLastConflict tx)
  case HM.lookup key changes of
    Just (item : rest) -> case Change.narrow change (ivChange item) of
      Left e -> pure (Left e)
      Right narrowed ->
        BlockTx.modifyLock (itBlock tx) (ivLock item) key (ivChange item) narrowed sink >>= \case
          Left e -> pure (Left e)
          Right cost -> do
            let previous = ivLockedStorageCost item
                -- May be negative: releasing cost locked earlier in this
                -- transaction is safe, since narrowing preserves the ability
                -- to roll back, and a locked credit is not available to other
                -- transactions anyway.
                marginal = cost - previous
                locked = if marginal /= 0 then cost else previous
                version = ItemVersion narrowed depth (ivLock item) locked
                stack
                  | ivDepth item == depth = version : rest
                  | otherwise = version : item : rest
            modifyIORef' (itChanges tx) (HM.insert key stack)
            when (marginal /= 0) $ lockStorage tx (itemKeyAddress key) marginal
            pure (Right ())
    _ ->
      -- The first change for this key.  A failed admission records nothing.
      BlockTx.lock (itBlock tx) key change sink >>= \case
        Left e -> pure (Left e)
        Right res -> do
          let marginal = storageCost res
          modifyIORef' (itChanges tx) (HM.insert key [ItemVersion change depth (lockHandle res) marginal])
          when (marginal /= 0) $ lockStorage tx (itemKeyAddress key) marginal
          pure (Right ())

-- | Request @set_add(base, delta)@ on a nonnegative integer: the item must
-- hold @base@, and becomes @base + delta@.
requestNNInt128SetAdd :: InvokeTx -> ItemKey -> Int128 -> Int128 -> StorageDeltaFlagSet -> IO (HogDbStatus ())
requestNNInt128SetAdd tx key base delta flags = do
  -- The executor may not know the current base, so the request cannot be
  -- assumed valid even when it conflicts with nothing.
  let (total, overflow) = overflowingAdd base delta
  if
    | overflow -> pure (Left EOverflow)
    | total < min base 0 -> setConflict tx DbConflictCode'BoundsExceeded
    | otherwise -> requestChange tx key (flagged flags (Change.nnint128Change base delta))

-- | Request to add to a nonnegative integer whatever its value at the start
-- of the block.  For a balance this records an explicit transfer instead.
requestNNInt128Add :: InvokeTx -> ItemKey -> Int128 -> StorageDeltaFlagSet -> IO (HogDbStatus ())
requestNNInt128Add tx key delta flags
  | isAddressBalance key =
      if wantsExclusive flags
        then setConflict tx DbConflictCode'ExclusiveLockDenied
        else Right () <$ requestBalanceChange tx (itemKeyAddress key) delta
  | otherwise =
      BlockTx.readNNInt128Base (itBlock tx) key >>= \case
        Left e -> pure (Left e)
        Right base -> requestNNInt128SetAdd tx key base delta flags

requestBytes :: InvokeTx -> ItemKey -> ByteString -> StorageDeltaFlagSet -> IO (HogDbStatus ())
requestBytes tx key buf flags = requestChange tx key (flagged flags (Change.bytesChange buf))

requestDeletion :: InvokeTx -> ItemKey -> StorageDeltaFlagSet -> IO (HogDbStatus ())
requestDeletion tx key flags = requestChange tx key (flagged flags Change.deletionChange)

-- | Request to deploy a contract at an address.  This neither creates the
-- contract nor counts the reference.
requestDeployContract :: InvokeTx -> Address -> DeployedContractHash -> StorageDeltaFlagSet -> IO (HogDbStatus ())
requestDeployContract tx addr h flags =
  requestChange tx (makeAddressMetadataItemKey addr) (flagged flags (Change.deployContractChange h))

-- | Request to store a new contract under the hash of its encoding.
requestNewContract :: InvokeTx -> Contract -> IO (HogDbStatus ())
requestNewContract tx contract =
  let encoded = encode contract
   in if BS.length encoded > kMaxSerializedContractBytes
        then -- The executor enforces the chain's contract size limit before
        -- execution and storage chunks any legal row, so a row above the
        -- bound means the executor is misbehaving.
          pure (Left EInvalidExecutorBehavior)
        else requestChange tx (makeContractCodeItemKey (sha256 encoded)) (Change.newContractChange contract)

-- | Request a change to an address's auth data.
requestAuthData :: InvokeTx -> Address -> AuthDataChangeArgs -> StorageDeltaFlagSet -> IO (HogDbStatus ())
requestAuthData tx addr args flags =
  Dao.readAddressAuthData (BlockTx.getDao (itBlock tx)) addr >>= \case
    Left e | e /= ENotFound -> pure (Left e)
    base -> do
      let start = either (const Change.authDataItemForMissingRow) Change.authDataItem base
          signers = V.toList args.auth_data_change_signers
      if any (\s -> s.public_key_id >= kMaxSigners) signers
        then setConflict tx DbConflictCode'CapacityExceeded
        else do
          let withKeys = foldl (\acc s -> Change.setNewPk s.public_key_id s.public_key acc) start signers
              item = maybe withKeys (`Change.setNewRequiredWeight` withKeys) args.new_required_weight
          r <- requestChange tx (makeAddressAuthDataItemKey addr) (flagged flags (Change.authDataChange item))
          case r of
            -- A conflict with another transaction of the block, or a sibling
            -- block changing the base underneath; nothing else can fail here.
            Left e | e /= EStaleBlock && e /= EConflict -> panicIO ("CHECK failed: request_auth_data failed with " ++ hogDbMessage e)
            _ -> pure r

-- | Add a uniquifier to an address's replay cache; fails if it is there.
requestConsumeUniquifier :: InvokeTx -> Address -> Uniquifier -> StorageDeltaFlagSet -> IO (HogDbStatus ())
requestConsumeUniquifier tx addr uniquifier flags
  -- Consuming a nonce is already a unique event; an honest executor never
  -- asks for an exclusive lock on a replay cache.
  | wantsExclusive flags = pure (Left EInvalidExecutorBehavior)
  | otherwise = requestChange tx (makeReplayCacheItemKey addr) (Change.replayCacheChange uniquifier)

requestRetrocausalQueue :: InvokeTx -> ItemKey -> RetrocausalQueueDelta -> StorageDeltaFlagSet -> IO (HogDbStatus ())
requestRetrocausalQueue tx key delta flags = do
  change <- Change.retrocausalQueueChange delta
  requestChange tx key (flagged flags change)

-- | Hold a count: how many times this transaction has inserted into the
-- outbound queue at an outbox key and not discarded.  Fails with
-- 'EInvalidExecutorBehavior' for a count of 0, with 'EConflict'
-- (@ExclusiveLockDenied@) for the exclusive flag, which outboxes do not
-- support, and with 'EConflict' (@CapacityExceeded@) past the block's
-- limit for one sender.
requestOutbox :: InvokeTx -> ItemKey -> Word32 -> StorageDeltaFlagSet -> IO (HogDbStatus ())
requestOutbox tx key messageCount flags
  | messageCount == 0 = pure (Left EInvalidExecutorBehavior)
  -- Inserts always commute, so an outbox change is never exclusive.
  | wantsExclusive flags = setConflict tx DbConflictCode'ExclusiveLockDenied
  | otherwise = requestChange tx key (Change.outboxChange (fromIntegral messageCount))

--------------------------------------------------------------------------------
-- Commit, abort, rollback

-- | Commit the pending changes to the block.  A failure partway leaves the
-- block poisoned: it can no longer commit.
commit :: InvokeTx -> IO (HogDbStatus ())
commit tx = do
  assertIsValid tx
  changes <- HM.toList <$> readIORef (itChanges tx)
  let latest = [(key, v) | (key, v : _) <- changes]
      (balances, others) = (filter (isAddressBalance . fst) latest, filter (not . isAddressBalance . fst) latest)
      block = itBlock tx
      -- Balances first: that finalizes their locks, so that the refunds of
      -- the second phase can be credited to them.
      commitBalance (key, v) =
        BlockTx.commitChange block (ivLock v) key (ivChange v) >>= \case
          Left e -> pure (Left e)
          Right cost -> do
            check (cost == 0) "balance commit costs nothing"
            check (ivLockedStorageCost v == 0) "balance locks no storage"
            pure (Right ())
      commitOther (key, v) =
        BlockTx.commitChange block (ivLock v) key (ivChange v) >>= \case
          Left e -> pure (Left e)
          Right cost -> do
            check (cost <= ivLockedStorageCost v) "committed storage cost is within the reservation"
            -- What the reservation overestimated goes back to the balance.
            let released = ivLockedStorageCost v - cost
            if released > 0 then BlockTx.releaseBalance block (itemKeyAddress key) released else pure (Right ())
      run _ [] = pure (Right ())
      run f (x : xs) = f x >>= either (pure . Left) (const (run f xs))
  result <- run commitBalance balances >>= either (pure . Left) (const (run commitOther others))
  writeIORef (itChanges tx) HM.empty
  writeIORef (itBalanceDeltas tx) HM.empty
  case result of
    Left e -> Left e <$ BlockTx.poison block
    Right () -> pure (Right ())

-- | Release every reservation.
abort :: InvokeTx -> IO ()
abort tx = do
  assertIsValid tx
  changes <- readIORef (itChanges tx)
  forM_ (HM.toList changes) $ \case
    (key, v : _) -> BlockTx.unlock (itBlock tx) (ivLock v) key (ivChange v)
    _ -> pure ()
  writeIORef (itChanges tx) HM.empty
  writeIORef (itBalanceDeltas tx) HM.empty

-- | Restore the transaction to a savepoint: every change made above the
-- depth is undone, and the block's reservations follow.
rollbackToSavepoint :: InvokeTx -> Int -> IO ()
rollbackToSavepoint tx depth = do
  writeIORef (itDepth tx) depth
  changes <- readIORef (itChanges tx)
  -- Returns False when the block turned out to be stale: the rollback stops
  -- where it is.
  let step [] = pure True
      step ((key, versions) : more) = case versions of
        [] -> modifyIORef' (itChanges tx) (HM.delete key) >> step more
        (top : _)
          | ivDepth top <= depth -> step more
          | otherwise -> case dropWhile ((> depth) . ivDepth) versions of
              [] -> do
                BlockTx.unlock (itBlock tx) (ivLock top) key (ivChange top)
                modifyIORef' (itChanges tx) (HM.delete key)
                step more
              kept@(restored : _) -> do
                modifyIORef' (itChanges tx) (HM.insert key kept)
                BlockTx.modifyLock (itBlock tx) (ivLock top) key (ivChange top) (ivChange restored) Nothing >>= \case
                  Right _ -> step more
                  Left e -> do
                    -- Only a committed sibling can make restoring a change
                    -- fail: it pruned rows the restored change depends on,
                    -- and invalidated this block.  The block is doomed, and
                    -- its accounting no longer has to add up.  Any other
                    -- failure would be a broken invariant; like the C++
                    -- release build, report it and stop rolling back.
                    when (e /= EStaleBlock) $
                      logError ("rollback_to_savepoint: restoring a change failed with " ++ hogDbMessage e)
                    pure False
  finished <- step (HM.toList changes)
  when finished $ do
    modifyIORef' (itBalanceDeltas tx) (HM.mapMaybe (nonEmpty . dropWhile ((> depth) . sbDepth)))
    assertIsValid tx
  where
    nonEmpty [] = Nothing
    nonEmpty vs = Just vs

--------------------------------------------------------------------------------
-- Consistency

-- | In debug mode, check that the transaction's accounting adds up: version
-- depths increase, the storage locked per address matches the changes that
-- lock it, and every balance change equals transfers minus locked storage.
-- A block invalidated by a committed sibling is exempt.
assertIsValid :: InvokeTx -> IO ()
assertIsValid tx = do
  debugOn <- debugChecks
  stale <- BlockTx.isInvalidated (itBlock tx)
  when (debugOn && not stale) $ do
    depth <- readIORef (itDepth tx)
    changes <- readIORef (itChanges tx)
    deltas <- readIORef (itBalanceDeltas tx)
    let require cond what = unless cond (panicIO ("InvokeTX invariant violated: " ++ what))
    require (depth >= 0 && fromIntegral depth <= maxSavepointDepth tx) "savepoint depth within bounds"
    forM_ (HM.elems changes) $ \versions -> do
      let depths = map ivDepth versions
      require (all (<= depth) depths) "version depth at most the current depth"
      require (and (zipWith (>) depths (drop 1 depths))) "version depths strictly increase"
    let locked =
          HM.fromListWith (+) [(itemKeyAddress key, ivLockedStorageCost v) | (key, v : _) <- HM.toList changes]
    forM_ (HM.toList deltas) $ \case
      (addr, top : _) ->
        require (sbTotalLockedStorageAmount top == HM.lookupDefault 0 addr locked) "locked storage matches the changes"
      (addr, []) -> require (HM.lookupDefault 0 addr locked == 0) "no storage locked without accounting"
    forM_ (HM.toList locked) $ \(addr, amount) ->
      require (amount == 0 || HM.member addr deltas) "locked storage has an accounting entry"
    let expected addr = case HM.lookup addr deltas of
          Just (top : _) -> sbManualTransferAmount top - sbTotalLockedStorageAmount top
          _ -> 0
    forM_ (HM.toList changes) $ \case
      (key, v : _) | isAddressBalance key -> case Change.toBalance (ivChange v) of
        Just bal -> require (Change.balanceDelta bal == expected (itemKeyAddress key)) "balance change matches the accounting"
        Nothing -> require False "balance key holds a balance change"
      _ -> pure ()
    forM_ (HM.toList deltas) $ \case
      (addr, _ : _) -> case HM.lookup (makeAddressBalanceItemKey addr) changes of
        Just (v : _) -> case Change.toBalance (ivChange v) of
          Just bal -> require (Change.balanceDelta bal == expected addr) "accounting matches the balance change"
          Nothing -> require False "balance key holds a balance change"
        _ -> require (expected addr == 0) "unreserved accounting nets to zero"
      _ -> pure ()

-- | The number of keys with pending changes.  Tests use it to check that a
-- rolled-back child leaves nothing behind.
changeEntryCountForTesting :: InvokeTx -> IO Int
changeEntryCountForTesting tx = HM.size <$> readIORef (itChanges tx)

balanceEntryCountForTesting :: InvokeTx -> IO Int
balanceEntryCountForTesting tx = HM.size <$> readIORef (itBalanceDeltas tx)
