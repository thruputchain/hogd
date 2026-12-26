-- | The state shared by every RPC the database serves
-- (@hog_db/rpc_context.h@): the committed tip, the open blocks and
-- transactions, and the machinery that publishes a commit.
--
-- = Block lifetime
--
-- Open blocks are reference counted.  Each transaction holds a reference to
-- its block.  A block lives until it has been shut down (closing a viewing
-- snapshot, abandoning, or committing shuts it down) /and/ its last
-- reference is released; whichever happens last removes it.  A block being
-- committed must have no transactions left; an abandoned one may, and goes
-- away when the last of them closes.
--
-- = Commit publication
--
-- A commit applies its rows to the live database before it advances the
-- tip, so for a moment the data is one block ahead of the tip.  The commit
-- holds the publication flag across that window.  Readers that must see the
-- tip and the data agree either wait for the flag to clear
-- ('waitForNoCommitPublishing') or check afterwards that nothing moved
-- ('isCommittedReadStale').
module Hogdb.RpcContext
  ( RpcContext
  , newRpcContext
  , closeRpcContext
    -- * Tip
  , getDao
  , getTip
  , setTip
  , hasCommittedTip
  , getHeightThreadsafe
  , updateDbTip
  , setNetworkConfig
  , setDefaultWallet
    -- * Configuration
  , getCostModel
  , initializeCostModel
  , getShardIdentity
  , getAuthSubscriptions
  , getSchedClient
  , withRamdbWritePass
    -- * Blocks
  , BlockArc
  , arcBlock
  , initiateShutdown
  , releaseReference
  , openBlockTx
  , openBlockTxAtParent
  , openViewingSnapshot
  , getBlockTx
  , removeShutdownBlockTx
  , invalidateSiblings
  , isSnapshotReadStale
    -- * Transactions
  , getInvokeTx
  , closeInvokeTx
    -- * Closed blocks awaiting commit
  , cacheDbHash
  , takeDbHash
    -- * Commit publication
  , isCommittedReadStale
  , isCommitPublishing
  , waitForNoCommitPublishing
  , withCommitPublication
  ) where

import Control.Concurrent.MVar
import Control.Concurrent.STM hiding (check)
import Control.Exception (bracket_)
import Control.Monad
import Data.HashMap.Strict (HashMap)
import Data.HashMap.Strict qualified as HM
import Data.IORef
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as M
import Hogd.Base.Log
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.AuthSubscriptions
import Hogdb.BackgroundCommit
import Hogdb.BlockTx (BlockTx)
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.ChangeSet (emptyDbHash)
import Hogdb.Dao (Dao)
import Hogdb.Dao qualified as Dao
import Hogdb.Invariant (kSingleShardIdentity)
import Hogdb.InvokeTx (InvokeTx)
import Hogdb.InvokeTx qualified as InvokeTx
import Hogdb.NetworkConfigParams (NetworkConfigParams)
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.Types
import X23.Rpc (Stream)

-- | An open block and its reference count.
data BlockArc = BlockArc
  { arcBlock :: !BlockTx
  , arcState :: !(IORef ArcState)
  }

data ArcState = ArcState {arcRefs :: !Int, arcShutdown :: !Bool}

-- Fails only once the block is shutting down.
tryAcquireReference :: BlockArc -> IO Bool
tryAcquireReference arc = atomicModifyIORef' (arcState arc) $ \s ->
  if arcShutdown s then (s, False) else (s {arcRefs = arcRefs s + 1}, True)

-- | Drop a reference; true when the block can now be removed (it is shut
-- down and this was the last reference).
releaseReference :: BlockArc -> IO Bool
releaseReference arc = atomicModifyIORef' (arcState arc) $ \s ->
  let s' = s {arcRefs = arcRefs s - 1} in (s', arcShutdown s' && arcRefs s' == 0)

-- | Stop new references to the block; true when it can be removed at once
-- (no references outstanding).  False if it was already shutting down.
initiateShutdown :: BlockArc -> IO Bool
initiateShutdown arc = atomicModifyIORef' (arcState arc) $ \s ->
  if arcShutdown s then (s, False) else (s {arcShutdown = True}, arcRefs s == 0)

-- | The tip and the parameters its network configuration puts in force.
data TipState = TipState
  { tsTip :: !DbTip
  , tsParams :: !NetworkConfigParams
  }

data Blocks = Blocks
  { blockTxes :: !(HashMap BlockTXID BlockArc)
  , dbHashes :: !(Map BlockTXID StorageLongHash)
    -- ^ State hashes of closed blocks waiting for their commit.
  }

data RpcContext = RpcContext
  { ctxDao :: !Dao
  , ctxTip :: !(MVar TipState)
  , ctxCommittedId :: !(IORef BlockTXID)
    -- ^ Mirrors the tip's id (and height, below) for the staleness check
    -- every executor read makes, without taking the tip's lock.
  , ctxCommittedHeight :: !(IORef BlockHeight)
  , ctxCostModel :: !(IORef (Maybe StorageCostModel))
  , ctxBlocks :: !(MVar Blocks)
  , ctxWritePass :: !(MVar ())
  , ctxPublishing :: !(TVar Bool)
  , ctxInvokeTxes :: !(IORef (HashMap InvokeTxKey InvokeTx))
  , ctxSchedClient :: !(Maybe Stream)
  , ctxAuthSubscriptions :: !AuthSubscriptions
  , ctxCommitWorker :: !BackgroundCommitWorker
  }

-- | The tip of a database with no blocks: height -1 under the id no block
-- can have.
pristineTip :: DbTip
pristineTip =
  set @"id" maxBound
    . set @"storage_long_hash" emptyDbHash
    . set @"value" (set @"proposal_header" (set @"block_height" (-1) def_ProposalHeader) def_ConsensusValue)
    $ def_DbTip

-- | Build the context over a database.  If the database holds a tip, the
-- context starts from it; the recovered row is untrusted, so a
-- configuration that is not canonical stops the process with a clear
-- message here rather than deep inside the parameter code.
newRpcContext :: Dao -> Maybe Stream -> IO RpcContext
newRpcContext dao sched = do
  recovered <- Dao.readDbTip dao
  initial <- case recovered of
    Right tip -> do
      unless (Params.isCanonical (configV0 tip.network_config)) $
        panicIO "recovered DbTip network config is not canonical (parameter ids must be a gapless prefix from 0)"
      pure (TipState tip (Params.fromConfig (configV0 tip.network_config)))
    Left ENotFound -> pure (TipState pristineTip Params.defaultParams)
    Left e -> panicIO ("failed to read DbTip: " ++ hogDbMessage e)
  subs <- newAuthSubscriptions kMaxKeyChangesPerChunk
  worker <- newBackgroundCommitWorker subs sched kMaxDeltasPerChunk
  RpcContext dao
    <$> newMVar initial
    <*> newIORef (tsTip initial).id
    <*> newIORef (tsTip initial).value.proposal_header.block_height
    <*> newIORef Nothing
    <*> newMVar (Blocks HM.empty M.empty)
    <*> newMVar ()
    <*> newTVarIO False
    <*> newIORef HM.empty
    <*> pure sched
    <*> pure subs
    <*> pure worker

-- | Stop the background publisher.  For tests; the server never stops.
closeRpcContext :: RpcContext -> IO ()
closeRpcContext = stopBackgroundCommitWorker . ctxCommitWorker

configV0 :: NetworkConfig -> NetworkConfigV0
configV0 (NetworkConfig'0 c) = c

getDao :: RpcContext -> Dao
getDao = ctxDao

getTip :: RpcContext -> IO DbTip
getTip ctx = tsTip <$> readMVar (ctxTip ctx)

hasCommittedTip :: DbTip -> Bool
hasCommittedTip tip = tip.value.proposal_header.block_height >= 0

setTip :: RpcContext -> DbTip -> IO ()
setTip ctx tip = modifyMVar_ (ctxTip ctx) $ \_ -> do
  atomicWriteIORef (ctxCommittedHeight ctx) tip.value.proposal_header.block_height
  atomicWriteIORef (ctxCommittedId ctx) tip.id
  pure (TipState tip (Params.fromConfig (configV0 tip.network_config)))

-- | The committed height, for callers that tolerate a slightly stale one.
getHeightThreadsafe :: RpcContext -> IO BlockHeight
getHeightThreadsafe = readIORef . ctxCommittedHeight

getCostModel :: RpcContext -> IO StorageCostModel
getCostModel ctx =
  readIORef (ctxCostModel ctx) >>= maybe (panicIO "the storage cost model is not initialized") pure

initializeCostModel :: RpcContext -> StorageCostModel -> IO ()
initializeCostModel ctx model = writeIORef (ctxCostModel ctx) (Just model)

-- | The shard of the validator's database this process holds.  Every hogdb
-- process is shard 0 of 1.
getShardIdentity :: RpcContext -> ShardIdentity
getShardIdentity _ = kSingleShardIdentity

getAuthSubscriptions :: RpcContext -> AuthSubscriptions
getAuthSubscriptions = ctxAuthSubscriptions

getSchedClient :: RpcContext -> Maybe Stream
getSchedClient = ctxSchedClient

-- | Run one pass of writes to the store.  Passes are serialised against
-- each other and against the durable sync at block commit, which must not
-- overlap any write.
withRamdbWritePass :: RpcContext -> IO a -> IO a
withRamdbWritePass ctx act = withMVar (ctxWritePass ctx) (const act)

-- | Install the chain's execution parameters into the tip.  Called at
-- genesis load, before the genesis commit, which persists them.
setNetworkConfig :: RpcContext -> NetworkConfig -> IO ()
setNetworkConfig ctx config = modifyMVar_ (ctxTip ctx) $ \s ->
  pure s {tsTip = set @"network_config" config (tsTip s), tsParams = Params.fromConfig (configV0 config)}

-- | Install the chain-configured default wallet into the tip, likewise.
setDefaultWallet :: RpcContext -> DeployedContractHash -> IO ()
setDefaultWallet ctx wallet = modifyMVar_ (ctxTip ctx) $ \s ->
  pure s {tsTip = set @"default_wallet" wallet (tsTip s)}

--------------------------------------------------------------------------------
-- Blocks

-- With the blocks lock held.
openBlockTxLocked :: RpcContext -> Blocks -> BlockTXID -> BlockExecutionMode -> IO (Blocks, HogDbStatus BlockArc)
openBlockTxLocked ctx blocks bid mode = do
  TipState tip params <- readMVar (ctxTip ctx)
  let parentHeight = tip.value.proposal_header.block_height
  if
    -- A recovered tip can carry a tampered maximum height (the tip row is
    -- not covered by the state hash); it has no successor.
    | parentHeight == maxBound -> do
        logError $
          "Refusing to open block "
            ++ show bid
            ++ ": tip height "
            ++ show parentHeight
            ++ " is the maximum representable BlockHeight, so it has no successor"
        pure (blocks, Left EOverflow)
    | HM.member bid (blockTxes blocks) -> do
        warn ("Attempt to open block tx " ++ show bid ++ " that already exists")
        pure (blocks, Left EExists)
    | otherwise -> do
        model <- getCostModel ctx
        block <- BlockTx.newBlockTx (ctxDao ctx) model (submitJob (ctxCommitWorker ctx)) (parentHeight + 1) mode params
        arc <- BlockArc block <$> newIORef (ArcState 0 False)
        pure (blocks {blockTxes = HM.insert bid arc (blockTxes blocks)}, Right arc)

-- | Open a block on top of the current tip.  The caller holds no reference.
openBlockTx :: RpcContext -> BlockTXID -> BlockExecutionMode -> IO (HogDbStatus BlockArc)
openBlockTx ctx bid mode = modifyMVar (ctxBlocks ctx) (\blocks -> openBlockTxLocked ctx blocks bid mode)

-- Run an action with the blocks lock held at a moment no commit is being
-- published, waiting out any publication first.
whenNotPublishing :: RpcContext -> (Blocks -> IO (Blocks, a)) -> IO a
whenNotPublishing ctx act = do
  attempt <- modifyMVar (ctxBlocks ctx) $ \blocks -> do
    publishing <- readTVarIO (ctxPublishing ctx)
    if publishing
      then pure (blocks, Nothing)
      else fmap Just <$> act blocks
  case attempt of
    Just r -> pure r
    Nothing -> waitForNoCommitPublishing ctx >> whenNotPublishing ctx act

-- | Open a block only if its parent is still the committed tip;
-- 'EStaleBlock' otherwise.
openBlockTxAtParent :: RpcContext -> BlockTXID -> BlockTXID -> BlockExecutionMode -> IO (HogDbStatus BlockArc)
openBlockTxAtParent ctx parent bid mode = whenNotPublishing ctx $ \blocks -> do
  tip <- getTip ctx
  if parent /= tip.id
    then pure (blocks, Left EStaleBlock)
    else openBlockTxLocked ctx blocks bid mode

-- | Open a read-only block on the committed tip and return that tip.
-- 'ENotFound' before the first commit.
openViewingSnapshot :: RpcContext -> BlockTXID -> IO (HogDbStatus ViewingSnapshot)
openViewingSnapshot ctx bid = whenNotPublishing ctx $ \blocks -> do
  tip <- getTip ctx
  if tip.value.proposal_header.block_height < 0
    then pure (blocks, Left ENotFound)
    else do
      (blocks', opened) <- openBlockTxLocked ctx blocks bid BlockExecutionMode'kBlockExecutionModeViewing
      pure (blocks', ViewingSnapshot {viewing_block_id = bid, tip = tip} <$ opened)

-- | An open block, taking a reference to it if asked; 'Nothing' if there is
-- no such block or it is shutting down and a reference was wanted.
getBlockTx :: RpcContext -> BlockTXID -> Bool -> IO (Maybe BlockArc)
getBlockTx ctx bid acquire = do
  found <- HM.lookup bid . blockTxes <$> readMVar (ctxBlocks ctx)
  case found of
    Nothing -> pure Nothing
    Just arc
      | acquire -> do
          ok <- tryAcquireReference arc
          pure (if ok then Just arc else Nothing)
      | otherwise -> pure (Just arc)

-- | Remove a block that has shut down and has no references.  This is the
-- only place a block is removed, so the state hash cached for it at close
-- goes too and can never outlive it.
removeShutdownBlockTx :: RpcContext -> BlockTXID -> IO ()
removeShutdownBlockTx ctx bid = modifyMVar_ (ctxBlocks ctx) $ \blocks ->
  pure blocks {blockTxes = HM.delete bid (blockTxes blocks), dbHashes = M.delete bid (dbHashes blocks)}

invalidateSiblingsLocked :: Blocks -> BlockTXID -> IO ()
invalidateSiblingsLocked blocks committer =
  forM_ (HM.toList (blockTxes blocks)) $ \(bid, arc) -> when (bid /= committer) (BlockTx.invalidate (arcBlock arc))

-- | Invalidate every open block but one.
invalidateSiblings :: RpcContext -> BlockTXID -> IO ()
invalidateSiblings ctx committer = withMVar (ctxBlocks ctx) (`invalidateSiblingsLocked` committer)

-- | Whether a read made for a block can no longer be trusted: the block is
-- neither the committed tip nor an open block that is still valid.
isSnapshotReadStale :: RpcContext -> BlockTXID -> IO Bool
isSnapshotReadStale ctx bid = do
  committed <- readIORef (ctxCommittedId ctx)
  if committed /= maxBound && committed == bid
    then pure False
    else do
      found <- HM.lookup bid . blockTxes <$> readMVar (ctxBlocks ctx)
      maybe (pure True) (BlockTx.isInvalidated . arcBlock) found

--------------------------------------------------------------------------------
-- Transactions

-- | A transaction of a block, created on first use (which takes a
-- reference to the block).  'Nothing' if the block is not open.
getInvokeTx :: RpcContext -> BlockTXID -> InvokeTXID -> IO (Maybe InvokeTx)
getInvokeTx ctx bid iid = do
  let key = InvokeTxKey bid iid
  existing <- HM.lookup key <$> readIORef (ctxInvokeTxes ctx)
  case existing of
    Just tx -> pure (Just tx)
    Nothing ->
      getBlockTx ctx bid True >>= \case
        Nothing -> pure Nothing
        Just arc -> do
          tx <- InvokeTx.newInvokeTx (arcBlock arc)
          -- One caller drives a transaction at a time, but be safe against
          -- two racing to create it: the loser gives its reference back.
          winner <- atomicModifyIORef' (ctxInvokeTxes ctx) $ \m -> case HM.lookup key m of
            Just other -> (m, Just other)
            Nothing -> (HM.insert key tx m, Nothing)
          case winner of
            Nothing -> pure (Just tx)
            Just other -> do
              removable <- releaseReference arc
              when removable (removeShutdownBlockTx ctx bid)
              pure (Just other)

-- | Remove a transaction: whatever it still has reserved is released, then
-- its reference to the block, which removes the block if it had shut down
-- and this was its last reference.  The reference outlives the cleanup,
-- which still uses the block.
closeInvokeTx :: RpcContext -> BlockTXID -> InvokeTXID -> InvokeTx -> IO ()
closeInvokeTx ctx bid iid tx = do
  atomicModifyIORef' (ctxInvokeTxes ctx) (\m -> (HM.delete (InvokeTxKey bid iid) m, ()))
  InvokeTx.abort tx
  found <- HM.lookup bid . blockTxes <$> readMVar (ctxBlocks ctx)
  forM_ found $ \arc -> do
    removable <- releaseReference arc
    when removable (removeShutdownBlockTx ctx bid)

--------------------------------------------------------------------------------
-- Closed blocks awaiting commit

cacheDbHash :: RpcContext -> BlockTXID -> StorageLongHash -> IO ()
cacheDbHash ctx bid h = modifyMVar_ (ctxBlocks ctx) $ \blocks ->
  pure blocks {dbHashes = M.insert bid h (dbHashes blocks)}

takeDbHash :: RpcContext -> BlockTXID -> IO (Maybe StorageLongHash)
takeDbHash ctx bid = modifyMVar (ctxBlocks ctx) $ \blocks ->
  pure (blocks {dbHashes = M.delete bid (dbHashes blocks)}, M.lookup bid (dbHashes blocks))

--------------------------------------------------------------------------------
-- Commit publication

-- | Whether a read served straight off the committed tip may have seen a
-- commit land: a commit is mid-publication, or the tip has moved from the
-- one the reader captured before reading.  The flag is read first: the
-- committer clears it only after updating the tip, so finding it clear
-- guarantees the loads that follow see the post-commit tip.
isCommittedReadStale :: RpcContext -> DbTip -> IO Bool
isCommittedReadStale ctx snapshot = do
  publishing <- readTVarIO (ctxPublishing ctx)
  if publishing
    then pure True
    else do
      committedId <- readIORef (ctxCommittedId ctx)
      committedHeight <- readIORef (ctxCommittedHeight ctx)
      pure (committedId /= snapshot.id || committedHeight /= snapshot.value.proposal_header.block_height)

isCommitPublishing :: RpcContext -> IO Bool
isCommitPublishing = readTVarIO . ctxPublishing

-- | Block until no commit is mid-publication.
waitForNoCommitPublishing :: RpcContext -> IO ()
waitForNoCommitPublishing ctx = atomically (readTVar (ctxPublishing ctx) >>= check_ . not)
  where
    check_ ok = unless ok retry

-- | Run the publication of a commit: raise the flag and invalidate the
-- committer's siblings before the action touches the live database, and
-- clear the flag when it is done, however it ends.
withCommitPublication :: RpcContext -> BlockTXID -> IO a -> IO a
withCommitPublication ctx committer = bracket_ begin finish
  where
    begin = withMVar (ctxBlocks ctx) $ \blocks -> do
      already <- readTVarIO (ctxPublishing ctx)
      check (not already) "!commit_publishing_"
      atomically (writeTVar (ctxPublishing ctx) True)
      invalidateSiblingsLocked blocks committer
    finish = atomically (writeTVar (ctxPublishing ctx) False)

-- | Advance the committed tip.  The chain-configuration fields (default
-- wallet, network configuration) carry forward; the consensus value is
-- replaced wholesale, so the two things in it that must not change or go
-- backwards are checked here.
updateDbTip :: RpcContext -> BlockTXID -> ConsensusValue -> StorageLongHash -> IO (HogDbStatus ())
updateDbTip ctx bid value dbHash = do
  outcome <- modifyMVar (ctxTip ctx) $ \s -> do
    let tip = tsTip s
        committed = tip.value.proposal_header.block_height >= 0
    if
      -- The network hash is fixed for the life of the chain.  Genesis
      -- installs it, and every commit after must agree.
      | committed && value.proposal_header.network_hash /= tip.value.proposal_header.network_hash ->
          pure (s, Left "a different network hash than the committed tip")
      -- Blocks only move forward in time.  Equal is left alone.
      | committed && value.proposal_header.block_timepoint < tip.value.proposal_header.block_timepoint ->
          pure (s, Left "a timepoint earlier than the committed tip's")
      | otherwise -> do
          let newTip = set @"id" bid (set @"storage_long_hash" dbHash (set @"value" value tip))
          atomicWriteIORef (ctxCommittedHeight ctx) value.proposal_header.block_height
          atomicWriteIORef (ctxCommittedId ctx) bid
          pure (s {tsTip = newTip}, Right newTip)
  case outcome of
    Left why -> do
      logError ("Refusing to commit block " ++ show bid ++ ": its consensus value carries " ++ why)
      pure (Left EInternal)
    Right newTip -> Dao.writeDbTip (ctxDao ctx) newTip
