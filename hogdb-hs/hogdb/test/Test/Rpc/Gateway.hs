-- | The gateway-facing RPC service (@hog_db/rpc_from_gateway_test.cc@):
-- reads against the latest committed state.
module Test.Rpc.Gateway (tests) where

import Control.Concurrent
import Control.Monad
import Data.ByteString qualified as BS
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Protocol
import Hogdb.AuthSubscriptions (kMaxKeyChangesPerChunk, newAuthSubscriptions)
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.Dao (Dao)
import Hogdb.Dao qualified as Dao
import Hogdb.InvokeTx qualified as Tx
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Rpc.Gateway
import Hogdb.RpcContext
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Hogdb.XdrUtil
import Test.LockSupport (expectRight)
import Test.RpcSupport
import Test.Tasty
import Test.Tasty.HUnit
import X23.Rpc (call, defaultMaxMessageSize)

-- A context over a database seeded first, and the gateway service on it.
withGateway :: (Dao -> IO ()) -> (RpcContext -> (AddressAndKeyBatch -> IO DbGatewayResult) -> IO a) -> IO a
withGateway seed act = withContext seed $ \ctx ->
  act ctx (invoke (gatewayService ctx) dbGateway1'dbgateway_get_items)

getConfig :: RpcContext -> IO DbGatewayConfigResult
getConfig ctx = invoke (gatewayService ctx) dbGateway1'dbgateway_get_config ()

-- | The items of a successful batch read.
itemsOf :: HasCallStack => DbGatewayResult -> IO [DbGatewayItemResult]
itemsOf = \case
  DbGatewayResult'kRPCNone payload -> pure (V.toList payload.items)
  other -> assertFailure ("the batch read failed: " ++ show (disc_DbGatewayResult other))

nnintItem :: Integer -> DbGatewayItemResult
nnintItem v = DbGatewayItemResult'kRPCNone (WireStorageItem'kItemTypeNonnegativeInt (int128ToXdr (fromInteger v)))

notFoundItem :: DbGatewayItemResult
notFoundItem = DbGatewayItemResult'default RPCError'kRPCNotFound

v0 :: NetworkConfig -> NetworkConfigV0
v0 (NetworkConfig'0 config) = config

zeroAddress :: ContractAddress
zeroAddress = BS.replicate 32 0

-- | The address that is zero but for its first byte.
addressTagged :: Word8 -> ContractAddress
addressTagged tag = BS.cons tag (BS.replicate 31 0)

seedBalance :: ContractAddress -> Integer -> Dao -> IO ()
seedBalance address amount dao = void (expectRight (Dao.writeAddressBalance dao (mkAddress address) (fromInteger amount)))

tests :: TestTree
tests =
  testGroup
    "rpc_from_gateway"
    [ testGroup
        "HogDbGatewayRpcTest"
        [ testCase "ContractReadReturnsStoredBytes" contractReadReturnsStoredBytes
        , testCase "ContractReadPreservesCorruptBytesForCallerValidation" contractReadPreservesCorruptBytes
        , testCase "GetItemsReturnsSeededBalance" getItemsReturnsSeededBalance
        , testCase "MetadataReadPreservesDeploymentAndMissingRow" metadataRead
        , testCase "OutboundQueueReadIsNotFound" outboundQueueReadIsNotFound
        , testCase "ConfigPreservesStatedValuesAndResolvesDefaults" configPreservesStatedValues
        , testCase "ConfigPricesRemainFixedAfterGenesis" configPricesRemainFixed
        , testCase "ConfigDoesNotInventMissingPrices" configDoesNotInventMissingPrices
        , testCase "ConfigWaitsForPublishedTipAndPrices" configWaitsForPublication
        , testCase "GetItemsMissingBalanceIsNotFound" getItemsMissingBalance
        , testCase "GetItemsContractDataNNIntDecodesCanonicalBytes" getItemsContractDataNNInt
        , testCase "GetItemsWaitsOutCommitPublication" getItemsWaitsOutCommitPublication
        , testCase "GetItemsRejectsBatchesOverCap" getItemsRejectsBatchesOverCap
        , testCase "GetItemsReturnsBytestringsIntact" getItemsReturnsBytestringsIntact
        , testCase "GetItemsReportsOversizedBytestringRow" getItemsReportsOversizedBytestringRow
        , testCase "GetItemsRejectsResponseOverByteBudget" getItemsRejectsResponseOverByteBudget
        , testCase "DispatchedGetItemsOwnsBatchAcrossCommitPublication" dispatchedGetItemsAcrossPublication
        , testCase "CommittedReadStaleDetectsTipAdvance" committedReadStaleDetectsTipAdvance
        ]
    ]

contractReadReturnsStoredBytes :: Assertion
contractReadReturnsStoredBytes = withContext (const (pure ())) $ \ctx -> do
  let gateway = gatewayService ctx
      hashAt n = addressTagged n
  forM_ (zip [1 ..] [0, 1, 3, 12, 200000 :: Int]) $ \(n, len) -> do
    let stored = BS.pack [fromIntegral (i * 31 + 7) | i <- [0 .. len - 1]]
        expected = DbGatewayContractResult'kRPCNone stored
    void (expectRight (Dao.writeContractCode (getDao ctx) (hashAt n) stored))
    wire <- invokeWire gateway dbGateway1'dbgateway_get_contract (hashAt n)
    wire @?= encode expected
    decode wire @?= Right expected
  missing <- invokeWire gateway dbGateway1'dbgateway_get_contract (hashAt 6)
  missing @?= encode (DbGatewayContractResult'default RPCError'kRPCNotFound)

contractReadPreservesCorruptBytes :: Assertion
contractReadPreservesCorruptBytes = do
  let bytes = BS.replicate 4 0
  withContext (\dao -> void (expectRight (Dao.writeContractCode dao zeroHash bytes))) $ \ctx -> do
    result <- invoke (gatewayService ctx) dbGateway1'dbgateway_get_contract zeroHash
    result @?= DbGatewayContractResult'kRPCNone bytes

getItemsReturnsSeededBalance :: Assertion
getItemsReturnsSeededBalance = do
  -- Non-zero address so it cannot collide with the zero address used by the
  -- missing-balance case.
  let address = sequentialAddress 1
  withGateway (seedBalance address 12345) $ \_ getItems -> do
    items <- getItems (V.singleton (balanceQuery address)) >>= itemsOf
    items @?= [nnintItem 12345]

-- Nothing is ever stored at an outbound queue key, so a read finds nothing.
outboundQueueReadIsNotFound :: Assertion
outboundQueueReadIsNotFound =
  withGateway (const (pure ())) $ \_ getItems -> do
    let query = AddressAndKey {address = addressTagged 1, key = StorageKey'OutboundQueue}
    items <- getItems (V.singleton query) >>= itemsOf
    items @?= [notFoundItem]

metadataRead :: Assertion
metadataRead = do
  let address = addressTagged 1
      deployment =
        DeployedContractHash {hash = addressTagged 7, contract_size = 1000, contract_type = ContractType'kRv32}
      query a = AddressAndKey {address = a, key = StorageKey'Metadata}
  withGateway (\dao -> void (expectRight (Dao.writeAddressMetadata dao (mkAddress address) deployment))) $ \_ getItems -> do
    items <- getItems (V.fromList [query address, query (addressTagged 2)]) >>= itemsOf
    items
      @?= [ DbGatewayItemResult'kRPCNone (WireStorageItem'kItemTypeDeployedContractHash deployment)
          , notFoundItem
          ]

configPreservesStatedValues :: Assertion
configPreservesStatedValues = do
  let costs =
        set @"balance_cost" maxBound
          . set @"contract_deployment_cost_per_byte" 0
          $ Cost.toXdr Cost.defaultCostModel
      sha256Buffers = ConfigParamID'kConfigParamMaxSHA256Buffers
      stating value tip = set @"network_config" (Params.setParam tip.network_config sha256Buffers value) tip
  withContext (\dao -> void (expectRight (Dao.writeCostModel dao (Cost.fromXdr costs)))) $ \ctx -> do
    let tip = stating 7 (tipAtHeight 42)
    setTip ctx tip
    getConfig ctx >>= \case
      DbGatewayConfigResult'kRPCNone config -> do
        config.tip @?= tip
        config.storage_cost_model @?= costs
        V.length (v0 config.tip.network_config).params @?= 1
        Params.fromConfig (v0 config.effective_config) @?= Params.fromConfig (v0 tip.network_config)
        V.length (v0 config.effective_config).params
          @?= fromIntegral (discToInteger Params.kHighestConfigParamID) + 1
      other -> assertFailure ("get_config failed: " ++ show (disc_DbGatewayConfigResult other))

    let later = stating 9 (withHeight 43 tip)
    setTip ctx later
    getConfig ctx >>= \case
      DbGatewayConfigResult'kRPCNone config -> do
        config.tip @?= later
        Params.inForce (Params.fromConfig (v0 config.effective_config)) sha256Buffers @?= 9
        config.storage_cost_model @?= costs
      other -> assertFailure ("get_config failed: " ++ show (disc_DbGatewayConfigResult other))

configPricesRemainFixed :: Assertion
configPricesRemainFixed = do
  let costs = Cost.toXdr Cost.defaultCostModel
      tip = tipAtHeight 42
  withContext (\dao -> void (expectRight (Dao.writeCostModel dao (Cost.fromXdr costs)))) $ \ctx -> do
    setTip ctx tip
    let replacement = set @"balance_cost" maxBound costs
    Dao.writeCostModel (getDao ctx) (Cost.fromXdr replacement) >>= \r ->
      assertBool "the cost model cannot be replaced" (either (const True) (const False) r)
    getConfig ctx >>= \case
      DbGatewayConfigResult'kRPCNone config -> do
        config.tip @?= tip
        config.storage_cost_model @?= costs
      other -> assertFailure ("get_config failed: " ++ show (disc_DbGatewayConfigResult other))

configDoesNotInventMissingPrices :: Assertion
configDoesNotInventMissingPrices = withContext (const (pure ())) $ \ctx -> do
  setTip ctx (tipAtHeight (-1))
  getConfig ctx >>= \r -> disc_DbGatewayConfigResult r @?= RPCError'kRPCNotFound
  setTip ctx (tipAtHeight 0)
  getConfig ctx >>= \r -> disc_DbGatewayConfigResult r @?= RPCError'kRPCUnrecoverable

configWaitsForPublication :: Assertion
configWaitsForPublication = withContext (const (pure ())) $ \ctx -> do
  publication <- holdPublication ctx 0
  pending <- start (gatewayService ctx) dbGateway1'dbgateway_get_config () >>= stillPending
  threadDelay 20000
  finished pending >>= \done -> assertBool "the read waits while the commit publishes" (not done)

  -- Publish genesis while the read is suspended.  Neither the pre-genesis
  -- tip nor the missing cost model may be returned before publication
  -- finishes.
  let costs = Cost.defaultCostModel
      header = set @"config_hash" (addressTagged 42) (tipAtHeight 0).value.proposal_header
      tip = set @"id" 0 (set @"value" (set @"proposal_header" header def_ConsensusValue) def_DbTip)
  void (expectRight (Dao.writeCostModel (getDao ctx) costs))
  setTip ctx tip
  threadDelay 20000
  finished pending >>= \done -> assertBool "the read still waits" (not done)
  releasePublication publication

  wire <- collect pending
  case decode wire of
    Right (DbGatewayConfigResult'kRPCNone config) -> do
      config.tip @?= tip
      config.storage_cost_model @?= Cost.toXdr costs
      V.length (v0 config.tip.network_config).params @?= 0
      config.effective_config @?= Params.statedDefaults
    other -> assertFailure ("get_config failed: " ++ show (fmap disc_DbGatewayConfigResult other))

-- Querying an address that was never written returns per-item kRPCNotFound
-- while the outer batch result stays kRPCNone.
getItemsMissingBalance :: Assertion
getItemsMissingBalance = withGateway (const (pure ())) $ \_ getItems -> do
  -- Nothing is seeded, so the zero address has no balance row.
  items <- getItems (V.singleton (balanceQuery zeroAddress)) >>= itemsOf
  items @?= [notFoundItem]

-- Contract-data integers must be decoded from canonical XDR bytes, not
-- reinterpreted as a host-endian integer.
getItemsContractDataNNInt :: Assertion
getItemsContractDataNNInt = do
  let address = addressTagged 42
      query = dataKey address 7
      itemKey = makeItemKey query
      seed dao = do
        seedBalance address 1000000 dao
        subs <- newAuthSubscriptions kMaxKeyChangesPerChunk
        withWorker subs $ \worker -> do
          baseHash <- Dao.computeFullDbHash dao
          block <- directBlock dao Cost.defaultCostModel worker 1
          tx <- Tx.newInvokeTx block
          void (expectRight (Tx.requestNNInt128SetAdd tx itemKey 1 0 noFlags))
          expectSynced tx
          void (expectRight (Tx.commit tx))
          void (expectRight (BlockTx.close block baseHash))
          void (expectRight (BlockTx.commit block))
        expectRight (Dao.readNNInt128 dao itemKey) >>= (@?= 1)
  withGateway seed $ \_ getItems -> do
    items <- getItems (V.singleton query) >>= itemsOf
    items @?= [nnintItem 1]

-- While a commit is mid-publication, a committed-tip read waits instead of
-- reading a tip that is inconsistent with the data just applied; once the
-- publication finishes the read proceeds.
--
-- Releasing the guard does not advance the tip, so after the wait the
-- staleness check passes on the first attempt and the retry is not taken;
-- the staleness decision that drives the retry is covered by
-- CommittedReadStaleDetectsTipAdvance.
getItemsWaitsOutCommitPublication :: Assertion
getItemsWaitsOutCommitPublication = do
  let address = sequentialAddress 1
  withGateway (seedBalance address 12345) $ \ctx getItems -> do
    -- Hold a commit publication open, then release it from another thread
    -- once the gateway has had a chance to observe it and block in the wait.
    publication <- holdPublication ctx 1
    releaser <- defer (threadDelay 50000 >> releasePublication publication)
    result <- getItems (V.singleton (balanceQuery address))
    collect releaser
    items <- itemsOf result
    items @?= [nnintItem 12345]

-- A batch at the cap is serviced; one item over the cap is rejected
-- wholesale before any reads.
getItemsRejectsBatchesOverCap :: Assertion
getItemsRejectsBatchesOverCap = withGateway (const (pure ())) $ \_ getItems -> do
  -- Nothing is seeded, so each item is a cheap miss.
  let atCap = V.replicate kMaxBatchItems (balanceQuery zeroAddress)
  items <- getItems atCap >>= itemsOf
  length items @?= kMaxBatchItems

  rejected <- getItems (V.snoc atCap (balanceQuery zeroAddress))
  disc_DbGatewayResult rejected @?= RPCError'kRPCUnrecoverable

-- Bytestrings go out as the rows read, so check they reach the client
-- intact on every padding case and at the ceiling, batched with an item of
-- another type, and that the reply's bytes are exactly the DbGatewayResult's
-- encoding.
getItemsReturnsBytestringsIntact :: Assertion
getItemsReturnsBytestringsIntact = do
  let address = addressTagged 0x44
      lengths = [0, 1, 3, 13, kBytestringCeilingLen]
      queries = [dataKey address tag | tag <- [1 .. fromIntegral (length lengths)]]
      values = map patternedBytes lengths
      seed dao = do
        seedBalance address 777 dao
        forM_ (zip queries values) $ \(query, value) ->
          void (expectRight (Dao.writeBytes dao (makeItemKey query) value))
  withContext seed $ \ctx -> do
    wire <- invokeWire (gatewayService ctx) dbGateway1'dbgateway_get_items (V.fromList (balanceQuery address : queries))
    result <- either (\e -> assertFailure ("reply does not decode: " ++ show e)) pure (decode wire)
    encode result @?= wire
    items <- itemsOf result
    items @?= nnintItem 777 : [DbGatewayItemResult'kRPCNone (WireStorageItem'kItemTypeBytestring v) | v <- values]

-- A stored row longer than any Bytestring is corrupt state: its item
-- carries the error, not an opaque the client's decode would reject.
getItemsReportsOversizedBytestringRow :: Assertion
getItemsReportsOversizedBytestringRow = do
  let query = dataKey (addressTagged 0x55) 1
      value = BS.replicate (kBytestringCeilingLen + 4) 0xCD
  withGateway (\dao -> void (expectRight (Dao.writeBytes dao (makeItemKey query) value))) $ \_ getItems -> do
    items <- getItems (V.singleton query) >>= itemsOf
    items @?= [DbGatewayItemResult'default RPCError'kRPCUnrecoverable]

-- Item count alone does not bound response size; an oversized response is
-- rejected even when the item count stays under the cap.
getItemsRejectsResponseOverByteBudget :: Assertion
getItemsRejectsResponseOverByteBudget = do
  let query = dataKey (addressTagged 0x33) 9
      -- One large bytestring, duplicated just past the byte budget but
      -- under the count cap, so this exercises the byte budget.
      valueBytes = 60000
      count = kMaxResponseBytes `div` valueBytes + 2
  assertBool "under the count cap" (count < kMaxBatchItems)
  withGateway (\dao -> void (expectRight (Dao.writeBytes dao (makeItemKey query) (BS.replicate valueBytes 0xAB)))) $ \_ getItems -> do
    result <- getItems (V.replicate count query)
    disc_DbGatewayResult result @?= RPCError'kRPCUnrecoverable

-- A batch read dispatched off a connection while a commit publishes is
-- answered, whole, once the publication ends: the handler keeps its batch
-- across the wait.
dispatchedGetItemsAcrossPublication :: Assertion
dispatchedGetItemsAcrossPublication = do
  let first = addressTagged 1
      second = addressTagged 2
      seed dao = seedBalance first 12345 dao >> seedBalance second 67890 dao
  withContext seed $ \ctx ->
    withLoopback defaultMaxMessageSize [gatewayService ctx] $ \client -> do
      publication <- holdPublication ctx 1
      reply <-
        defer (call client dbGateway1'dbgateway_get_items (V.fromList (map balanceQuery [first, zeroAddress, second])))
      -- The held publication forces the handler to wait.
      threadDelay 50000
      finished reply >>= \done -> assertBool "the read waits while the commit publishes" (not done)
      releasePublication publication
      items <- collect reply >>= itemsOf
      items @?= [nnintItem 12345, notFoundItem, nnintItem 67890]

-- A snapshot of the tip is stale once the tip has advanced past it, and
-- fresh while it is the current tip.
committedReadStaleDetectsTipAdvance :: Assertion
committedReadStaleDetectsTipAdvance = withContext (const (pure ())) $ \ctx -> do
  before <- getTip ctx
  isCommittedReadStale ctx before >>= (@?= False)

  commitTip ctx 7 7

  -- The pre-advance snapshot is now stale; the current tip is not.
  isCommittedReadStale ctx before >>= (@?= True)
  getTip ctx >>= isCommittedReadStale ctx >>= (@?= False)
