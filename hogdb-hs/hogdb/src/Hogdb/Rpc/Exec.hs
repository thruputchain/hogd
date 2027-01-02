-- | The RPC program the executors call (@hog_db/rpc_from_exec.h@): pushing
-- and committing transactions, and reading the state a block runs against.
module Hogdb.Rpc.Exec
  ( executorService
  , toRpcError
  , diagnosticLevelFor
  , tryPushNewSubtransactionAs
  ) where

import Control.Monad
import Data.Bits ((.&.))
import Data.ByteString qualified as BS
import Data.IORef
import Data.Set qualified as S
import Data.Time.Clock.POSIX (getPOSIXTime)
import Data.Vector qualified as V
import Hogd.Base.Log
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.Dao qualified as Dao
import Hogdb.Debug
import Hogdb.InvokeTx (BalanceConflict (..), InvokeTx, SyncFailure (..))
import Hogdb.InvokeTx qualified as Tx
import Hogdb.Rpc.Common
import Hogdb.RpcContext
import Hogdb.Status
import Hogdb.Types
import Hogdb.XdrUtil
import System.IO.Unsafe (unsafePerformIO)
import X23.Rpc

-- | What a failed database operation is to the executor.
toRpcError :: HogDbCode -> IO RPCError
toRpcError = \case
  ENotFound -> pure RPCError'kRPCNotFound
  EOverflow -> pure RPCError'kRPCStorageWriteFailed
  EConflict -> pure RPCError'kRPCStorageWriteFailed
  -- A staged item over the store's size limit (an oversized bytestring):
  -- fail this transaction rather than the whole block.
  ETooBig -> pure RPCError'kRPCTransactionFailed
  EStaleBlock -> pure RPCError'kRPCBadBlockID
  e
    | e `elem` [EInvalidExecutorBehavior, EInternal, ECorruption, ENoMemory, EIO] -> do
        logError ("Unrecoverable: received Hogdb error: " ++ show (fromEnum e))
        pure RPCError'kRPCUnrecoverable
    | otherwise -> do
        logError ("Received unhandled error type from RPC: " ++ show (fromEnum e))
        pure RPCError'kRPCTransactionFailed

statusError :: HogDbStatus a -> IO RPCError
statusError = either toRpcError (const (pure RPCError'kRPCNone))

-- | How much to say about a failed push: proposals report conflicts (all of
-- them in debug mode, the first otherwise); validation and viewing nothing.
diagnosticLevelFor :: Bool -> BlockExecutionMode -> DbDiagnosticLevel
diagnosticLevelFor debugOn mode
  | mode /= BlockExecutionMode'kBlockExecutionModeProposal = DbDiagnosticLevel'kDbDiagnosticNone
  | debugOn = DbDiagnosticLevel'kDbDiagnosticAll
  | otherwise = DbDiagnosticLevel'kDbDiagnosticFirst

-- Request one delta; on a storage write failure, also the conflict to
-- report.
requestOne :: InvokeTx -> FlaggedStorageDelta -> IO (RPCError, Maybe DbConflictCode)
requestOne tx fd = do
  let key = makeItemKey fd.addrkey
      addr = mkAddress fd.addrkey.address
      flags = fd.flags
  ret <- case fd.delta of
    StorageDelta'kDeltaTypeBytestringSet bytes -> Tx.requestBytes tx key bytes flags
    StorageDelta'kDeltaTypeNonnegativeIntAdd delta -> Tx.requestNNInt128Add tx key (int128FromXdr delta) flags
    StorageDelta'kDeltaTypeNonnegativeIntSetAdd args ->
      Tx.requestNNInt128SetAdd tx key (int128FromXdr args.set_value) (int128FromXdr args.add_value) flags
    StorageDelta'kDeltaTypeDelete -> Tx.requestDeletion tx key flags
    StorageDelta'kDeltaTypeDeployContract h -> Tx.requestDeployContract tx addr h flags
    StorageDelta'kDeltaTypeAuthDataChange args -> Tx.requestAuthData tx addr args flags
    StorageDelta'kDeltaTypeConsumeUniquifier args -> do
      check (isReplayCache key) "addrkey.key.key_type() == StorageKeyType::ReplayCache"
      Tx.requestConsumeUniquifier tx addr args.uniquifier flags
    StorageDelta'kDeltaTypeOutboundQueueInsert inserts -> Tx.requestOutbox tx key inserts flags
    StorageDelta'kDeltaTypeRetrocausalQueue delta -> Tx.requestRetrocausalQueue tx key delta flags
  err <- statusError ret
  code <- case ret of
    Left e | err == RPCError'kRPCStorageWriteFailed -> Just <$> Tx.conflictReasonFor tx e
    _ -> pure Nothing
  pure (err, code)

commitTransaction :: RpcContext -> BlockID -> TransactionID -> NewContractBatch -> IO RPCError
commitTransaction ctx block txid contracts =
  getInvokeTx ctx block txid >>= \case
    Nothing -> pure RPCError'kRPCBadBlockID
    Just tx -> do
      let close = closeInvokeTx ctx block txid tx
          staleOr other = do
            stale <- isSnapshotReadStale ctx block
            if stale then pure RPCError'kRPCBadBlockID else other
          writeContracts [] = pure (Right ())
          writeContracts (c : cs) = Tx.requestNewContract tx c >>= either (pure . Left) (const (writeContracts cs))
      written <- writeContracts (V.toList contracts)
      case written of
        Left e -> do
          -- The block went stale under a sibling's commit, or the executor
          -- sent a contract over the bound.  Either way, abort just this
          -- transaction; staleness outranks the size guard.
          check (e == EStaleBlock || e == EInvalidExecutorBehavior) "request_new_contract fails only as stale or invalid"
          Tx.abort tx
          close
          staleOr (toRpcError e)
        Right () -> do
          stale <- isSnapshotReadStale ctx block
          if stale
            then Tx.abort tx >> close >> pure RPCError'kRPCBadBlockID
            else
              Tx.commit tx >>= \case
                Left e -> close >> staleOr (toRpcError e)
                Right () -> RPCError'kRPCNone <$ close

abortTransaction :: RpcContext -> BlockID -> TransactionID -> IO RPCError
abortTransaction ctx block txid =
  getInvokeTx ctx block txid >>= \case
    Nothing -> pure RPCError'kRPCBadBlockID
    Just tx -> do
      Tx.abort tx
      closeInvokeTx ctx block txid tx
      pure RPCError'kRPCNone

tryPushNewSubtransaction :: RpcContext -> BlockID -> TransactionID -> StorageDeltaBatch -> Bool -> IO TryPushSubtransactionResult
tryPushNewSubtransaction ctx block txid batch root = do
  debugOn <- debugChecks
  tryPushNewSubtransactionAs debugOn ctx block txid batch root

-- | The push as a debug build (true) or a release build (false) answers it:
-- the two differ in how much they say about a failed push.  The server asks
-- 'debugChecks'; tests ask for each.
tryPushNewSubtransactionAs :: Bool -> RpcContext -> BlockID -> TransactionID -> StorageDeltaBatch -> Bool -> IO TryPushSubtransactionResult
tryPushNewSubtransactionAs debugOn ctx block txid batch root = do
  when debugOn $
    trace ("Trying to push new subtransaction for block " ++ show block ++ " and transaction " ++ show txid)
  getInvokeTx ctx block txid >>= \case
    Nothing -> pure (failed RPCError'kRPCBadBlockID)
    Just tx -> do
      let level = diagnosticLevelFor debugOn (Tx.executionMode tx)
          collectAll = level == DbDiagnosticLevel'kDbDiagnosticAll
          limit = fromIntegral (Tx.maxSavepointDepth tx) :: Int
      headDepth <- Tx.getSavepointHead tx
      if
        -- Only the root push may take the last savepoint, so a push past
        -- the limit is misbehavior.
        | headDepth >= limit -> pure (failed RPCError'kRPCUnrecoverable)
        -- Any other push that would take it fails like a lost lock
        -- conflict, with no diagnostic: the proposer's TryInvoke fails and
        -- validators replay that.
        | not root && headDepth + 1 >= limit -> pure (TryPushSubtransactionResult'kRPCStorageWriteFailed DbConflictResult'kDbDiagnosticNone)
        | otherwise -> do
            depth <- Tx.createSavepoint tx
            when debugOn $ do
              -- The executor sends at most one delta per key per push.
              let keys = map (\d -> d.addrkey) (V.toList batch)
              check (S.size (S.fromList keys) == length keys) "one delta per key per subtransaction"
            conflicts <- newIORef []
            let record addrkey code = modifyIORef' conflicts (DbConflictDiagnostic {addrkey = addrkey, code = code} :)
                balanceKey addr = AddressAndKey {address = addr, key = StorageKey'FreeNativeTokenBalance}
                failWith err = do
                  Tx.rollbackToSavepoint tx (depth - 1)
                  if err /= RPCError'kRPCStorageWriteFailed
                    then pure (failed err)
                    else do
                      recorded <- reverse <$> readIORef conflicts
                      pure . TryPushSubtransactionResult'kRPCStorageWriteFailed $ case level of
                        DbDiagnosticLevel'kDbDiagnosticFirst ->
                          -- The last one recorded; only one ever is.
                          DbConflictResult'kDbDiagnosticFirst (lastOr recorded)
                        DbDiagnosticLevel'kDbDiagnosticAll -> DbConflictResult'kDbDiagnosticAll (V.fromList recorded)
                        _ -> DbConflictResult'kDbDiagnosticNone
                -- Left: the reply to send now.  Right: whether an earlier
                -- delta conflicted (when collecting them all).
                requestAll [] conflicted = pure (Right conflicted)
                requestAll (fd : rest) conflicted = do
                  (err, code) <- requestOne tx fd
                  if
                    | err == RPCError'kRPCNone -> requestAll rest conflicted
                    -- Not a conflict (a stale block, executor misbehavior):
                    -- stop at once, in every mode, with no diagnostics.
                    | err /= RPCError'kRPCStorageWriteFailed -> do
                        when debugOn $ trace ("Failed to request delta: " ++ show fd.addrkey ++ " " ++ show err)
                        Left <$> failWith err
                    | otherwise -> do
                        when debugOn $ trace ("Failed to request delta: " ++ show fd.addrkey ++ " " ++ show err)
                        mapM_ (record fd.addrkey) code
                        if collectAll
                          then -- Best effort: keep evaluating the rest
                          -- against what survives, and roll back once.
                            requestAll rest True
                          else Left <$> failWith err
            requestAll (V.toList batch) False >>= \case
              Left reply -> pure reply
              Right conflicted ->
                Tx.syncBalanceLocks tx collectAll >>= \case
                  Left failure -> do
                    when debugOn $
                      trace ("Failed to acquire balance locks after batch of deltas: " ++ hogDbMessage (syncError failure))
                    err <- toRpcError (syncError failure)
                    if err /= RPCError'kRPCStorageWriteFailed
                      then failWith err
                      else do
                        if collectAll
                          then forM_ (syncConflicts failure) (\bc -> record (balanceKey (conflictAddress bc)) (conflictCode bc))
                          else do
                            reason <- Tx.conflictReasonFor tx (syncError failure)
                            forM_ (syncFirstAddress failure) (\addr -> record (balanceKey addr) reason)
                        failWith RPCError'kRPCStorageWriteFailed
                  Right ()
                    | conflicted -> failWith RPCError'kRPCStorageWriteFailed
                    | otherwise -> do
                        Tx.assertIsValid tx
                        pure (TryPushSubtransactionResult'default RPCError'kRPCNone)
  where
    failed = TryPushSubtransactionResult'default
    lastOr recorded = case reverse recorded of
      (d : _) -> d
      [] -> def_DbConflictDiagnostic

popSubtransactions :: RpcContext -> BlockID -> TransactionID -> Word32 -> IO RPCError
popSubtransactions ctx block txid popcount =
  getInvokeTx ctx block txid >>= \case
    Nothing -> pure RPCError'kRPCBadBlockID
    Just tx -> do
      headDepth <- Tx.getSavepointHead tx
      if headDepth < fromIntegral popcount
        then do
          logError ("Failed to pop subtransactions: head < popcount: " ++ show headDepth ++ " < " ++ show popcount)
          pure RPCError'kRPCUnrecoverable
        else RPCError'kRPCNone <$ Tx.rollbackToSavepoint tx (headDepth - fromIntegral popcount)

-- Answer a read for a block: the read comes first, then the staleness
-- check, so that a reply never carries data a sibling's commit changed.
snapshotRead :: RpcContext -> BlockID -> IO (HogDbStatus a) -> (RPCError -> r) -> (a -> IO (Either RPCError r)) -> IO r
snapshotRead ctx block readIt onError onValue = do
  result <- readIt
  stale <- isSnapshotReadStale ctx block
  if stale
    then pure (onError RPCError'kRPCBadBlockID)
    else case result of
      Left e -> onError <$> toRpcError e
      Right v -> either onError Prelude.id <$> onValue v

-- The block id is otherwise ignored: only the latest committed state can
-- be read.
getSnapshotItem :: RpcContext -> BlockID -> AddressAndKey -> IO ExpectedStorageItem
getSnapshotItem ctx block addrkey
  | isAddressBalance key =
      snapshotRead ctx block (Dao.readAddressBalance dao addr) failed $ \v ->
        pure (Right (ok (WireStorageItem'kItemTypeNonnegativeInt (int128ToXdr v))))
  | isAddressAuthData key =
      snapshotRead ctx block (Dao.readAddressAuthData dao addr) failed $ \auth ->
        pure (Right (ok (WireStorageItem'kItemTypeAuthData auth)))
  | isOutbox key = do
      -- Nothing is ever stored at an outbox key, and an executor never reads
      -- one.
      stale <- isSnapshotReadStale ctx block
      if stale
        then pure (failed RPCError'kRPCBadBlockID)
        else failed <$> toRpcError EInvalidExecutorBehavior
  | otherwise =
      snapshotRead ctx block (Dao.readContractDataItem dao key) failed $ \item ->
        wireItemOfContractData "" item >>= \case
          Right wire -> pure (Right (ok wire))
          Left e -> Left <$> toRpcError e
  where
    dao = getDao ctx
    key = makeItemKey addrkey
    addr = itemKeyAddress key
    ok = ExpectedStorageItem'kRPCNone
    failed = ExpectedStorageItem'default

-- The reply is the discriminant followed by the stored row, which is the
-- encoding of the contract already: it goes out unparsed, and the
-- executor's decode is what rejects a corrupt one.
getContract :: RpcContext -> BlockID -> SHA256Hash -> IO ByteString
getContract ctx block h =
  snapshotRead ctx block (Dao.readContractCode (getDao ctx) h) failed $ \code ->
    if BS.length code .&. 3 /= 0
      then do
        -- Every XDR encoding is a multiple of four bytes long.
        logError ("persistent contract row of " ++ show (BS.length code) ++ " bytes is not an XDR encoding")
        Left <$> toRpcError ECorruption
      else pure (Right (encode RPCError'kRPCNone <> code))
  where
    failed = encode

getDeployment :: RpcContext -> BlockID -> ContractAddress -> IO ExpectedDeployment
getDeployment ctx block address =
  snapshotRead ctx block (Dao.readAddressMetadata (getDao ctx) (mkAddress address)) ExpectedDeployment'default $
    pure . Right . ExpectedDeployment'kRPCNone

getNextRetrocausalQueueBlock :: RpcContext -> BlockID -> AddressAndKey -> Word64 -> IO ExpectedRetrocausalQueueBlock
getNextRetrocausalQueueBlock ctx block addrkey start =
  snapshotRead ctx block (Dao.readRetrocausalQueueBlock (getDao ctx) (makeItemKey addrkey) start) ExpectedRetrocausalQueueBlock'default $
    pure . Right . ExpectedRetrocausalQueueBlock'kRPCNone

getConcurrentRetrocausalQueueEntry :: RpcContext -> BlockID -> AddressAndKey -> Word32 -> IO ExpectedQueueEntry
getConcurrentRetrocausalQueueEntry ctx block addrkey index =
  getBlockTx ctx block True >>= \case
    Nothing -> pure (failed RPCError'kRPCBadBlockID)
    Just arc -> do
      -- The entry is copied out, so the reference need not outlive this.
      reply <- do
        stale <- BlockTx.isInvalidated (arcBlock arc)
        if stale
          then pure (failed RPCError'kRPCBadBlockID)
          else
            BlockTx.getConcurrentRcqEntry (arcBlock arc) (makeItemKey addrkey) index >>= \case
              Left e -> failed <$> toRpcError e
              Right Nothing -> pure (failed RPCError'kRPCNotFound)
              Right (Just entry) -> do
                check (BS.length entry <= kQueueEntryMaxLen) "entry.size() <= kQueueEntryMaxLen"
                pure (ExpectedQueueEntry'kRPCNone entry)
      removable <- releaseReference arc
      when removable (removeShutdownBlockTx ctx block)
      pure reply
  where
    failed = ExpectedQueueEntry'default

-- Serving is decided off the committed tip alone, keyed on the height the
-- caller opened its block with, so this cannot race the block's creation.
getDbTip :: RpcContext -> BlockID -> BlockHeight -> IO ExpectedDBTip
getDbTip ctx block height = do
  waitForNoCommitPublishing ctx
  tip <- getTip ctx
  let tipHeight = tip.value.proposal_header.block_height
  if
    -- The chain has moved to or past the caller's block: it is dead.
    -- Routine for staleness probes, so not logged.
    | tipHeight >= height -> pure (failed RPCError'kRPCBadBlockID)
    -- Still below with no commit in flight: the block's parent never
    -- committed.
    | tipHeight < height - 1 -> do
        logError $
          "get_db_tip for block "
            ++ show block
            ++ " at height "
            ++ show height
            ++ ": committed tip is at "
            ++ show tipHeight
        pure (failed RPCError'kRPCBadBlockID)
    -- The tip is the requested block itself.
    | tip.id == block -> pure (failed RPCError'kRPCBadBlockID)
    | otherwise -> pure (ExpectedDBTip'kRPCNone tip)
  where
    failed = ExpectedDBTip'default

-- | Ids for blocks this process opens itself.  Scheduler ids and these
-- come from the same clock but end in different low bits, so the two never
-- collide (@hogd/base/block_id.h@).
generateViewSnapshotId :: IO BlockID
generateViewSnapshotId = do
  now <- getPOSIXTime
  let ns = max 0 (floor (now * 1000000000)) :: Word64
      reading = ns - ns `rem` laneCount
  atomicModifyIORef' lastGenerated $ \prev ->
    let base = max reading (prev + laneCount) in (base, base + viewSnapshotLane)
  where
    laneCount = 2
    viewSnapshotLane = 1

{-# NOINLINE lastGenerated #-}
lastGenerated :: IORef Word64
lastGenerated = unsafePerformIO (newIORef 0)

openViewingSnapshotRpc :: RpcContext -> IO ExpectedViewingSnapshot
openViewingSnapshotRpc ctx = do
  block <- generateViewSnapshotId
  openViewingSnapshot ctx block >>= \case
    Left e -> ExpectedViewingSnapshot'default <$> toRpcError e
    Right snapshot -> pure (ExpectedViewingSnapshot'kRPCNone snapshot)

closeViewingSnapshot :: RpcContext -> BlockID -> IO RPCError
closeViewingSnapshot ctx block =
  getBlockTx ctx block False >>= \case
    Nothing -> pure RPCError'kRPCBadBlockID
    Just arc -> do
      removable <- initiateShutdown arc
      when removable (removeShutdownBlockTx ctx block)
      pure RPCError'kRPCNone

-- | The executor-facing service over a context.
executorService :: RpcContext -> Service
executorService ctx =
  mkService
    "DatabaseToExecutorInterfaceV1"
    databaseToExecutorInterfaceV1'commit_transaction.procProgram
    databaseToExecutorInterfaceV1'commit_transaction.procVersion
    [ Handler databaseToExecutorInterfaceV1'try_push_new_subtransaction $ \(b, t, batch, root) ->
        Now <$> tryPushNewSubtransaction ctx b t batch root
    , Handler databaseToExecutorInterfaceV1'commit_transaction $ \(b, t, contracts) ->
        Now <$> commitTransaction ctx b t contracts
    , Handler databaseToExecutorInterfaceV1'abort_transaction $ \(b, t) -> Now <$> abortTransaction ctx b t
    , Handler databaseToExecutorInterfaceV1'pop_subtransactions $ \(b, t, n) -> Now <$> popSubtransactions ctx b t n
    , Handler databaseToExecutorInterfaceV1'get_snapshot_item $ \(b, k) -> Now <$> getSnapshotItem ctx b k
    , Handler databaseToExecutorInterfaceV1'get_next_retrocausal_queue_block $ \(b, k, n) ->
        Now <$> getNextRetrocausalQueueBlock ctx b k n
    , Handler databaseToExecutorInterfaceV1'get_concurrent_retrocausal_queue_entry $ \(b, k, i) ->
        Now <$> getConcurrentRetrocausalQueueEntry ctx b k i
    , Handler (rawResult databaseToExecutorInterfaceV1'get_contract) $ \(b, h) -> Now <$> getContract ctx b h
    , Handler databaseToExecutorInterfaceV1'get_deployment $ \(b, a) -> Now <$> getDeployment ctx b a
    , Handler databaseToExecutorInterfaceV1'get_db_tip $ \(b, h) -> afterPublication ctx (getDbTip ctx b h)
    , Handler databaseToExecutorInterfaceV1'open_viewing_snapshot $ \() ->
        afterPublication ctx (openViewingSnapshotRpc ctx)
    , Handler databaseToExecutorInterfaceV1'close_viewing_snapshot $ \b -> Now <$> closeViewingSnapshot ctx b
    ]
