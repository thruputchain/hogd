-- | The RPC program the scheduler calls (@hog_db/rpc_from_sched.h@): the
-- life of a block (open, close, commit or abandon), genesis load, and
-- native-token ages.
--
-- A valid sequence is create, executor traffic, close, commit; or create,
-- executor traffic, abandon.
module Hogdb.Rpc.Sched
  ( SchedRpc
  , newSchedRpc
  , schedService
  , commitBlock
  ) where

import Control.Exception (finally)
import Control.Monad
import Data.IORef
import Data.Vector qualified as V
import Hogd.Base.Bytes (encodeBase64, encodeHex)
import Hogd.Base.Log
import Hogd.Base.Panic
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Health qualified as Health
import Hogd.Protocol
import Hogdb.BlockIdManager
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.Dao qualified as Dao
import Hogdb.Debug
import Hogdb.Genesis
import Hogdb.Invariant (enableDebugInvariants)
import Hogdb.InvokeTx (SyncFailure (..))
import Hogdb.InvokeTx qualified as Tx
import Hogdb.RpcContext
import Hogdb.Status
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import X23.Rpc

data SchedRpc = SchedRpc
  { schedCtx :: !RpcContext
  , schedBlockIds :: !BlockIdManager
    -- ^ Consulted in debug mode only.
  }

newSchedRpc :: RpcContext -> IO SchedRpc
newSchedRpc ctx = do
  ids <- newBlockIdManager
  debugOn <- debugChecks
  when debugOn $ do
    tip <- getTip ctx
    when (tip.id /= maxBound) (logBlockIdTip ids tip.id)
  pure (SchedRpc ctx ids)

whenDebug :: IO () -> IO ()
whenDebug act = debugChecks >>= \on -> when on act

toDbResult :: HogDbStatus a -> IO DbSchedResult
toDbResult = \case
  Right _ -> pure DbSchedResult'DbSchedResultOK
  Left e -> do
    logError ("to_db_result error: " ++ hogDbMessage e)
    pure DbSchedResult'DbSchedResultError

getNativeTokenAges :: SchedRpc -> ContractAddressBatch -> IO NativeTokenAgeResults
getNativeTokenAges rpc = V.mapM $ \address ->
  Dao.readAddressAverageNativeTokenAge (getDao (schedCtx rpc)) (mkAddress address) >>= \case
    Right age -> pure (NativeTokenAgeResult'DbSchedResultOK age)
    Left e -> do
      warn ("Failed to read native-token age for address " ++ encodeHex address ++ ": " ++ hogDbMessage e)
      pure (NativeTokenAgeResult'default DbSchedResult'DbSchedResultError)

-- One pass of writes to the store: it must not overlap a commit's sync.
writeNativeTokenAges :: SchedRpc -> NativeTokenAgeBatch -> IO DbSchedResult
writeNativeTokenAges rpc ages = withRamdbWritePass (schedCtx rpc) (go (V.toList ages))
  where
    go [] = pure DbSchedResult'DbSchedResultOK
    go (age : rest) =
      Dao.writeAddressAverageNativeTokenAge (getDao (schedCtx rpc)) age >>= \case
        Right () -> go rest
        Left _ -> pure DbSchedResult'DbSchedResultError

-- The block id must be the last committed block, which shows the scheduler
-- and the database to be in step.
getAddressAuthData :: SchedRpc -> BlockID -> ContractAddressBatch -> IO DbAddressAuthDataBatchResult
getAddressAuthData rpc blockId accounts = do
  let dao = getDao (schedCtx rpc)
      failed = DbAddressAuthDataBatchResult'default DbSchedResult'DbSchedResultError
  Dao.readDbTip dao >>= \case
    Right tip | tip.id == blockId -> do
      let committedHeight = tip.value.proposal_header.block_height
          go [] acc = pure (DbAddressAuthDataBatchResult'DbSchedResultOK (V.fromList (reverse acc)))
          go (account : rest) acc =
            Dao.readAddressAuthData dao (mkAddress account) >>= \case
              Left _ -> pure failed
              Right auth
                -- A commit applies its rows before it writes the tip, so a
                -- row of the next block can be read while the tip still
                -- names this one.
                | auth.last_written_height > committedHeight -> pure failed
                | otherwise -> go rest (auth : acc)
      go (V.toList accounts) []
    _ -> pure failed

-- | Commit a closed block: apply its change set, advance the tip, and make
-- both durable.  The whole of it is one pass of writes to the store, ending
-- in the sync.
commitBlock :: SchedRpc -> BlockID -> ConsensusValue -> BlockArc -> StorageLongHash -> IO (HogDbStatus ())
commitBlock rpc bid value arc dbHash = withRamdbWritePass ctx $ do
  -- Installed and cleared inside the write pass: other passes read them.
  whenDebug $ do
    model <- getCostModel ctx
    enableDebugInvariants dao model (getShardIdentity ctx)
  go `finally` Dao.clearInvariants dao
  where
    ctx = schedCtx rpc
    dao = getDao ctx
    go = do
      tip <- getTip ctx
      invalidated <- BlockTx.isInvalidated (arcBlock arc)
      if
        | tip.id == bid -> do
            logError ("tried to commit the same block '" ++ show bid ++ "' more than once")
            pure (Left EExists)
        | invalidated -> do
            logError ("tried to commit already-invalidated block '" ++ show bid ++ "'")
            pure (Left EInternal)
        | otherwise -> do
            idle <- initiateShutdown arc
            if not idle
              then do
                logError ("Started to commit block '" ++ show bid ++ "' while there were still outstanding references")
                pure (Left EInternal)
              else publishAndSync `finally` removeShutdownBlockTx ctx bid
    -- Siblings are invalidated before the tip is updated, and no snapshot
    -- opens until the tip matches the newly committed data.  A failed commit
    -- does not undo the invalidation: the store cannot be rolled back, so
    -- every open block is invalid anyway.
    publish = withCommitPublication ctx bid $ do
      BlockTx.commit (arcBlock arc) >>= \case
        Left e -> pure (Left e)
        Right () -> do
          ok <- Dao.checkInvariants dao
          if ok
            then updateDbTip ctx bid value dbHash
            else Left EInternal <$ logError "invariants check failed!!!"
    publishAndSync =
      publish >>= \case
        Left e -> pure (Left e)
        Right () -> do
          -- Writes have quiesced, so this is also the point to snapshot
          -- when enough log lies beyond the last snapshot.
          recommended <- Dao.snapshotRecommended dao
          (if recommended then Dao.commitAndSnapshot dao else Dao.commit dao) >>= \case
            Left e -> pure (Left e)
            Right lsn -> do
              committed <- getTip ctx
              let header = committed.value.proposal_header
              info $
                "committed block "
                  ++ show bid
                  ++ ": txs_hash='"
                  ++ encodeBase64 header.txs_hash
                  ++ "' events_hash='"
                  ++ encodeBase64 header.events_hash
                  ++ "', db_hash='"
                  ++ encodeBase64 committed.storage_long_hash
                  ++ "', height='"
                  ++ show header.block_height
                  ++ "', lsn='"
                  ++ show lsn
              check (header.block_height /= -1) "committed tip has a height"
              -- Recovery to a height finds the block at height h as the
              -- commit with LSN h, so each block, genesis included, makes
              -- exactly one commit.
              check (lsn == fromIntegral header.block_height + 1) "one commit per block"
              pure (Right ())

createSnapshot :: SchedRpc -> BlockID -> BlockID -> BlockExecutionMode -> IO DbSchedResult
createSnapshot rpc parent new mode = do
  whenDebug (logBlockOpen (schedBlockIds rpc) parent new)
  openBlockTxAtParent (schedCtx rpc) parent new mode >>= \case
    Left EStaleBlock -> do
      logError ("parent_id " ++ show parent ++ " is not the last committed block")
      pure DbSchedResult'DbSchedResultInvalidParentId
    r -> toDbResult r

blockOk :: RpcContext -> StorageShortHash -> StorageLongHash -> IO DbBlockResult
blockOk ctx shortHash longHash = do
  tip <- getTip ctx
  model <- getCostModel ctx
  pure . DbBlockResult'DbSchedResultOK $
    DbBlockOk
      { storage_hash = shortHash
      , storage_long_hash = longHash
      , config_hash_preimage = makeConfigHashPreimage model tip.network_config tip.default_wallet
      }

blockFailed :: DbBlockResult
blockFailed = DbBlockResult'default DbSchedResult'DbSchedResultError

commitSnapshot :: SchedRpc -> BlockID -> ConsensusValue -> IO DbBlockResult
commitSnapshot rpc bid value = do
  let ctx = schedCtx rpc
  whenDebug (logBlockCommit (schedBlockIds rpc) bid)
  getBlockTx ctx bid False >>= \case
    Nothing -> pure blockFailed
    Just arc ->
      takeDbHash ctx bid >>= \case
        Nothing -> do
          logError ("dbsched_commit_snapshot called before close for block " ++ show bid)
          pure blockFailed
        Just dbHash ->
          commitBlock rpc bid value arc dbHash >>= \case
            Left _ -> pure blockFailed
            Right () -> do
              tip <- getTip ctx
              Health.setCurrentBlockHeight tip.value.proposal_header.block_height
              blockOk ctx tip.value.proposal_header.storage_hash tip.storage_long_hash

abandonSnapshot :: SchedRpc -> BlockID -> IO DbSchedResult
abandonSnapshot rpc bid = do
  whenDebug (logBlockAbandon (schedBlockIds rpc) bid)
  getBlockTx (schedCtx rpc) bid False >>= \case
    Nothing -> pure DbSchedResult'DbSchedResultError
    Just arc -> do
      -- Removal also drops any state hash cached for the block.
      removable <- initiateShutdown arc
      when removable (removeShutdownBlockTx (schedCtx rpc) bid)
      pure DbSchedResult'DbSchedResultOK

-- No more transactions will be added to the block.  The reply carries the
-- state hash the block produces, which a proposal needs.
closeSnapshot :: SchedRpc -> BlockID -> IO DbBlockResult
closeSnapshot rpc bid = do
  let ctx = schedCtx rpc
  whenDebug (logBlockClose (schedBlockIds rpc) bid)
  getBlockTx ctx bid False >>= \case
    Nothing -> pure blockFailed
    Just arc -> do
      tip <- getTip ctx
      BlockTx.close (arcBlock arc) tip.storage_long_hash >>= \case
        Left _ -> pure blockFailed
        Right dbHash -> do
          cacheDbHash ctx bid dbHash
          blockOk ctx (sha256 dbHash) dbHash

loadGenesisConfiguration :: SchedRpc -> GenesisConfiguration -> ConsensusValue -> IO DbSchedResult
loadGenesisConfiguration rpc genesis value = do
  let ctx = schedCtx rpc
      dao = getDao ctx
      refuse msg = DbSchedResult'DbSchedResultError <$ logError msg
  tip <- getTip ctx
  if tip.value.proposal_header.block_height /= -1
    then refuse "Genesis block can only be loaded if the database has no blocks"
    else case genesisLoadRejection genesis value of
      Just why -> refuse why
      Nothing -> do
        setDefaultWallet ctx genesis.default_wallet
        setNetworkConfig ctx genesis.network_config
        let model = Cost.fromXdr genesis.storage_cost_model
        initializeCostModel ctx model
        Dao.writeCostModel dao model >>= \case
          Left e -> refuse ("failed to write genesis cost model: " ++ hogDbMessage e)
          Right () -> do
            -- Only what the ceremony cannot create for itself is installed
            -- here: the root and native contracts, their deployments, and
            -- the root auth record ordinary verification requires.
            failure <- newIORef False
            let failed msg = logError msg >> writeIORef failure True
            forM_ (genesisExecutionPrerequisites genesis) $ \case
              GenesisContract contract ->
                let bytes = encode contract
                 in Dao.writeContractCode dao (sha256 bytes) bytes
                      >>= either (failed . ("failed to write genesis contract: " ++) . hogDbMessage) pure
              GenesisDeployment address h
                -- The null address stays the "nothing lives here" sentinel.
                | address == kNullContractAddress -> failed "genesis deploys a contract at the reserved null address"
                | otherwise ->
                    Dao.writeAddressMetadata dao (mkAddress address) h
                      >>= either (failed . ("failed to write genesis deployment: " ++) . hogDbMessage) pure
              GenesisAuthData address auth ->
                Dao.writeAddressAuthData dao (mkAddress address) auth
                  >>= either (failed . ("failed to write genesis auth: " ++) . hogDbMessage) pure
            anyFailed <- readIORef failure
            if anyFailed then pure DbSchedResult'DbSchedResultError else commitGenesis
  where
    commitGenesis = do
      let ctx = schedCtx rpc
          dao = getDao ctx
          refuse msg = DbSchedResult'DbSchedResultError <$ logError msg
      whenDebug (logBlockIdTip (schedBlockIds rpc) kGenesisBlockID)
      baseHash <- Dao.computeFullDbHash dao
      openBlockTx ctx kGenesisBlockID BlockExecutionMode'kBlockExecutionModeProposal >>= \case
        Left e -> refuse ("failed to open genesis block: " ++ hogDbMessage e)
        Right arc ->
          getInvokeTx ctx kGenesisBlockID 0 >>= \case
            Nothing -> panicIO "CHECK failed: the genesis transaction exists"
            Just tx ->
              Tx.syncBalanceLocks tx False >>= \case
                Left failure -> refuse ("failed to sync genesis balance locks: " ++ hogDbMessage (syncError failure))
                Right () ->
                  Tx.commit tx >>= \case
                    Left e -> refuse ("failed to commit genesis transaction: " ++ hogDbMessage e)
                    Right () ->
                      BlockTx.close (arcBlock arc) baseHash >>= \case
                        Left e -> refuse ("genesis close failed: " ++ hogDbMessage e)
                        Right dbHash -> do
                          closeInvokeTx ctx kGenesisBlockID 0 tx
                          let header = set @"storage_hash" (sha256 dbHash) value.proposal_header
                          result <- toDbResult =<< commitBlock rpc kGenesisBlockID (set @"proposal_header" header value) arc dbHash
                          when (result == DbSchedResult'DbSchedResultOK) $
                            Health.setCurrentBlockHeight kGenesisBlockHeight
                          recomputed <- Dao.computeFullDbHash dao
                          check (recomputed == dbHash) "the genesis state hash matches a full recomputation"
                          pure result

-- The tip as stored, not as held in memory.
getTipRpc :: SchedRpc -> IO DbTipResult
getTipRpc rpc =
  Dao.readDbTip (getDao (schedCtx rpc)) >>= \case
    Right tip -> pure (DbTipResult'DbSchedResultOK tip)
    Left _ -> pure (DbTipResult'default DbSchedResult'DbSchedResultError)

-- | The scheduler-facing service.
schedService :: SchedRpc -> Service
schedService rpc =
  dbSched1Service
    DbSched1
      { dbsched_null = pure (Now ())
      , dbsched_get_address_auth_data = \bid accounts -> Now <$> getAddressAuthData rpc bid accounts
      , dbsched_get_native_token_ages = \addresses -> Now <$> getNativeTokenAges rpc addresses
      , dbsched_write_native_token_ages = \ages -> Now <$> writeNativeTokenAges rpc ages
      , -- Opening waits out a commit publication if there is one; the
        -- connection serves other calls meanwhile.
        dbsched_create_snapshot = \parent new mode -> do
          publishing <- isCommitPublishing (schedCtx rpc)
          if publishing
            then pure (Later (createSnapshot rpc parent new mode))
            else Now <$> createSnapshot rpc parent new mode
      , dbsched_commit_snapshot = \bid value -> Now <$> commitSnapshot rpc bid value
      , dbsched_close_snapshot = \bid -> Now <$> closeSnapshot rpc bid
      , dbsched_abandon_snapshot = \bid -> Now <$> abandonSnapshot rpc bid
      , dbsched_load_genesis_configuration = \genesis value -> Now <$> loadGenesisConfiguration rpc genesis value
      , dbsched_get_tip = Now <$> getTipRpc rpc
      }
