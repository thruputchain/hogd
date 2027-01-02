-- | Bringing the database up (@hog_db/hog_db.cc@): check and recover the
-- store, validate what was recovered, start the four RPC servers and the
-- metrics endpoint, and introduce this shard to the coordinator.
module Hogdb.Server
  ( Config (..)
  , Running (..)
  , start
  , stop
  , run
  ) where

import Control.Concurrent
import Control.Exception
import Control.Monad
import Data.ByteString.Char8 qualified as BC
import Data.Word (Word16)
import Hogd.Base.Log
import Hogd.Base.Panic
import Hogd.Health qualified as Health
import Hogd.Http qualified as Http
import Hogd.Metrics qualified as Metrics
import Hogd.Metrics.Shared qualified as Metrics
import Hogd.Protocol
import Hogd.Protocol.Version
import Hogdb.AuthSubscriptions (kBulkRpcMaxMessageSize)
import Hogdb.ChangeSet (emptyDbHash)
import Hogdb.Dao qualified as Dao
import Hogdb.NativeTokenAgeReconciliation (reconcileStartupNativeTokenAges)
import Hogdb.Rpc.Auth
import Hogdb.Rpc.Exec
import Hogdb.Rpc.Gateway
import Hogdb.Rpc.Sched
import Hogdb.RpcContext
import Hogdb.StartupValidation (tipIsServable)
import Hogdb.Status
import Hogdb.Store (newStore)
import Ramdb qualified
import System.Exit
import System.IO.Error (ioeGetErrorType, isDoesNotExistErrorType)
import X23.Rpc

data Config = Config
  { cfgDbPath :: FilePath
  , cfgRamBytes :: Int
  , cfgCoordinatorAddr :: Maybe String
  , cfgBindIp :: String
  , cfgExecutorPort :: Word16
  , cfgMempoolPort :: Word16
  , cfgAuthPort :: Word16
  , cfgGatewayPort :: Word16
  , cfgMetricsPort :: Word16
  }
  deriving (Show)

-- | A database that is up.
data Running = Running
  { runContext :: RpcContext
  , runDatabase :: Ramdb.Database
  , runExecutorPort :: Word16
  , runMempoolPort :: Word16
  , runAuthPort :: Word16
  , runGatewayPort :: Word16
  , runMetricsPort :: Word16
  , runListeners :: [Listener]
  , runMetricsServer :: Http.HttpServer
  }

-- A startup that cannot go on: the message is logged as critical and the
-- process exits with failure.
newtype StartupFailure = StartupFailure String
  deriving (Show)

instance Exception StartupFailure

giveUp :: String -> IO a
giveUp = throwIO . StartupFailure

-- Connect to the coordinator, waiting for it to come up: a refused
-- connection is retried, anything else is fatal.
connectCoordinator :: String -> IO Stream
connectCoordinator address = do
  when (parseHostPort address == Nothing) $ panicIO ("Invalid coordinator address: " ++ address)
  info ("make_rpc_client: connecting to " ++ address)
  let attempt n = do
        r <- try (connectHostPort address kBulkRpcMaxMessageSize [])
        case r of
          Right stream -> pure stream
          Left (e :: IOException)
            | isRefused e -> do
                when (n `rem` 50 == (49 :: Int)) $ warn "RPC client is not ready"
                threadDelay 100000
                attempt (n + 1)
            | otherwise -> panicIO ("hog_db connect to coordinator failed: " ++ displayException e)
  attempt 0
  where
    isRefused e = isDoesNotExistErrorType (ioeGetErrorType e) || "refused" `isInfixOfStr` show e
    isInfixOfStr needle hay = any (needle `isPrefixOfStr`) (tails' hay)
    isPrefixOfStr p s = take (length p) s == p
    tails' [] = [[]]
    tails' s@(_ : xs) = s : tails' xs

-- The store's counters, sampled whenever the metrics are scraped.
registerStoreMetrics :: Ramdb.Database -> IO ()
registerStoreMetrics db = do
  let gauge name help sample = do
        g <- Metrics.registerGauge Metrics.globalRegistry Metrics.ComponentDb name help
        Metrics.addScrapeHook Metrics.globalRegistry (sample >>= Metrics.gaugeRecord g . Metrics.saturatingGaugeValue)
  gauge "ramdb_snap_bytes_out" "Number of bytes written to all snapshot files since the last database recovery." (Ramdb.snapshotBytesWritten db)
  gauge "ramdb_uncovered_wal_bytes" "WAL bytes not yet covered by a completed snapshot." (Ramdb.uncoveredWalBytes db)
  gauge "ramdb_last_snapshot_bytes" "On-disk size in bytes of the last completed snapshot." (Ramdb.lastSnapshotBytes db)
  gauge "ramdb_snapshot_in_progress" "1 while a snapshot is admitted or running, otherwise 0." (fromEnum <$> Ramdb.snapshotInProgress db)
  gauge "ramdb_disk_writer_bytes_out" "Number of bytes written to log files since the last database recovery." (Ramdb.diskBytesWritten db)
  gauge "ramdb_items" "Items held in memory." (Ramdb.itemCount db)
  gauge "ramdb_heap_bytes_used" "Bytes of the heap budget in use." (Ramdb.heapBytesUsed db)
  Metrics.registerResidentBytes Metrics.globalRegistry Metrics.ComponentDb
  Metrics.markDoneWithInit Metrics.globalRegistry Metrics.ComponentDb

-- | Bring the database up and return once it is serving.  Throws
-- 'StartupFailure' if it cannot (use 'run' for the process behaviour).
start :: Config -> IO Running
start cfg = do
  Health.setRole "db" ""
  Health.setBuildInfo
    Health.BuildInfo
      { Health.buildVersion = BC.pack hogdVersion
      , Health.buildCommit = BC.pack hogdCommit
      , Health.buildProtocolToken = kHogdProtocol
      }
  metricsServer <- Http.newHttpServer
  Metrics.addHealthMetricsRoutes metricsServer
  metricsPort <- Http.startServer metricsServer (Http.HostPort (cfgBindIp cfg) (cfgMetricsPort cfg))
  info ("PORT hog_db.metrics=" ++ show metricsPort)

  -- Check the database's integrity and find the highest valid LSN, then
  -- load up to it.
  lsn <-
    Ramdb.check (cfgDbPath cfg) (cfgRamBytes cfg) >>= \case
      Right lsn -> pure lsn
      Left e -> giveUp ("Database check failed: path '" ++ cfgDbPath cfg ++ "', " ++ Ramdb.dbCodeMessage e)
  info ("database '" ++ cfgDbPath cfg ++ "' passed integrity check; current LSN is " ++ show lsn)
  database <-
    Ramdb.openLsn (cfgDbPath cfg) lsn (cfgRamBytes cfg) >>= \case
      Right db -> pure db
      Left e -> giveUp ("Could not create database: path '" ++ cfgDbPath cfg ++ "', " ++ Ramdb.dbCodeMessage e)
  registerStoreMetrics database

  dao <- Dao.newDao (newStore database)
  dbHash <- Dao.computeFullDbHash dao

  sched <- case cfgCoordinatorAddr cfg of
    Just address -> Just <$> connectCoordinator address
    Nothing -> Nothing <$ warn "no coordinator address provided, skipping coordinator connection"

  ctx <- newRpcContext dao sched

  -- The tip does not exist in a new database.
  Dao.readDbTip dao >>= \case
    Right tip -> do
      when (dbHash /= tip.storage_long_hash) $ giveUp "Root hash doesn't match DbTip"
      model <-
        Dao.readCostModel dao >>= \case
          Right m -> pure m
          Left e -> giveUp ("Failed to read cost model: " ++ hogDbMessage e)
      -- The state hash covers no part of the chain configuration.
      servable <- tipIsServable dao tip model
      unless servable $ giveUp "the recovered tip is not one this build can serve"
      setTip ctx tip
      Health.setCurrentBlockHeight tip.value.proposal_header.block_height
      initializeCostModel ctx model
    -- Only an absent tip denotes a fresh database.  A tip that fails to
    -- decode or read must never turn recovered state into a new genesis.
    Left ENotFound -> do
      when (dbHash /= emptyDbHash) $ giveUp "Database has committed state but no DbTip"
      Health.setCurrentBlockHeight (-1)
    Left e -> giveUp ("Failed to read recovered DbTip: " ++ hogDbMessage e)

  -- The state hash does not cover native-token age rows, so this also
  -- rejects any in a fresh database, which has no balances.
  tip <- getTip ctx
  reconcileStartupNativeTokenAges dao tip.value.proposal_header.block_height >>= \case
    Right () -> pure ()
    Left e -> giveUp ("Failed to reconcile startup native-token ages: " ++ hogDbMessage e)

  schedRpc <- newSchedRpc ctx
  let serve what port maxMessage service = do
        info ("starting " ++ what ++ " server.")
        addr <- resolveBindAddr (cfgBindIp cfg) port
        l <- listen addr maxMessage (\_ -> pure [service])
        check (listenerPort l == port || port == 0) "the server listens on the port asked for"
        pure l
  execL <- serve "executor" (cfgExecutorPort cfg) kBulkRpcMaxMessageSize (executorService ctx)
  info ("PORT hog_db.exec=" ++ show (listenerPort execL))
  mempoolL <- serve "mempool" (cfgMempoolPort cfg) kBulkRpcMaxMessageSize (schedService schedRpc)
  info ("PORT hog_db.mempool=" ++ show (listenerPort mempoolL))
  authL <- serve "auth" (cfgAuthPort cfg) defaultMaxMessageSize (authService ctx)
  info ("PORT hog_db.auth=" ++ show (listenerPort authL))
  gatewayL <- serve "gateway" (cfgGatewayPort cfg) defaultMaxMessageSize (gatewayService ctx)
  info ("PORT hog_db.gateway=" ++ show (listenerPort gatewayL))

  forM_ sched $ \client -> do
    let advertised l = BC.pack (formatHostPort (cfgBindIp cfg) (listenerPort l))
    call client schedDb1'scheddb_intro_shard $
      ShardCard
        { protocol = kHogdProtocol
        , upid = def_UPID
        , block_height = 0
        , identity = getShardIdentity ctx
        , address_for_exec = advertised execL
        , address_for_sched = advertised mempoolL
        , address_for_auth = advertised authL
        }

  Health.setStatus Health.StatusOk ""
  info "hog_db initialization complete."
  pure
    Running
      { runContext = ctx
      , runDatabase = database
      , runExecutorPort = listenerPort execL
      , runMempoolPort = listenerPort mempoolL
      , runAuthPort = listenerPort authL
      , runGatewayPort = listenerPort gatewayL
      , runMetricsPort = metricsPort
      , runListeners = [execL, mempoolL, authL, gatewayL]
      , runMetricsServer = metricsServer
      }

-- | Stop serving and close the store.  For tests: the server process itself
-- runs until it is killed.
stop :: Running -> IO ()
stop r = do
  mapM_ stopListener (runListeners r)
  Http.stopServer (runMetricsServer r)
  closeRpcContext (runContext r)
  Ramdb.close (runDatabase r)

-- | Run the database until the process is killed; returns only to report a
-- failed startup.
run :: Config -> IO ExitCode
run cfg = do
  started <- try (start cfg)
  case started of
    Left (StartupFailure why) -> do
      critical why
      logFlush
      pure (ExitFailure 1)
    Right _ -> forever (threadDelay maxBound)
