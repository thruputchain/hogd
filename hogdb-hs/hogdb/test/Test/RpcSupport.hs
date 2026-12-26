-- | Fixtures shared by the tests of the RPC services, the context behind
-- them, and the publishers: calling a service in process, holding a commit
-- publication open, and stand-ins for the auth server and the scheduler.
module Test.RpcSupport
  ( -- * Calling a service in process
    Pending (..)
  , start
  , invoke
  , invokeWire
  , await
  , stillPending
    -- * Work on another thread
  , Deferred
  , defer
  , finished
  , collect
    -- * Contexts
  , withContext
  , withContextAt
  , stockContext
  , tipAtHeight
  , withHeight
  , commitTip
    -- * Blocks outside a context
  , withWorker
  , directBlock
  , expectSynced
    -- * Commit publication
  , PublicationGuard
  , holdPublication
  , releasePublication
    -- * Stand-in peers
  , MockAuthServer
  , withMockAuthServer
  , startMockAuthServer
  , stopMockAuthServer
  , mockAuthCard
  , cardFor
  , waitForChanges
  , changesAtHeight
  , withLoopback
    -- * Values
  , sequentialAddress
  , dataKey
  , balanceQuery
  , patternedBytes
  , testPkConfig
  , zeroHash
  , noFlags
    -- * Waiting
  , eventually
  , expectPanicWith
  ) where

import Control.Concurrent
import Control.Exception hiding (Handler)
import Control.Monad (void)
import Data.ByteString qualified as BS
import Data.ByteString.Builder qualified as B
import Data.ByteString.Char8 qualified as BC
import Data.ByteString.Lazy qualified as BL
import Data.List (isInfixOf, sortOn)
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as M
import Data.Vector qualified as V
import Data.Word (Word16, Word8)
import Hogd.Base.Panic (PanicException (..))
import Hogd.Protocol
import Hogd.Protocol.Version (kHogdProtocol)
import Hogdb.AuthSubscriptions (AuthSubscriptions)
import Hogdb.BackgroundCommit
import Hogdb.BlockTx (BlockTx, newBlockTx)
import Hogdb.ChangeSet (emptyDbHash)
import Hogdb.Dao (Dao)
import Hogdb.Genesis (stockNetworkConfig)
import Hogdb.InvokeTx (InvokeTx, SyncFailure (..), syncBalanceLocks)
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.RpcContext
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types (BlockTXID)
import Test.Tasty.HUnit
import Test.TempDao
import X23.Rpc

--------------------------------------------------------------------------------
-- Calling a service in process

-- | A call that has been dispatched: answered on the spot, or deferred the
-- way a C++ handler coroutine is when it has to suspend.  Either way the
-- result is in its wire encoding.
data Pending
  = Ready ByteString
  | Suspended (IO ByteString)

-- | Dispatch a call to a service the way a connection does: the arguments
-- are encoded by the client's side of the procedure and decoded by the
-- handler's, and the result is encoded by the handler's.
start :: HasCallStack => Service -> Procedure a r -> a -> IO Pending
start service p args = case M.lookup (procNumber p) (serviceHandlers service) of
  Nothing -> assertFailure ("service " ++ serviceName service ++ " has no procedure " ++ procName p)
  Just (Handler served run) -> do
    let wire = BL.toStrict (B.toLazyByteString (procPutArgs p args))
        encodeResult = BL.toStrict . B.toLazyByteString . procPutResult served
    decoded <- either (\e -> assertFailure ("arguments do not decode: " ++ show e)) pure (decodeWith (procGetArgs served) wire)
    run decoded >>= \case
      Now r -> pure (Ready (encodeResult r))
      Later act -> pure (Suspended (encodeResult <$> act))

-- | The reply of a dispatched call, waiting for it if it was deferred.
await :: Pending -> IO ByteString
await = \case
  Ready r -> pure r
  Suspended act -> act

-- | The bytes a call's result goes out as.
invokeWire :: HasCallStack => Service -> Procedure a r -> a -> IO ByteString
invokeWire service p args = start service p args >>= await

-- | Call a procedure and decode the reply as a client does.
invoke :: HasCallStack => Service -> Procedure a r -> a -> IO r
invoke service p args = do
  wire <- invokeWire service p args
  either (\e -> assertFailure ("reply of " ++ procName p ++ " does not decode: " ++ show e)) pure (decodeWith (procGetResult p) wire)

-- | Run a deferred call on a thread of its own.  Fails if the call was
-- answered on the spot.
stillPending :: HasCallStack => Pending -> IO (Deferred ByteString)
stillPending = \case
  Ready _ -> assertFailure "the call was answered without waiting"
  Suspended act -> defer act

--------------------------------------------------------------------------------
-- Work on another thread

-- | An action running on a thread of its own.
newtype Deferred a = Deferred (MVar (Either SomeException a))

defer :: IO a -> IO (Deferred a)
defer act = do
  result <- newEmptyMVar
  _ <- forkIO (try act >>= putMVar result)
  pure (Deferred result)

-- | Whether the action has ended.
finished :: Deferred a -> IO Bool
finished (Deferred result) = not <$> isEmptyMVar result

-- | Wait for the action to end; its result, or what it threw, rethrown.
collect :: Deferred a -> IO a
collect (Deferred result) = readMVar result >>= either throwIO pure

--------------------------------------------------------------------------------
-- Contexts

-- | A context over a fresh database, closed with it.
withContext :: (Dao -> IO ()) -> (RpcContext -> IO a) -> IO a
withContext seed act = withDao $ \dao -> do
  seed dao
  bracket (newRpcContext dao Nothing) closeRpcContext act

-- | A context over the database in a directory, closed with it.
withContextAt :: FilePath -> (RpcContext -> IO a) -> IO a
withContextAt dir act = withDaoAt dir $ \dao -> bracket (newRpcContext dao Nothing) closeRpcContext act

-- | What the C++ fixtures do to a context before opening blocks on it: the
-- default cost model and the stock network configuration.
stockContext :: RpcContext -> IO ()
stockContext ctx = do
  initializeCostModel ctx Cost.defaultCostModel
  setNetworkConfig ctx stockNetworkConfig

withHeight :: BlockHeight -> DbTip -> DbTip
withHeight height tip =
  set @"value" (set @"proposal_header" (set @"block_height" height tip.value.proposal_header) tip.value) tip

-- | A value-initialised tip at a height.
tipAtHeight :: BlockHeight -> DbTip
tipAtHeight height = withHeight height def_DbTip

-- | Advance the committed tip to a block at a height.
commitTip :: HasCallStack => RpcContext -> BlockTXID -> BlockHeight -> IO ()
commitTip ctx bid height = do
  let value = (tipAtHeight height).value
  updateDbTip ctx bid value emptyDbHash >>= either (\e -> assertFailure ("update_dbtip failed: " ++ show e)) pure

--------------------------------------------------------------------------------
-- Blocks outside a context

-- | A background publisher with no scheduler to report to, for the life of
-- an action.
withWorker :: AuthSubscriptions -> (BackgroundCommitWorker -> IO a) -> IO a
withWorker subs = bracket (newBackgroundCommitWorker subs Nothing kMaxDeltasPerChunk) stopBackgroundCommitWorker

-- | A proposal block opened straight on a database, as the C++ tests build
-- a @BlockTX@ by hand, under the default network parameters.
directBlock :: Dao -> StorageCostModel -> BackgroundCommitWorker -> BlockHeight -> IO BlockTx
directBlock dao model worker height =
  newBlockTx dao model (submitJob worker) height BlockExecutionMode'kBlockExecutionModeProposal Params.defaultParams

-- | The transaction's balance locks sync.
expectSynced :: HasCallStack => InvokeTx -> IO ()
expectSynced tx =
  syncBalanceLocks tx False >>= \case
    Right () -> pure ()
    Left failure -> assertFailure ("sync_balance_locks failed: " ++ show (syncError failure))

--------------------------------------------------------------------------------
-- Commit publication

-- | A commit publication held open, as the C++ @CommitPublicationGuard@
-- object holds one for as long as it lives.
data PublicationGuard = PublicationGuard
  { guardRelease :: MVar ()
  , guardDone :: MVar ()
  }

-- | Begin a commit publication for a block; returns once it is in force.
holdPublication :: RpcContext -> BlockTXID -> IO PublicationGuard
holdPublication ctx committer = do
  started <- newEmptyMVar
  release <- newEmptyMVar
  done <- newEmptyMVar
  _ <- forkIO $ do
    ended <- try (withCommitPublication ctx committer (putMVar started (Right ()) >> takeMVar release))
    -- Only a publication that never began has not reported yet.
    either (\(e :: SomeException) -> void (tryPutMVar started (Left e))) pure ended
    putMVar done ()
  takeMVar started >>= either throwIO pure
  pure (PublicationGuard release done)

-- | End the publication; returns once it no longer is in force.
releasePublication :: PublicationGuard -> IO ()
releasePublication g = putMVar (guardRelease g) () >> takeMVar (guardDone g)

--------------------------------------------------------------------------------
-- Stand-in peers

-- | An auth server that records the key changes forwarded to it
-- (@hog_db/mock_authdb_rpc.h@).  A height's changes count as received once
-- every chunk of its run is in.
data MockAuthServer = MockAuthServer
  { mockListener :: Listener
  , mockChunks :: MVar (Map BlockHeight [KeyChangeChunk])
  }

startMockAuthServer :: IO MockAuthServer
startMockAuthServer = do
  chunks <- newMVar M.empty
  addr <- resolveBindAddr "127.0.0.1" 0
  let service =
        authDB1Service
          AuthDB1
            { authdb_forward_key_changes_chunk = \chunk ->
                Now <$> modifyMVar_ chunks (pure . M.insertWith (++) chunk.height [chunk])
            }
  listener <- listen addr defaultMaxMessageSize (\_ -> pure [service])
  pure (MockAuthServer listener chunks)

stopMockAuthServer :: MockAuthServer -> IO ()
stopMockAuthServer = stopListener . mockListener

withMockAuthServer :: (MockAuthServer -> IO a) -> IO a
withMockAuthServer = bracket startMockAuthServer stopMockAuthServer

-- | The card of an auth server listening on a local port.
cardFor :: Word16 -> AuthCard
cardFor port =
  AuthCard
    { protocol = kHogdProtocol
    , upid = def_UPID
    , address_for_db = BC.pack ("127.0.0.1:" ++ show port)
    , address_for_mempool = ""
    }

mockAuthCard :: MockAuthServer -> AuthCard
mockAuthCard = cardFor . listenerPort . mockListener

-- | The key changes of a height whose whole run has arrived, in chunk
-- order.
changesAtHeight :: MockAuthServer -> BlockHeight -> IO (Maybe [KeyChange])
changesAtHeight server height = do
  received <- M.findWithDefault [] height <$> readMVar (mockChunks server)
  pure $ case received of
    (c : _)
      | length received == fromIntegral c.chunk_count ->
          Just (concatMap (\chunk -> V.toList chunk.changes) (sortOn (\chunk -> chunk.chunk_index) received))
    _ -> Nothing

-- | Wait for the whole run of key changes at a height.
waitForChanges :: HasCallStack => MockAuthServer -> BlockHeight -> IO [KeyChange]
waitForChanges server height = eventually ("key changes at height " ++ show height) (changesAtHeight server height)

-- | Serve some services on a loopback port for the life of an action, with
-- a client connected to them.  Both ends cap a record at the given size.
withLoopback :: Int -> [Service] -> (Stream -> IO a) -> IO a
withLoopback maxMessage services act = do
  addr <- resolveBindAddr "127.0.0.1" 0
  bracket (listen addr maxMessage (\_ -> pure services)) stopListener $ \listener ->
    bracket (connect "127.0.0.1" (listenerPort listener) maxMessage []) closeStream act

--------------------------------------------------------------------------------
-- Values

-- | The address whose bytes count up from a first value.
sequentialAddress :: Word8 -> ContractAddress
sequentialAddress first = BS.pack (take 32 [first ..])

-- | The contract data key of an address whose first byte is a tag.
dataKey :: ContractAddress -> Word8 -> AddressAndKey
dataKey addr tag = AddressAndKey {address = addr, key = StorageKey'ContractData (BS.cons tag (BS.replicate 31 0))}

balanceQuery :: ContractAddress -> AddressAndKey
balanceQuery addr = AddressAndKey {address = addr, key = StorageKey'FreeNativeTokenBalance}

-- | Bytes in a pattern that makes a misplaced or dropped byte show.
patternedBytes :: Int -> ByteString
patternedBytes len = BS.pack [fromIntegral (i * 7 + 1) | i <- [0 .. len - 1]]

testPkConfig :: Word8 -> PublicKeyConfigOpt
testPkConfig v = Just PublicKeyConfig {key = PublicKey'Ed25519 (BS.replicate 32 v), max_weight = 100}

zeroHash :: SHA256Hash
zeroHash = BS.replicate 32 0

-- | @StorageDeltaFlags::None@.
noFlags :: StorageDeltaFlagSet
noFlags = 0

--------------------------------------------------------------------------------
-- Waiting

-- | Poll until a value shows up; fail after ten seconds.
eventually :: HasCallStack => String -> IO (Maybe a) -> IO a
eventually what poll = go (1000 :: Int)
  where
    go 0 = assertFailure ("timed out waiting for " ++ what)
    go n =
      poll >>= \case
        Just v -> pure v
        Nothing -> threadDelay 10000 >> go (n - 1)

-- | The action fails a CHECK whose message mentions the given text.
expectPanicWith :: HasCallStack => String -> IO a -> IO ()
expectPanicWith text act =
  try act >>= \case
    Left (PanicException msg)
      | text `isInfixOf` msg -> pure ()
      | otherwise -> assertFailure ("the process died saying " ++ show msg ++ ", not " ++ show text)
    Right _ -> assertFailure ("expected the process to die saying " ++ show text)
