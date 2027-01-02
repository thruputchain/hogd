-- | Forwarding auth-data changes to subscribed auth servers, and the auth
-- reads that must not run ahead of the committed height
-- (@hog_db/auth_subscription_test.cc@).
module Test.AuthSubscription (tests) where

import Control.Concurrent
import Control.Exception (IOException, bracket, try)
import Control.Monad
import Data.ByteString qualified as BS
import Data.ByteString.Char8 qualified as BC
import Data.IORef
import Data.List (sort)
import Data.Vector qualified as V
import Data.Word (Word16, Word8)
import Hogd.Protocol
import Hogd.Protocol.Version (kHogdProtocol, kHogdProtocolLen)
import Hogdb.AuthSubscriptions
import Hogdb.BackgroundCommit (BackgroundCommitWorker)
import Hogdb.BlockTx (BlockTx)
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.ChangeSet (emptyDbHash)
import Hogdb.Dao (Dao)
import Hogdb.Dao qualified as Dao
import Hogdb.InvokeTx (InvokeTx)
import Hogdb.InvokeTx qualified as Tx
import Hogdb.Rpc.Auth
import Hogdb.Rpc.Sched
import Hogdb.RpcContext
import Hogdb.Types
import Network.Socket qualified as N
import System.IO.Error (isDoesNotExistError)
import Test.LockSupport (expectRight, kTestCostModel)
import Test.RpcSupport
import Test.TempDao
import Test.Tasty
import Test.Tasty.HUnit
import X23.Rpc

--------------------------------------------------------------------------------
-- Fixture

-- | A database, a recording auth server, a subscription manager of the
-- production chunk size, and the background publisher that feeds it.
data Fixture = Fixture
  { dao :: Dao
  , server :: MockAuthServer
  , card :: AuthCard
  , subs :: AuthSubscriptions
  , worker :: BackgroundCommitWorker
  }

withFixture :: (Fixture -> IO a) -> IO a
withFixture act = withDao $ \d -> withMockAuthServer $ \s -> do
  manager <- newAuthSubscriptions kMaxKeyChangesPerChunk
  withWorker manager (act . Fixture d s (mockAuthCard s) manager)

subscribe :: HasCallStack => AuthSubscriptions -> AuthCard -> IO ()
subscribe manager c =
  addFullAuthChangeSubscriber manager c >>= maybe (assertFailure "the subscription failed") (const (pure ()))

grantStorageToken :: HasCallStack => Dao -> Address -> Integer -> IO ()
grantStorageToken d address amount = void (expectRight (Dao.writeAddressBalance d address (fromInteger amount)))

kStorageTokens :: Integer
kStorageTokens = 1000000

-- | A change that sets one signer slot.
signerChange :: Word32 -> Word8 -> AuthDataChangeArgs
signerChange slot pk =
  AuthDataChangeArgs
    { auth_data_change_signers = V.singleton AuthDataChangeSigner {public_key_id = slot, public_key = testPkConfig pk}
    , new_required_weight = Nothing
    }

emptyAuthData :: AddressAuthData
emptyAuthData = AddressAuthData {public_keys = V.replicate kMaxSigners Nothing, required_weight = 0, last_written_height = 0}

-- | Run one transaction in a block opened straight on the fixture's
-- database at a height, then close and commit the block, which publishes
-- its auth changes through the fixture's subscriptions.  The step between
-- the transaction's commit and the block's runs in between.
commitBlockWith :: HasCallStack => Fixture -> BlockHeight -> (InvokeTx -> IO ()) -> IO () -> IO ()
commitBlockWith f height requests beforeBlockCommit = do
  block <- directBlock (dao f) kTestCostModel (worker f) height
  tx <- Tx.newInvokeTx block
  requests tx
  expectSynced tx
  void (expectRight (Tx.commit tx))
  beforeBlockCommit
  finishBlock block

-- Close and commit a block: writes to the database and hands its auth
-- changes to the publisher.
finishBlock :: HasCallStack => BlockTx -> IO ()
finishBlock block = do
  void (expectRight (BlockTx.close block emptyDbHash))
  void (expectRight (BlockTx.commit block))

addressesOf :: [KeyChange] -> [ContractAddress]
addressesOf = sort . map (\change -> change.address)

--------------------------------------------------------------------------------
-- The commit window in which the data is one block ahead of the tip

kAcceptedHeight, kNextHeight :: BlockHeight
kAcceptedHeight = 0
kNextHeight = kAcceptedHeight + 1

racedAddress :: Address
racedAddress = makeAddressFromInt 0x6666

-- An auth-data change is applied to the live database by a block commit at
-- kNextHeight, but the committed tip is deliberately not advanced, so the
-- committed height stays at kAcceptedHeight: the action runs on a context
-- whose database already has the kNextHeight auth row while reporting
-- kAcceptedHeight as the committed height.
withRacedAuthChange :: HasCallStack => (RpcContext -> IO a) -> IO a
withRacedAuthChange act = withContext seed $ \ctx -> do
  initializeCostModel ctx kTestCostModel
  stockNetwork ctx
  getHeightThreadsafe ctx >>= (@?= kAcceptedHeight)

  void (expectRight (openBlockTx ctx blockId BlockExecutionMode'kBlockExecutionModeProposal))
  tx <- getInvokeTx ctx blockId invokeId >>= maybe (assertFailure "the transaction does not exist") pure
  let change = set @"new_required_weight" (Just 7) (signerChange 0 2)
  void (expectRight (Tx.requestAuthData tx racedAddress change noFlags))
  expectSynced tx
  void (expectRight (Tx.commit tx))
  closeInvokeTx ctx blockId invokeId tx

  arc <- getBlockTx ctx blockId False >>= maybe (assertFailure "the block does not exist") pure
  BlockTx.getHeight (arcBlock arc) @?= kNextHeight
  tip <- getTip ctx
  void (expectRight (BlockTx.close (arcBlock arc) tip.storage_long_hash))
  void (expectRight (BlockTx.commit (arcBlock arc)))

  -- Tip intentionally not advanced: the database now holds the kNextHeight
  -- auth row while the committed height is still kAcceptedHeight.
  getHeightThreadsafe ctx >>= (@?= kAcceptedHeight)

  initiateShutdown arc >>= (@?= True)
  removeShutdownBlockTx ctx blockId
  act ctx
  where
    blockId = 1
    invokeId = 1
    stockNetwork ctx = do
      model <- getCostModel ctx
      stockContext ctx
      initializeCostModel ctx model
    seed d = do
      let old =
            AddressAuthData
              { public_keys = emptyAuthData.public_keys V.// [(0, testPkConfig 1)]
              , required_weight = 1
              , last_written_height = kAcceptedHeight
              }
      void (expectRight (Dao.writeAddressAuthData d racedAddress old))
      grantStorageToken d racedAddress 1000000
      void (expectRight (Dao.writeDbTip d (set @"id" 0 (tipAtHeight kAcceptedHeight))))

--------------------------------------------------------------------------------

tests :: TestTree
tests =
  testGroup
    "auth_subscription"
    [ testGroup
        "AuthSubscriptionTest"
        [ testCase "AuthChangesAreForwardedToSubscriber" authChangesAreForwarded
        , testCase "AuthChangesOverTheChunkBoundArriveWhole" authChangesOverTheChunkBound
        , testCase "AuthDeletionsAreForwardedToSubscriber" authDeletionsAreForwarded
        , testCase "AuthChangesHandledGracefullyWhenServerShutsDown" serverShutsDown
        , testCase "ErrorBadAuthCard" errorBadAuthCard
        , testCase "OutOfOrderAuthPublishProgresses" outOfOrderAuthPublishProgresses
        , testCase "MalformedProtocolAuthCardIsRejected" malformedProtocolAuthCard
        , testCase "IntroHeightCoversAlreadyPublishedHeight" introHeightCoversPublishedHeight
        , testCase "AuthRpcRejectsFutureAuthRowBeforeTipUpdate" authRpcRejectsFutureRow
        , testCase "AuthRpcBatchRejectsFutureAuthRowBeforeTipUpdate" authRpcBatchRejectsFutureRow
        , testCase "SchedRpcRejectsFutureAuthRowBeforeTipUpdate" schedRpcRejectsFutureRow
        ]
    , testGroup "KeyChangeChunkTest" [testCase "FullChunkOfLargestChangesFitsTheDefaultRecordCap" fullChunkFits]
    , testGroup "MakeRpcClientTest" [testCase "ConnectionRefusedReturnsUnexpected" connectionRefused]
    ]

authChangesAreForwarded :: Assertion
authChangesAreForwarded = withFixture $ \f -> do
  subscribe (subs f) (card f)
  let addresses = map makeAddressFromInt [0x1111, 0x2222, 0x3333]
      height = 1
  forM_ addresses $ \a -> grantStorageToken (dao f) a kStorageTokens

  commitBlockWith f height (\tx -> forM_ (zip3 addresses [0 ..] [1 ..]) $ \(a, slot, pk) ->
    void (expectRight (Tx.requestAuthData tx a (signerChange slot pk) noFlags))) (pure ())

  received <- waitForChanges (server f) height
  length received @?= 3
  addressesOf received @?= sort (map addressBytes addresses)
  -- Each address has the slot it set.
  forM_ received $ \change -> case (change.auth_data, lookup change.address (zip (map addressBytes addresses) [0 ..])) of
    (Just auth, Just slot) -> assertBool "the slot is set" (auth.public_keys V.! slot /= Nothing)
    (Nothing, _) -> assertFailure "a change carries no auth data"
    (_, Nothing) -> assertFailure "unexpected address"

-- Two changes per chunk; five changes make a run of three chunks, and the
-- subscriber sees all five once the run is complete.
authChangesOverTheChunkBound :: Assertion
authChangesOverTheChunkBound = withFixture $ \f -> do
  let height = 3
      published = [addressBytes (makeAddressFromInt (0x5000 + i)) | i <- [0 .. 4 :: Word64]]
  manager <- newAuthSubscriptions 2
  subscribe manager (card f)
  publishAuthChanges manager height [V.fromList [KeyChange {address = a, auth_data = Nothing} | a <- published]]

  received <- waitForChanges (server f) height
  length received @?= 5
  addressesOf received @?= sort published

-- Every signer slot holds an ML-DSA-65 key: the largest KeyChange.  A full
-- chunk of them fits the default record cap.
fullChunkFits :: Assertion
fullChunkFits = do
  let key = PublicKeyConfig {key = PublicKey'MlDsa65 (BS.replicate 1952 0), max_weight = 1}
      auth = set @"public_keys" (V.replicate kMaxSigners (Just key)) emptyAuthData
      change = KeyChange {address = BS.replicate 32 0, auth_data = Just auth}
      changeBytes = BS.length (encode change)
      emptyChunk = KeyChangeChunk {height = 0, chunk_index = 0, chunk_count = 0, changes = V.empty}
      chunkBytes = BS.length (encode emptyChunk) + kMaxKeyChangesPerChunk * changeBytes
  -- The bound the chunk size is derived from.
  changeBytes @?= 41292
  assertBool "a full chunk is under the default record cap" (chunkBytes < defaultMaxMessageSize)

authDeletionsAreForwarded :: Assertion
authDeletionsAreForwarded = withFixture $ \f -> do
  subscribe (subs f) (card f)
  let address = makeAddressFromInt 0x4444
      height = 1
  grantStorageToken (dao f) address kStorageTokens
  let initial = set @"public_keys" (emptyAuthData.public_keys V.// [(0, testPkConfig 42)]) emptyAuthData
  void (expectRight (Dao.writeAddressAuthData (dao f) address initial))

  commitBlockWith f height (\tx ->
    void (expectRight (Tx.requestDeletion tx (makeAddressAuthDataItemKey address) noFlags))) (pure ())

  -- A deletion arrives as a change with no auth data.
  received <- waitForChanges (server f) height
  received @?= [KeyChange {address = addressBytes address, auth_data = Nothing}]

serverShutsDown :: Assertion
serverShutsDown = withFixture $ \f -> do
  subscribe (subs f) (card f)
  -- Another auth server that is gone again once subscribed.
  withMockAuthServer (\gone -> subscribe (subs f) (mockAuthCard gone))
  -- One auth server that does receive the updates.
  withMockAuthServer $ \third -> do
    subscribe (subs f) (mockAuthCard third)
    let address = makeAddressFromInt 0x5555
        height = 1
    grantStorageToken (dao f) address kStorageTokens

    -- The first server goes down after the transaction commits and before
    -- the block does.  The block's commit succeeds all the same, and the
    -- subscription manager copes with the dead connection.
    commitBlockWith f height (\tx -> void (expectRight (Tx.requestAuthData tx address (signerChange 0 99) noFlags))) $
      stopMockAuthServer (server f)

    received <- waitForChanges third height
    map (\change -> change.address) received @?= [addressBytes address]
    assertBool "the change carries auth data" (all (\change -> change.auth_data /= Nothing) received)

errorBadAuthCard :: Assertion
errorBadAuthCard = withFixture $ \f -> do
  let bad address = set @"address_for_db" address (card f)
  -- Nothing listens there, the name does not resolve, and the last is no
  -- address at all.
  void (addFullAuthChangeSubscriber (subs f) (bad "localhost:12345"))
  addFullAuthChangeSubscriber (subs f) (bad "unresolvable:12345") >>= (@?= Nothing)
  addFullAuthChangeSubscriber (subs f) (bad "unparseable_nonsense") >>= (@?= Nothing)
  subscribe (subs f) (card f)

  let address = makeAddressFromInt 0x5555
      height = 1
  grantStorageToken (dao f) address kStorageTokens
  commitBlockWith f height (\tx -> void (expectRight (Tx.requestAuthData tx address (signerChange 0 99) noFlags))) (pure ())

  -- The good server still received the change.
  received <- waitForChanges (server f) height
  map (\change -> change.address) received @?= [addressBytes address]
  assertBool "the change carries auth data" (all (\change -> change.auth_data /= Nothing) received)

-- An auth server with a strict ordered-height gate: it does not complete a
-- chunk of height H until H-1 has been processed.  Concurrent publishes must
-- not be serialised on the client side while one waits at that gate.  The
-- publishes are empty, so each height is a run of one chunk and one call.
data OrderedServer = OrderedServer
  { processedHeight :: IORef BlockHeight
  , lastArrivedHeight :: IORef BlockHeight
  , arrivals :: IORef Int
  , completed :: IORef Int
  , activeCalls :: IORef Int
  , shutdown :: IORef Bool
  }

orderedService :: OrderedServer -> Service
orderedService s =
  authDB1Service
    AuthDB1
      { authdb_forward_key_changes_chunk = \chunk -> do
          bump (activeCalls s) 1
          bump (arrivals s) 1
          atomicWriteIORef (lastArrivedHeight s) chunk.height
          -- The wait runs off the connection's own thread, as the C++
          -- handler waits suspended, so later calls are still dispatched.
          pure . Later $ do
            let gate = do
                  processed <- readIORef (processedHeight s)
                  stop <- readIORef (shutdown s)
                  if
                    | processed + 1 == chunk.height -> do
                        atomicWriteIORef (processedHeight s) chunk.height
                        bump (completed s) 1
                    | stop -> pure ()
                    | otherwise -> threadDelay 1000 >> gate
            gate
            bump (activeCalls s) (-1)
      }
  where
    bump ref n = atomicModifyIORef' ref (\v -> (v + n, ()))

outOfOrderAuthPublishProgresses :: Assertion
outOfOrderAuthPublishProgresses = withFixture $ \f -> do
  ordered <- OrderedServer <$> newIORef 0 <*> newIORef 0 <*> newIORef 0 <*> newIORef 0 <*> newIORef 0 <*> newIORef False
  addr <- resolveBindAddr "127.0.0.1" 0
  bracket (listen addr defaultMaxMessageSize (\_ -> pure [orderedService ordered])) stopListener $ \listener -> do
    subscribe (subs f) (cardFor (listenerPort listener))
    let reaches what ref n = eventually what ((\v -> if v >= n then Just () else Nothing) <$> readIORef ref)

    -- Publish height 2 first.  The server holds it at its gate, since it
    -- has processed nothing yet.
    detachedPublishAuthChanges (subs f) 2 []
    reaches "height 2 to reach the auth server" (arrivals ordered) 1
    readIORef (lastArrivedHeight ordered) >>= (@?= 2)

    -- Now publish height 1.  Were publishes serialised, height 1 could not
    -- be sent while height 2 waits at the gate, and this would time out.
    detachedPublishAuthChanges (subs f) 1 []
    reaches "both auth publishes to complete" (completed ordered) 2

    readIORef (arrivals ordered) >>= (@?= 2)
    readIORef (completed ordered) >>= (@?= 2)

    atomicWriteIORef (shutdown ordered) True
    eventually "the publishers to leave the server" ((\v -> if v == 0 then Just () else Nothing) <$> readIORef (activeCalls ordered))

-- | A token from text, zero padded to the token's width.
protocolFromText :: String -> ProtocolCommit
protocolFromText text = BC.pack (take kHogdProtocolLen (text ++ repeat '\0'))

malformedProtocolAuthCard :: Assertion
malformedProtocolAuthCard = withFixture $ \f -> withContext (const (pure ())) $ \ctx -> do
  let intro c = invoke (authService ctx) dBAuth1'dbauth_intro c
      with protocol = set @"protocol" protocol (card f)
      failure = DBAuthIntroResult'default DBAuthIntroOutcome'kIntroFailure
  intro (with (BS.replicate kHogdProtocolLen 0)) >>= (@?= failure)
  intro (with (protocolFromText "wrong/000000000000")) >>= (@?= failure)
  -- A short token padded out to the width, sharing a prefix with the real
  -- one: the padding is part of the token's identity, not filler.
  intro (with (protocolFromText (take 12 (BC.unpack kHogdProtocol)))) >>= (@?= failure)

  valid <- intro (card f)
  disc_DBAuthIntroResult valid @?= DBAuthIntroOutcome'kIntroSuccess

-- A block's auth-change publish for height H is dispatched (capturing the
-- subscriber set) while the committed tip still reads H-1, and a new
-- subscriber is added in that window.  The new subscriber has missed height
-- H's publish, which is never re-sent.  Were the intro to report only the
-- committed height H-1, the auth server would start at H-1 and then wait
-- forever for H once a later height streams in.  The intro must report a
-- height that covers any publish already dispatched.
introHeightCoversPublishedHeight :: Assertion
introHeightCoversPublishedHeight = withMockAuthServer $ \mock -> do
  let committedHeight = 4
      publishedHeight = committedHeight + 1
      seed d = void (expectRight (Dao.writeDbTip d (set @"id" 0 (tipAtHeight committedHeight))))
  withContext seed $ \ctx -> do
    getHeightThreadsafe ctx >>= (@?= committedHeight)

    -- Height H's publish is dispatched before the subscriber is added, the
    -- worst case of the race.  Running it synchronously guarantees the
    -- (empty) subscriber set has been captured.
    publishAuthChanges (getAuthSubscriptions ctx) publishedHeight []

    invoke (authService ctx) dBAuth1'dbauth_intro (mockAuthCard mock) >>= \case
      DBAuthIntroResult'kIntroSuccess current -> assertBool "the intro covers the published height" (current >= publishedHeight)
      other -> assertFailure ("the intro failed: " ++ show other)

-- A committed auth row carries the height of the block that wrote it, and
-- an auth read does not leak a row written by a height newer than the
-- height the query was accepted for.
authRpcRejectsFutureRow :: Assertion
authRpcRejectsFutureRow = withRacedAuthChange $ \ctx -> do
  -- Write side: the committed row is stamped with the height that wrote it.
  committed <- expectRight (Dao.readAddressAuthData (getDao ctx) racedAddress)
  committed.required_weight @?= 7
  committed.last_written_height @?= kNextHeight

  -- Read side: the query is accepted for kAcceptedHeight, but the live row
  -- was written by kNextHeight.
  result <- invoke (authService ctx) dBAuth1'authdb_get_auth_data (kAcceptedHeight, addressBytes racedAddress)
  result @?= DBAuthResult'default DBAuthError'kDBAuthStaleBlockHeight

authRpcBatchRejectsFutureRow :: Assertion
authRpcBatchRejectsFutureRow = withRacedAuthChange $ \ctx -> do
  result <-
    invoke (authService ctx) dBAuth1'authdb_get_auth_data_batch (kAcceptedHeight, V.singleton (addressBytes racedAddress))
  V.toList result @?= [DBAuthResult'default DBAuthError'kDBAuthStaleBlockHeight]

-- The scheduler's read validates against the committed block id, but the
-- stored tip lags the applied data the same way the height does.
schedRpcRejectsFutureRow :: Assertion
schedRpcRejectsFutureRow = withRacedAuthChange $ \ctx -> do
  sched <- newSchedRpc ctx
  -- Block 0 is still the committed tip, so the id check passes, but the
  -- auth row was written by height 1.
  result <-
    invoke (schedService sched) dbSched1'dbsched_get_address_auth_data (0, V.singleton (addressBytes racedAddress))
  disc_DbAddressAuthDataBatchResult result @?= DbSchedResult'DbSchedResultError

-- Connecting where nothing listens fails with an error value, "connection
-- refused", rather than anything worse.
connectionRefused :: Assertion
connectionRefused = attempt (5 :: Int)
  where
    attempt 0 = assertFailure "every probe port was grabbed by a concurrent listener"
    attempt n = do
      -- Reserve a loopback port, release it, and connect at once; nothing
      -- listens there.  Another process can be handed the port in between;
      -- when that race hits, retry with a fresh port.
      port <- bracket (N.socket N.AF_INET N.Stream N.defaultProtocol) N.close $ \probe -> do
        N.bind probe (N.SockAddrInet 0 (N.tupleToHostAddress (127, 0, 0, 1)))
        N.getSocketName probe >>= \case
          N.SockAddrInet p _ -> pure (fromIntegral p :: Word16)
          _ -> assertFailure "the probe socket has no port"
      try (connect "127.0.0.1" port defaultMaxMessageSize []) >>= \case
        Right stream -> closeStream stream >> attempt (n - 1)
        Left (e :: IOException) -> assertBool ("connection refused, not " ++ show e) (isDoesNotExistError e)
