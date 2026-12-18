-- | Differential tests: the same RPC traffic is sent to the C++ @hog-db@ and
-- to the Haskell one, and everything observable must be equal: every reply,
-- every state hash, what the scheduler and auth server are told, and what a
-- restart recovers.  The two also open each other's data directories.
--
-- The suite needs both binaries (see 'findBinary') and reports itself
-- skipped when the C++ one has not been built.
module Main (main) where

import Control.Concurrent
import Control.Exception
import Control.Monad
import Data.Bits
import Data.ByteString qualified as BS
import Data.ByteString.Builder qualified as B
import Data.ByteString.Lazy qualified as BL
import Data.ByteString.Char8 qualified as BC
import Data.IORef
import Data.List (sortOn)
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as M
import Data.Vector qualified as V
import Data.Word
import GHC.Clock (getMonotonicTime)
import Hogd.Base.Bytes (encodeHex)
import Hogd.Protocol
import Hogd.Protocol.Version (kHogdProtocol)
import Hogdb.Genesis
import Hogdb.StorageCost qualified as Cost
import Hogdb.XdrUtil
import Node
import System.Environment (lookupEnv)
import System.IO (hPutStrLn, stderr)
import System.IO.Unsafe (unsafePerformIO)
import System.Timeout (timeout)
import Test.Tasty
import Test.Tasty.HUnit
import X23.Rpc
import X23.Rpc.Msg (showStat)

main :: IO ()
main = do
  cxx <- findBinary Cxx
  hs <- findBinary Haskell
  -- HOGDB_DIFF_SEEDS=n runs n random scenarios instead of the default few.
  seeds <- maybe 8 read <$> lookupEnv "HOGDB_DIFF_SEEDS"
  -- HOGD_REQUIRE_CXX=1 (set in CI) makes a missing binary a failure rather
  -- than a skip.
  required <- (/= Nothing) <$> lookupEnv "HOGD_REQUIRE_CXX"
  let missing what
        | required = testCase "differential tests" (assertFailure ("no " ++ what ++ " hog-db binary"))
        | otherwise = testCase ("differential tests (skipped: no " ++ what ++ " hog-db binary)") (pure ())
  -- HOGDB_BENCH="workers transactions" times that load on each server
  -- instead of running the tests.
  bench <- lookupEnv "HOGDB_BENCH"
  case (bench, cxx, hs) of
    (Just spec, Just c, Just h) | [workers, count] <- map read (words spec) -> benchmark c h workers count
    _ -> defaultMain $ case (cxx, hs) of
      (Just c, Just h) -> tests c h [1 .. seeds]
      (Nothing, _) -> missing "C++"
      (_, Nothing) -> missing "Haskell"

tests :: FilePath -> FilePath -> [Word64] -> TestTree
tests cxx hs seeds
  -- HOGDB_DIFF_ONLY=concurrent runs that scenario once per seed and nothing
  -- else, to chase something rare in it.
  | only == Just "concurrent" =
      testGroup "repeated" [testCase ("concurrent executors, run " ++ show n) (differential cxx hs concurrentExecutors) | n <- seeds]
  | otherwise = allTests cxx hs seeds
  where
    only = unsafePerformIO (lookupEnv "HOGDB_DIFF_ONLY")

allTests :: FilePath -> FilePath -> [Word64] -> TestTree
allTests cxx hs seeds =
  testGroup
    "C++ and Haskell hog-db agree"
    ( testCase "scripted block lifecycle" (differential cxx hs scripted)
        : [testCase ("random traffic, seed " ++ show seed) (differential cxx hs (randomTraffic seed)) | seed <- seeds]
        ++ [ testCase "each opens the other's database" (crossOpen cxx hs)
           , testCase "recovering to an earlier height" (recoverToEarlierHeight cxx hs)
           , testCase "concurrent executors" (differential cxx hs concurrentExecutors)
           ]
        ++ [ testCase ("calls with arbitrary argument bytes, seed " ++ show seed) (differential cxx hs (arbitraryCalls seed))
           | seed <- take (max 2 (length seeds `div` 4)) seeds
           ]
    )

--------------------------------------------------------------------------------
-- Recording and comparing

-- | What a scenario saw, in order: a label and the rendering of a value.
type Log = IORef [(String, String)]

observe :: Show a => Log -> String -> a -> IO ()
observe logRef label value = modifyIORef' logRef ((label, show value) :)

-- | A scenario drives one node and records what it observes.
type Scenario = Log -> FakePeers -> Node -> IO ()

runScenario :: Impl -> FilePath -> Scenario -> IO [(String, String)]
runScenario impl bin scenario =
  withTempDir "hogdb-diff" $ \dir -> withFakePeers $ \peers ->
    withNode impl bin dir (Just (coordinatorAddress peers)) [] $ \node -> do
      logRef <- newIORef []
      timed ("scenario on " ++ show impl) (scenario logRef peers node)
      reverse <$> readIORef logRef

assertSameLog :: [(String, String)] -> [(String, String)] -> Assertion
assertSameLog cxxLog hsLog = do
  forM_ (zip3 [0 :: Int ..] cxxLog hsLog) $ \(i, c, h) ->
    when (c /= h) $
      assertFailure $
        unlines
          [ "observation " ++ show i ++ " differs"
          , "  C++:     " ++ fst c ++ " = " ++ clip (snd c)
          , "  Haskell: " ++ fst h ++ " = " ++ clip (snd h)
          , "  previous: " ++ show (map fst (take 5 (reverse (take i cxxLog))))
          ]
  length hsLog @?= length cxxLog
  where
    clip s = if length s > 1500 then take 1500 s ++ "..." else s

differential :: FilePath -> FilePath -> Scenario -> Assertion
differential cxx hs scenario = do
  cxxLog <- runScenario Cxx cxx scenario
  hsLog <- runScenario Haskell hs scenario
  -- HOGDB_DIFF_STATS=1 prints how often each kind of reply was seen, to
  -- judge what a scenario actually exercises.
  stats <- lookupEnv "HOGDB_DIFF_STATS"
  when (stats /= Nothing) $ do
    let kind (label, value) = takeWhile (/= ' ') label ++ " -> " ++ take 70 (filter (/= '\n') value)
        histogram = M.toList (M.fromListWith (+) [(kind o, 1 :: Int) | o <- cxxLog, takeWhile (/= ' ') (fst o) `elem` ["push", "commit", "pop", "abort", "close", "create"]])
    forM_ histogram $ \(k, n) -> hPutStrLn stderr (show n ++ "\t" ++ k)
  -- HOGDB_DIFF_DUMP=1 prints the whole observation log of the C++ server.
  dump <- lookupEnv "HOGDB_DIFF_DUMP"
  when (dump /= Nothing) $
    forM_ cxxLog $ \(label, value) -> hPutStrLn stderr (label ++ " -> " ++ take 300 (filter (/= '\n') value))
  assertBool "the scenario observed something" (length cxxLog > 10)
  assertSameLog cxxLog hsLog

--------------------------------------------------------------------------------
-- Building blocks

address :: Int -> ContractAddress
address n = BS.replicate 31 0xa0 <> BS.singleton (fromIntegral n)

dataKey :: Int -> Int -> AddressAndKey
dataKey a k = AddressAndKey {address = address a, key = StorageKey'ContractData (BS.replicate 31 0x0b <> BS.singleton (fromIntegral k))}

balanceKey, authKey, metadataKey, replayKey, outboxKey :: Int -> AddressAndKey
outboxKey a = AddressAndKey {address = address a, key = StorageKey'OutboundQueue}
balanceKey a = AddressAndKey {address = address a, key = StorageKey'FreeNativeTokenBalance}
authKey a = AddressAndKey {address = address a, key = StorageKey'AuthData}
metadataKey a = AddressAndKey {address = address a, key = StorageKey'Metadata}
replayKey a = AddressAndKey {address = address a, key = StorageKey'ReplayCache}

delta :: AddressAndKey -> StorageDelta -> FlaggedStorageDelta
delta k d = FlaggedStorageDelta {addrkey = k, delta = d, flags = 0}

exclusive :: FlaggedStorageDelta -> FlaggedStorageDelta
exclusive = set @"flags" 1

addInt :: Integer -> StorageDelta
addInt = StorageDelta'kDeltaTypeNonnegativeIntAdd . int128ToXdr . fromInteger

setAdd :: Integer -> Integer -> StorageDelta
setAdd base d =
  StorageDelta'kDeltaTypeNonnegativeIntSetAdd
    NonnegativeInt128SetAddArgs {set_value = int128ToXdr (fromInteger base), add_value = int128ToXdr (fromInteger d)}

setBytes :: ByteString -> StorageDelta
setBytes = StorageDelta'kDeltaTypeBytestringSet

-- | A transaction's count so far of inserts into an outbound queue.
outboundInserts :: Word32 -> StorageDelta
outboundInserts = StorageDelta'kDeltaTypeOutboundQueueInsert

queueInsert :: [ByteString] -> StorageDelta
queueInsert entries =
  StorageDelta'kDeltaTypeRetrocausalQueue
    RetrocausalQueueDelta
      { consume = RetrocausalQueueConsume'kRcqNoConsume
      , insert = RetrocausalQueueInsertDelta {added_entries = V.fromList entries}
      , observed_concurrent_entries = V.empty
      }

publicKey :: Int -> PublicKeyConfigOpt
publicKey n = Just PublicKeyConfig {key = PublicKey'Ed25519 (BS.replicate 32 (fromIntegral n)), max_weight = fromIntegral n}

authChange :: [(Word32, PublicKeyConfigOpt)] -> Maybe Word32 -> StorageDelta
authChange signers weight =
  StorageDelta'kDeltaTypeAuthDataChange
    AuthDataChangeArgs
      { auth_data_change_signers = V.fromList [AuthDataChangeSigner {public_key_id = i, public_key = pk} | (i, pk) <- signers]
      , new_required_weight = weight
      }

uniquifier :: BlockHeight -> Word64 -> StorageDelta
uniquifier expiry nonce =
  StorageDelta'kDeltaTypeConsumeUniquifier
    ConsumeUniquifierArgs {uniquifier = Uniquifier {block_expiry_height = expiry, nonce = nonce}}

contract :: Int -> Contract
contract n = Contract'kRv32 ContractBlob {data_ = BS.replicate (40 + n) (fromIntegral n)}

bigContract :: Contract
bigContract = Contract'kRv32 ContractBlob {data_ = BS.pack (take 200000 (cycle [0 .. 250]))}

deployment :: Int -> DeployedContractHash
deployment n =
  let encoded = encode (contract n)
   in DeployedContractHash {hash = sha256Xdr (contract n), contract_size = fromIntegral (BS.length encoded), contract_type = ContractType'kRv32}

networkHash :: NetworkHash
networkHash = BS.replicate 32 0x4e

genesis :: GenesisConfiguration
genesis =
  buildGenesisConfiguration networkHash Cost.defaultCostModel (Contract'kRv32 ContractBlob {data_ = "root contract"}) stockNetworkConfig Nothing

-- | The consensus value of a block at a height: what the scheduler would
-- send at commit, as far as the database looks at it.
consensusValue :: BlockHeight -> StorageShortHash -> ConsensusValue
consensusValue height storageHash =
  set
    @"proposal_header"
    ( set @"block_height" height
        . set @"block_timepoint" (1000 + fromIntegral height)
        . set @"network_hash" networkHash
        . set @"config_hash" (computeGenesisConfigHash genesis)
        . set @"storage_hash" storageHash
        $ def_ProposalHeader
    )
    def_ConsensusValue

-- Calls, each recorded under a label.

exec :: Show r => Log -> Node -> String -> Procedure a r -> a -> IO r
exec logRef node label p args = do
  r <- timed (nodeName node ++ " " ++ label) (call (nodeExec node) p args)
  observe logRef label r
  pure r

sched :: Show r => Log -> Node -> String -> Procedure a r -> a -> IO r
sched logRef node label p args = do
  r <- timed (nodeName node ++ " " ++ label) (call (nodeSched node) p args)
  observe logRef label r
  pure r

push :: Log -> Node -> BlockID -> TransactionID -> [FlaggedStorageDelta] -> Bool -> IO TryPushSubtransactionResult
push logRef node block tx deltas root =
  exec logRef node ("push " ++ show (block, tx)) databaseToExecutorInterfaceV1'try_push_new_subtransaction (block, tx, V.fromList deltas, root)

commitTx :: Log -> Node -> BlockID -> TransactionID -> [Contract] -> IO RPCError
commitTx logRef node block tx contracts =
  exec logRef node ("commit " ++ show (block, tx)) databaseToExecutorInterfaceV1'commit_transaction (block, tx, V.fromList contracts)

-- Push everything at the root and commit.
transact :: Log -> Node -> BlockID -> TransactionID -> [FlaggedStorageDelta] -> IO ()
transact logRef node block tx deltas = do
  _ <- push logRef node block tx deltas True
  void (commitTx logRef node block tx [])

openBlock :: Log -> Node -> BlockID -> BlockID -> BlockExecutionMode -> IO ()
openBlock logRef node parent block mode =
  void (sched logRef node ("create " ++ show block) dbSched1'dbsched_create_snapshot (parent, block, mode))

-- Close and commit a block, then record everything that follows from the
-- commit: the tip, and what the coordinator and the auth server were told.
finishBlock :: Log -> FakePeers -> Node -> BlockID -> BlockHeight -> IO ()
finishBlock logRef peers node block height = void (tryFinishBlock logRef peers node block height)

-- As 'finishBlock'; False if the block could not be committed, in which case
-- nothing is published and nothing is waited for.
tryFinishBlock :: Log -> FakePeers -> Node -> BlockID -> BlockHeight -> IO Bool
tryFinishBlock logRef peers node block height = do
  closed <- sched logRef node ("close " ++ show block) dbSched1'dbsched_close_snapshot block
  let storageHash = case closed of
        DbBlockResult'DbSchedResultOK ok -> ok.storage_hash
        _ -> BS.replicate 32 0
  committed <- sched logRef node ("commit " ++ show block) dbSched1'dbsched_commit_snapshot (block, consensusValue height storageHash)
  _ <- sched logRef node "tip" dbSched1'dbsched_get_tip ()
  case committed of
    DbBlockResult'DbSchedResultOK _ -> awaitPublished logRef peers height >> pure True
    _ -> pure False

-- The balance deltas and key changes of a height, once they have arrived.
-- Their order within a block is not fixed, so they are sorted.
awaitPublished :: Log -> FakePeers -> BlockHeight -> IO ()
awaitPublished logRef peers height = do
  transfers <- awaitRun (transferChunks peers) (\c -> c.block == height) (\c -> c.chunk_count)
  observe logRef ("balance deltas at " ++ show height) $
    fmap (sortOn (\d -> d.address) . concatMap (\c -> V.toList c.deltas)) transfers
  changes <- awaitRun (keyChangeChunks peers) (\c -> c.height == height) (\c -> c.chunk_count)
  observe logRef ("key changes at " ++ show height) $
    fmap (sortOn (\k -> k.address) . concatMap (\c -> V.toList c.changes)) changes
  where
    awaitRun :: IORef [c] -> (c -> Bool) -> (c -> Word32) -> IO (Maybe [c])
    awaitRun ref mine count = timed ("publication at " ++ show height) (timeout 10000000 loop)
      where
        loop = do
          got <- filter mine <$> readIORef ref
          case got of
            (c : _) | length got == fromIntegral (count c) -> pure got
            _ -> threadDelay 2000 >> loop

readItems :: Log -> Node -> BlockID -> [AddressAndKey] -> IO ()
readItems logRef node block keys = do
  forM_ keys $ \k ->
    void (exec logRef node ("item " ++ show k) databaseToExecutorInterfaceV1'get_snapshot_item (block, k))
  r <- call (nodeGateway node) dbGateway1'dbgateway_get_items (V.fromList keys)
  observe logRef "gateway items" r

allKeys :: [AddressAndKey]
allKeys = concat [[balanceKey a, authKey a, metadataKey a, outboxKey a] ++ [dataKey a k | k <- [0 .. 3]] | a <- [0 .. 3]]

loadGenesis :: Log -> Node -> IO ()
loadGenesis logRef node = do
  _ <- sched logRef node "genesis" dbSched1'dbsched_load_genesis_configuration (genesis, consensusValue 0 (BS.replicate 32 0))
  void (sched logRef node "tip after genesis" dbSched1'dbsched_get_tip ())

subscribeAuth :: Log -> FakePeers -> Node -> IO ()
subscribeAuth logRef peers node = do
  r <-
    timed (nodeName node ++ " auth intro") . call (nodeAuth node) dBAuth1'dbauth_intro $
      AuthCard
        { protocol = kHogdProtocol
        , upid = BS.replicate 8 1
        , address_for_db = BC.pack (authServerAddress peers)
        , address_for_mempool = ""
        }
  observe logRef "auth intro" r

-- Block 1 funds the addresses, so that later blocks can pay for storage.
fundingBlock :: Log -> FakePeers -> Node -> IO ()
fundingBlock logRef peers node = do
  openBlock logRef node 0 100 BlockExecutionMode'kBlockExecutionModeProposal
  _ <- exec logRef node "db tip for 100" databaseToExecutorInterfaceV1'get_db_tip (100, 1)
  transact logRef node 100 1 [delta (balanceKey a) (addInt 1000000000000) | a <- [0 .. 3]]
  finishBlock logRef peers node 100 1

--------------------------------------------------------------------------------
-- A scripted walk through the block lifecycle

scripted :: Scenario
scripted logRef peers node = do
  let ex :: Show r => String -> Procedure a r -> a -> IO r
      ex = exec logRef node
      sc :: Show r => String -> Procedure a r -> a -> IO r
      sc = sched logRef node
      proposal = BlockExecutionMode'kBlockExecutionModeProposal
  cards <- timed "shard card" $ timeout 10000000 (let loop = readIORef (shardCards peers) >>= \cs -> if null cs then threadDelay 2000 >> loop else pure cs in loop)
  observe logRef "shard card" (fmap (map (\c -> (c.protocol, c.block_height, c.identity))) cards)

  -- An empty database.
  sc "null" dbSched1'dbsched_null ()
  _ <- sc "tip of nothing" dbSched1'dbsched_get_tip ()
  _ <- ex "view of nothing" databaseToExecutorInterfaceV1'open_viewing_snapshot ()
  _ <- ex "close unknown view" databaseToExecutorInterfaceV1'close_viewing_snapshot 77
  call (nodeGateway node) dbGateway1'dbgateway_get_config () >>= observe logRef "config of nothing"
  call (nodeGateway node) dbGateway1'dbgateway_intro kHogdProtocol >>= observe logRef "gateway intro"
  call (nodeGateway node) dbGateway1'dbgateway_intro (BS.replicate 20 0x78) >>= observe logRef "gateway intro, wrong protocol"
  call (nodeAuth node) dBAuth1'dbauth_intro (AuthCard (BS.replicate 20 0x78) (BS.replicate 8 0) "127.0.0.1:1" "") >>= observe logRef "auth intro, wrong protocol"
  _ <- sc "create before genesis" dbSched1'dbsched_create_snapshot (0, 5, proposal)
  _ <- sc "abandon before genesis" dbSched1'dbsched_abandon_snapshot 5
  readItems logRef node 5 (take 4 allKeys)

  -- Genesis, once.
  loadGenesis logRef node
  _ <- sc "genesis again" dbSched1'dbsched_load_genesis_configuration (genesis, consensusValue 0 (BS.replicate 32 0))
  call (nodeGateway node) dbGateway1'dbgateway_get_config () >>= observe logRef "config"
  subscribeAuth logRef peers node
  forM_ (genesisExecutionPrerequisites genesis) $ \case
    GenesisContract c -> do
      void (ex "genesis contract" databaseToExecutorInterfaceV1'get_contract (0, sha256Xdr c))
      call (nodeGateway node) dbGateway1'dbgateway_get_contract (sha256Xdr c) >>= observe logRef "gateway contract"
    GenesisDeployment a _ -> void (ex "genesis deployment" databaseToExecutorInterfaceV1'get_deployment (0, a))
    GenesisAuthData a _ -> do
      call (nodeAuth node) dBAuth1'authdb_get_auth_data (0, a) >>= observe logRef "genesis auth data"
      call (nodeAuth node) dBAuth1'authdb_get_auth_data (1, a) >>= observe logRef "genesis auth data, wrong height"
      void (sc "genesis auth data via sched" dbSched1'dbsched_get_address_auth_data (0, V.singleton a))
      void (sc "auth data, wrong tip" dbSched1'dbsched_get_address_auth_data (9, V.singleton a))
  _ <- ex "missing contract" databaseToExecutorInterfaceV1'get_contract (0, BS.replicate 32 9)
  _ <- ex "missing deployment" databaseToExecutorInterfaceV1'get_deployment (0, address 9)

  -- Wrong parents, double opens.
  _ <- sc "create on wrong parent" dbSched1'dbsched_create_snapshot (42, 100, proposal)
  fundingBlock logRef peers node
  _ <- sc "create on stale parent" dbSched1'dbsched_create_snapshot (0, 101, proposal)
  _ <- sc "commit unknown" dbSched1'dbsched_commit_snapshot (555, consensusValue 2 (BS.replicate 32 0))
  _ <- sc "close unknown" dbSched1'dbsched_close_snapshot 555
  readItems logRef node 100 allKeys

  -- Block 2: one of everything.
  openBlock logRef node 100 200 proposal
  _ <- sc "create twice" dbSched1'dbsched_create_snapshot (100, 200, proposal)
  _ <- ex "db tip" databaseToExecutorInterfaceV1'get_db_tip (200, 2)
  _ <- ex "db tip, height behind" databaseToExecutorInterfaceV1'get_db_tip (200, 1)
  _ <- ex "db tip, height ahead" databaseToExecutorInterfaceV1'get_db_tip (200, 9)
  transact
    logRef
    node
    200
    1
    [ delta (dataKey 0 0) (setBytes "hello")
    , delta (dataKey 0 1) (setAdd 0 5)
    , delta (dataKey 0 2) (addInt 7)
    , delta (dataKey 0 3) (queueInsert ["b", "a", "c"])
    , delta (authKey 0) (authChange [(0, publicKey 1), (3, publicKey 2)] (Just 2))
    , delta (metadataKey 1) (StorageDelta'kDeltaTypeDeployContract (deployment 1))
    , delta (replayKey 0) (uniquifier 10 1)
    , delta (balanceKey 0) (addInt (-500))
    , delta (balanceKey 1) (addInt 500)
    ]
  -- A second transaction: sees the first's locks.
  _ <- push logRef node 200 2 [delta (dataKey 0 0) (setBytes "other")] True
  _ <- push logRef node 200 2 [delta (dataKey 0 0) (setBytes "hello"), delta (dataKey 0 2) (addInt 3)] True
  -- The third contract is too large for one row and is stored in chunks.
  _ <- commitTx logRef node 200 2 [contract 1, contract 2, bigContract]
  -- Replay protection within and across transactions.
  _ <- push logRef node 200 3 [delta (replayKey 0) (uniquifier 10 1)] True
  _ <- ex "abort" databaseToExecutorInterfaceV1'abort_transaction (200, 3)
  _ <- push logRef node 200 4 [delta (replayKey 0) (uniquifier 1 9)] True
  _ <- ex "abort" databaseToExecutorInterfaceV1'abort_transaction (200, 4)
  -- Subtransactions: push, push, pop one, push, commit.
  _ <- push logRef node 200 5 [delta (dataKey 1 0) (addInt 10)] False
  _ <- push logRef node 200 5 [delta (dataKey 1 0) (addInt 15), delta (dataKey 1 1) (setBytes "nested")] False
  _ <- ex "pop" databaseToExecutorInterfaceV1'pop_subtransactions (200, 5, 1)
  _ <- ex "pop too many" databaseToExecutorInterfaceV1'pop_subtransactions (200, 5, 9)
  _ <- push logRef node 200 5 [delta (dataKey 1 0) (addInt 11), delta (dataKey 1 2) (setBytes (BS.replicate 300 7))] True
  _ <- commitTx logRef node 200 5 []
  -- Going negative, overflowing, overdrawing.
  _ <- push logRef node 200 6 [delta (dataKey 1 3) (addInt (-1))] True
  _ <- push logRef node 200 6 [delta (dataKey 1 3) (setAdd (2 ^ (126 :: Int)) (2 ^ (126 :: Int)))] True
  _ <- push logRef node 200 6 [delta (balanceKey 2) (addInt (-(2 ^ (100 :: Int))))] True
  _ <- push logRef node 200 6 [delta (balanceKey 3) (addInt 5), delta (balanceKey 9) (addInt 5)] True
  _ <- ex "abort" databaseToExecutorInterfaceV1'abort_transaction (200, 6)
  -- Exclusive locks.
  _ <- push logRef node 200 7 [exclusive (delta (dataKey 2 0) (setBytes "mine"))] True
  _ <- push logRef node 200 8 [delta (dataKey 2 0) (setBytes "mine")] True
  _ <- commitTx logRef node 200 7 []
  _ <- push logRef node 200 8 [delta (dataKey 2 0) (setBytes "mine")] True
  _ <- ex "abort" databaseToExecutorInterfaceV1'abort_transaction (200, 8)
  _ <- push logRef node 200 9 [exclusive (delta (balanceKey 2) (addInt 1)), exclusive (delta (replayKey 2) (uniquifier 5 5))] True
  _ <- ex "abort" databaseToExecutorInterfaceV1'abort_transaction (200, 9)
  -- Reads inside the block still see the committed state.
  readItems logRef node 200 (take 8 allKeys)
  _ <- ex "concurrent queue entry" databaseToExecutorInterfaceV1'get_concurrent_retrocausal_queue_entry (200, dataKey 0 3, 0)
  _ <- ex "concurrent queue entry, past the end" databaseToExecutorInterfaceV1'get_concurrent_retrocausal_queue_entry (200, dataKey 0 3, 3)
  _ <- ex "concurrent queue entry, no lock" databaseToExecutorInterfaceV1'get_concurrent_retrocausal_queue_entry (200, dataKey 3 3, 0)
  _ <- ex "push on unknown block" databaseToExecutorInterfaceV1'try_push_new_subtransaction (999, 1, V.empty, True)
  _ <- ex "commit on unknown block" databaseToExecutorInterfaceV1'commit_transaction (999, 1, V.empty)
  finishBlock logRef peers node 200 2
  readItems logRef node 200 allKeys
  forM_ [contract 1, contract 2, bigContract] $ \c -> do
    void (ex "new contract" databaseToExecutorInterfaceV1'get_contract (200, sha256Xdr c))
    call (nodeGateway node) dbGateway1'dbgateway_get_contract (sha256Xdr c) >>= observe logRef "gateway contract"
  _ <- ex "deployment" databaseToExecutorInterfaceV1'get_deployment (200, address 1)
  _ <- ex "queue block 1" databaseToExecutorInterfaceV1'get_next_retrocausal_queue_block (200, dataKey 0 3, 1)
  _ <- ex "queue block 2" databaseToExecutorInterfaceV1'get_next_retrocausal_queue_block (200, dataKey 0 3, 2)
  call (nodeAuth node) dBAuth1'authdb_get_auth_data_batch (2, V.fromList [address 0, address 1]) >>= observe logRef "auth batch"
  call (nodeAuth node) dBAuth1'authdb_get_auth_data_batch (1, V.fromList [address 0, address 1]) >>= observe logRef "auth batch, stale"

  -- Native-token ages.
  _ <- sc "ages" dbSched1'dbsched_get_native_token_ages (V.fromList [address 0, address 1, address 9])
  let age =
        NativeTokenAge
          { address = address 0
          , num_native_tokens = V.fromList (map (word128ToXdr . fromInteger) [1, 2, 3])
          , average_ages = V.fromList [4, 5, 6]
          }
  _ <- sc "write ages" dbSched1'dbsched_write_native_token_ages (V.singleton age)
  _ <- sc "ages after write" dbSched1'dbsched_get_native_token_ages (V.fromList [address 0])

  -- Siblings: the one that commits invalidates the other.
  openBlock logRef node 200 300 proposal
  openBlock logRef node 200 301 proposal
  transact logRef node 300 1 [delta (dataKey 3 0) (setBytes "winner"), delta (dataKey 0 1) (addInt 1)]
  _ <- push logRef node 301 1 [delta (dataKey 3 0) (setBytes "loser")] True
  finishBlock logRef peers node 300 3
  _ <- push logRef node 301 2 [delta (dataKey 3 1) (setBytes "late")] True
  _ <- commitTx logRef node 301 1 []
  _ <- ex "item for stale block" databaseToExecutorInterfaceV1'get_snapshot_item (301, dataKey 3 0)
  _ <- sc "close stale" dbSched1'dbsched_close_snapshot 301
  _ <- sc "commit stale" dbSched1'dbsched_commit_snapshot (301, consensusValue 3 (BS.replicate 32 0))
  _ <- sc "abandon stale" dbSched1'dbsched_abandon_snapshot 301
  _ <- sc "abandon again" dbSched1'dbsched_abandon_snapshot 301
  _ <- sc "commit twice" dbSched1'dbsched_commit_snapshot (300, consensusValue 3 (BS.replicate 32 0))

  -- Outbound queue inserts: counted against a limit per sender and block,
  -- never stored.
  openBlock logRef node 300 350 proposal
  _ <- push logRef node 350 1 [delta (outboxKey 0) (outboundInserts 1)] False
  _ <- push logRef node 350 1 [delta (outboxKey 0) (outboundInserts 3), delta (dataKey 2 2) (addInt 5)] False
  _ <- push logRef node 350 2 [exclusive (delta (outboxKey 0) (outboundInserts 1))] False
  _ <- push logRef node 350 2 [delta (outboxKey 0) (outboundInserts 253)] False
  -- The sender's 256 for the block are taken.
  _ <- push logRef node 350 3 [delta (outboxKey 0) (outboundInserts 1)] False
  _ <- push logRef node 350 3 [delta (outboxKey 1) (outboundInserts 256)] False
  _ <- push logRef node 350 3 [delta (outboxKey 1) (outboundInserts 257)] False
  -- Dropping a savepoint gives its inserts back.
  _ <- ex "pop outbox" databaseToExecutorInterfaceV1'pop_subtransactions (350, 1, 1)
  _ <- push logRef node 350 4 [delta (outboxKey 0) (outboundInserts 2)] False
  -- A count of zero and a count that drops are not something an executor sends.
  _ <- push logRef node 350 5 [delta (outboxKey 2) (outboundInserts 0)] False
  _ <- ex "abort 5" databaseToExecutorInterfaceV1'abort_transaction (350, 5)
  _ <- push logRef node 350 6 [delta (outboxKey 2) (outboundInserts 4)] False
  _ <- push logRef node 350 6 [delta (outboxKey 2) (outboundInserts 2)] False
  _ <- ex "abort 6" databaseToExecutorInterfaceV1'abort_transaction (350, 6)
  -- Nothing can be read at the key.
  _ <- ex "outbox item" databaseToExecutorInterfaceV1'get_snapshot_item (350, outboxKey 0)
  forM_ [1, 2, 3, 4] $ \tx -> do
    _ <- push logRef node 350 tx [] True
    commitTx logRef node 350 tx []
  closed350 <- sc "close 350" dbSched1'dbsched_close_snapshot 350
  observe logRef "block of outbound inserts" closed350
  _ <- sc "abandon 350" dbSched1'dbsched_abandon_snapshot 350

  -- Deleting, replacing, consuming a queue, changing auth data.
  openBlock logRef node 300 400 BlockExecutionMode'kBlockExecutionModeValidation
  transact
    logRef
    node
    400
    1
    [ delta (dataKey 0 0) StorageDelta'kDeltaTypeDelete
    , delta (dataKey 0 1) (setBytes "was a number")
    , delta (authKey 0) (authChange [(0, Nothing), (1, publicKey 7)] Nothing)
    , delta
        (dataKey 0 3)
        ( StorageDelta'kDeltaTypeRetrocausalQueue
            RetrocausalQueueDelta
              { consume =
                  RetrocausalQueueConsume'kRcqConsume
                    RetrocausalQueueConsumeDelta
                      { past_block_consume = RetrocausalQueuePastBlockConsumeDelta {max_fully_consumed_block_number = 0, partial_consumed_number = 2}
                      , current_block_consumed = V.empty
                      }
              , insert = RetrocausalQueueInsertDelta {added_entries = V.fromList ["z"]}
              , observed_concurrent_entries = V.empty
              }
        )
    , delta (replayKey 0) (uniquifier 4 1)
    ]
  _ <- push logRef node 400 2 [delta (authKey 1) (authChange [(0, publicKey 3), (1, publicKey 3)] Nothing)] True
  _ <- ex "abort" databaseToExecutorInterfaceV1'abort_transaction (400, 2)
  _ <- push logRef node 400 3 [delta (authKey 1) (authChange [(40, publicKey 3)] Nothing)] True
  _ <- ex "abort" databaseToExecutorInterfaceV1'abort_transaction (400, 3)
  finishBlock logRef peers node 400 4
  readItems logRef node 400 allKeys
  _ <- ex "queue block 1" databaseToExecutorInterfaceV1'get_next_retrocausal_queue_block (400, dataKey 0 3, 1)
  _ <- ex "queue block 2" databaseToExecutorInterfaceV1'get_next_retrocausal_queue_block (400, dataKey 0 3, 2)

  -- A viewing snapshot reads, and cannot write.
  call (nodeExec node) databaseToExecutorInterfaceV1'open_viewing_snapshot () >>= \case
    ExpectedViewingSnapshot'kRPCNone snapshot -> do
      observe logRef "view" snapshot.tip
      let view = snapshot.viewing_block_id
      _ <- ex "item through view" databaseToExecutorInterfaceV1'get_snapshot_item (view, dataKey 0 1)
      r <- call (nodeExec node) databaseToExecutorInterfaceV1'try_push_new_subtransaction (view, 1, V.singleton (delta (dataKey 0 1) (setBytes "no")), True)
      observe logRef "push through view" r
      call (nodeExec node) databaseToExecutorInterfaceV1'abort_transaction (view, 1) >>= observe logRef "abort through view"
      call (nodeExec node) databaseToExecutorInterfaceV1'close_viewing_snapshot view >>= observe logRef "close view"
      call (nodeExec node) databaseToExecutorInterfaceV1'close_viewing_snapshot view >>= observe logRef "close view twice"
    other -> observe logRef "view" other
  call (nodeGateway node) dbGateway1'dbgateway_get_config () >>= observe logRef "config at the end"

--------------------------------------------------------------------------------
-- Random traffic

-- | SplitMix64: a small generator with a seed, so a failure reproduces.
newtype Gen = Gen (IORef Word64)

-- The state advances by a fixed step, so the starting state is the seed
-- scrambled: otherwise the stream of seed n+1 is that of seed n, one step on.
newGen :: Word64 -> IO Gen
newGen seed = Gen <$> newIORef (scramble (scramble (seed + 0x9e3779b97f4a7c15)))

scramble :: Word64 -> Word64
scramble s =
  let z1 = (s `xor` (s `shiftR` 30)) * 0xbf58476d1ce4e5b9
      z2 = (z1 `xor` (z1 `shiftR` 27)) * 0x94d049bb133111eb
   in z2 `xor` (z2 `shiftR` 31)

next :: Gen -> IO Word64
next (Gen ref) = atomicModifyIORef' ref $ \s ->
  let s' = s + 0x9e3779b97f4a7c15
   in (s', scramble s')

below :: Gen -> Int -> IO Int
below g n = (\w -> fromIntegral (w `rem` fromIntegral n)) <$> next g

pick :: Gen -> [a] -> IO a
pick g xs = (xs !!) <$> below g (length xs)

chance :: Gen -> Int -> IO Bool
chance g percent = (< percent) <$> below g 100

-- | An open transaction, as an executor would track it: per savepoint, the
-- cumulative delta of every key the transaction has touched.  A delta sent
-- for a key is always the cumulative one.
data OpenTx = OpenTx
  { txLevels :: [Map AddressAndKey StorageDelta]
  , txConsumed :: Bool
    -- ^ Whether it has consumed a uniquifier; a transaction does so once.
  }

randomTraffic :: Word64 -> Scenario
randomTraffic seed logRef peers node = do
  g <- newGen seed
  loadGenesis logRef node
  subscribeAuth logRef peers node
  fundingBlock logRef peers node
  let blocks = 5 :: Int
  tip <- newIORef (100 :: BlockID, 1 :: BlockHeight)
  forM_ [1 .. blocks] $ \b -> do
    (parent, parentHeight) <- readIORef tip
    let block = fromIntegral (b * 100) + 100 :: BlockID
        height = parentHeight + 1
    validation <- chance g 30
    openBlock logRef node parent block $
      if validation then BlockExecutionMode'kBlockExecutionModeValidation else BlockExecutionMode'kBlockExecutionModeProposal
    txs <- newIORef (M.empty :: Map TransactionID OpenTx)
    nextTx <- newIORef (1 :: TransactionID)
    -- What this block's transactions have added to each queue so far.
    queued <- newIORef (M.empty :: Map AddressAndKey [ByteString])
    steps <- (+ 30) <$> below g 40
    replicateM_ steps (step g queued block height txs nextTx)
    -- Settle what is still open.
    open <- M.keys <$> readIORef txs
    forM_ open $ \tx -> do
      commitIt <- chance g 70
      finish g block txs tx commitIt
    -- A block whose queues were consumed beyond what was inserted cannot be
    -- closed; the next block then builds on the same parent.
    committed <- tryFinishBlock logRef peers node block height
    if committed
      then writeIORef tip (block, height)
      else void (sched logRef node "abandon" dbSched1'dbsched_abandon_snapshot block)
    (now, _) <- readIORef tip
    readItems logRef node now allKeys
    forM_ [0 .. 3] $ \a ->
      forM_ [1, 2] $ \n ->
        void (exec logRef node "queue block" databaseToExecutorInterfaceV1'get_next_retrocausal_queue_block (now, dataKey a 3, n))
  where
    step g queued block height txs nextTx = do
      open <- readIORef txs
      roll <- below g 100
      if
        | M.null open || (roll < 15 && M.size open < 4) -> do
            tx <- atomicModifyIORef' nextTx (\n -> (n + 1, n))
            modifyIORef' txs (M.insert tx (OpenTx [M.empty] False))
            pushSome g queued block height txs tx False
        | roll < 60 -> pick g (M.keys open) >>= \tx -> pushSome g queued block height txs tx False
        | roll < 70 -> do
            tx <- pick g (M.keys open)
            let depth = length (txLevels (open M.! tx)) - 1
            when (depth > 0) $ do
              n <- (+ 1) <$> below g depth
              r <- exec logRef node ("pop " ++ show (block, tx)) databaseToExecutorInterfaceV1'pop_subtransactions (block, tx, fromIntegral n)
              when (r == RPCError'kRPCNone) $
                modifyIORef' txs (M.adjust (\t -> t {txLevels = drop n (txLevels t)}) tx)
        | roll < 90 -> pick g (M.keys open) >>= \tx -> finish g block txs tx True
        | otherwise -> pick g (M.keys open) >>= \tx -> finish g block txs tx False

    -- Close a transaction, by a root push and a commit, or by an abort.
    finish g block txs tx commitIt = do
      modifyIORef' txs (M.delete tx)
      if commitIt
        then do
          contracts <- chance g 20 >>= \yes -> if yes then (: []) . contract <$> below g 4 else pure []
          _ <- push logRef node block tx [] True
          void (commitTx logRef node block tx contracts)
        else void (exec logRef node ("abort " ++ show (block, tx)) databaseToExecutorInterfaceV1'abort_transaction (block, tx))
      pure ()

    -- Push a savepoint that changes a few keys.
    pushSome g queued block height txs tx root = do
      open <- readIORef txs
      case M.lookup tx open of
        Nothing -> pure ()
        Just t -> do
          let current = case txLevels t of
                (top : _) -> top
                [] -> M.empty
          count <- (+ 1) <$> below g 4
          keys <- replicateM count (randomKey g)
          (changed, consumed) <- foldM (change g queued height current) (M.empty, txConsumed t) keys
          let level = M.union changed current
          flagIt <- chance g 8
          let deltas = [(if flagIt && not (isBalance k) then exclusive else Prelude.id) (delta k d) | (k, d) <- M.toList changed]
          r <- push logRef node block tx deltas root
          case r of
            TryPushSubtransactionResult'default RPCError'kRPCNone ->
              modifyIORef' txs (M.insert tx t {txLevels = level : txLevels t, txConsumed = consumed})
            TryPushSubtransactionResult'kRPCStorageWriteFailed _ -> pure ()
            _ -> do
              -- The block or the transaction is beyond use.
              void (exec logRef node ("abort " ++ show (block, tx)) databaseToExecutorInterfaceV1'abort_transaction (block, tx))
              modifyIORef' txs (M.delete tx)
      where
        isBalance k = k.key == StorageKey'FreeNativeTokenBalance
        change gen queuedRef h held (acc, consumed) k = case k.key of
          StorageKey'OutboundQueue -> do
            -- The count is the transaction's running total: it grows, now
            -- and then by enough to meet the block's limit of 256, and
            -- rarely breaks the rule by dropping or being zero.
            let before = case M.lookup k acc of
                  Just (StorageDelta'kDeltaTypeOutboundQueueInsert n) -> n
                  _ -> case M.lookup k held of
                    Just (StorageDelta'kDeltaTypeOutboundQueueInsert n) -> n
                    _ -> 0
            step' <- pick gen [1, 1, 2, 3, 40, 120]
            broken <- chance gen 4
            let count
                  | broken = before `div` 2
                  | otherwise = before + step'
            pure (M.insert k (outboundInserts count) acc, consumed)
          StorageKey'FreeNativeTokenBalance -> do
            d <- pick gen [-2000000, -300, -1, 1, 250, 40000]
            pure (M.insert k (addInt d) acc, consumed)
          StorageKey'AuthData -> do
            slot <- fromIntegral <$> below gen 3
            pk <- pick gen [Nothing, publicKey 1, publicKey 2, publicKey 3]
            weight <- pick gen [Nothing, Just 1, Just 2]
            pure (M.insert k (authChange [(slot, pk)] weight) acc, consumed)
          StorageKey'Metadata -> do
            n <- below gen 3
            pure (M.insert k (StorageDelta'kDeltaTypeDeployContract (deployment n)) acc, consumed)
          StorageKey'ReplayCache
            | consumed -> pure (acc, consumed)
            | otherwise -> do
                expiry <- pick gen [h - 1, h, h + 1, h + 2]
                nonce <- fromIntegral <$> below gen 4
                pure (M.insert k (uniquifier expiry nonce) acc, True)
          StorageKey'ContractData kd
            -- The last key of each address is a queue, the others values.
            | BS.last kd == 3 -> do
                n <- below gen 4
                entries <- replicateM n (pick gen ["a", "b", "c", "dd"])
                -- Entries consumed or observed in the block must have been
                -- inserted in it, or the block cannot close: they are mostly
                -- drawn from what the block has inserted so far.
                earlier <- M.findWithDefault [] k <$> readIORef queuedRef
                modifyIORef' queuedRef (M.insertWith (++) k entries)
                let known = entries ++ earlier
                    someOf limit = do
                      wild <- chance gen 4
                      m <- below gen (limit + 1)
                      if
                        | wild -> replicateM m (pick gen ["a", "b", "c", "dd"])
                        | null known -> pure []
                        | otherwise -> replicateM m (pick gen known)
                plain <- chance gen 55
                queueDelta <-
                  if plain
                    then pure (queueInsert entries)
                    else do
                      full <- fromIntegral <$> below gen 3
                      partial <- fromIntegral <$> below gen 3
                      taken <- someOf 2
                      observed <- someOf 1
                      let past = RetrocausalQueuePastBlockConsumeDelta {max_fully_consumed_block_number = full, partial_consumed_number = partial}
                      status <-
                        pick
                          gen
                          [ RetrocausalQueueConsume'kRcqConsume RetrocausalQueueConsumeDelta {past_block_consume = past, current_block_consumed = V.fromList taken}
                          , RetrocausalQueueConsume'kRcqConsume RetrocausalQueueConsumeDelta {past_block_consume = past, current_block_consumed = V.empty}
                          , RetrocausalQueueConsume'kRcqReplace
                          , RetrocausalQueueConsume'kRcqReplaceConsume (V.fromList taken)
                          ]
                      pure . StorageDelta'kDeltaTypeRetrocausalQueue $
                        RetrocausalQueueDelta
                          { consume = status
                          , insert = RetrocausalQueueInsertDelta {added_entries = V.fromList entries}
                          , observed_concurrent_entries = V.fromList observed
                          }
                pure (M.insert k queueDelta acc, consumed)
            | otherwise -> do
                kind <- below gen 100
                d <-
                  if
                    | kind < 35 -> setBytes <$> pick gen ["x", "yy", BS.replicate 50 1, ""]
                    | kind < 70 -> addInt <$> pick gen [-5, -1, 1, 2, 30]
                    | kind < 85 -> setAdd <$> pick gen [0, 1, 2, 30] <*> pick gen [-1, 1, 4]
                    | otherwise -> pure StorageDelta'kDeltaTypeDelete
                pure (M.insert k d acc, consumed)

    randomKey g = do
      a <- below g 4
      kind <- below g 100
      if
        | kind < 55 -> dataKey a <$> below g 4
        | kind < 75 -> pure (balanceKey a)
        | kind < 83 -> pure (authKey a)
        | kind < 89 -> pure (metadataKey a)
        | kind < 94 -> pure (outboxKey a)
        | otherwise -> pure (replayKey a)

--------------------------------------------------------------------------------
-- Opening each other's databases

-- Each implementation builds a small chain; then each is restarted on the
-- directory the other wrote, must recover the same tip and state, and must
-- extend the chain to the same result.
crossOpen :: FilePath -> FilePath -> Assertion
crossOpen cxx hs =
  withTempDir "hogdb-cross-cxx" $ \cxxDir -> withTempDir "hogdb-cross-hs" $ \hsDir -> do
    let build logRef peers node = do
          loadGenesis logRef node
          subscribeAuth logRef peers node
          fundingBlock logRef peers node
          openBlock logRef node 100 200 BlockExecutionMode'kBlockExecutionModeProposal
          transact
            logRef
            node
            200
            1
            [ delta (dataKey 0 0) (setBytes "kept")
            , delta (dataKey 0 1) (addInt 9)
            , delta (dataKey 0 3) (queueInsert ["q1", "q2"])
            , delta (authKey 0) (authChange [(0, publicKey 1)] (Just 1))
            , delta (replayKey 0) (uniquifier 20 3)
            ]
          _ <- commitTx logRef node 200 2 [contract 3]
          finishBlock logRef peers node 200 2
        extend logRef peers node = do
          subscribeAuth logRef peers node
          _ <- sched logRef node "recovered tip" dbSched1'dbsched_get_tip ()
          readItems logRef node 200 allKeys
          openBlock logRef node 200 300 BlockExecutionMode'kBlockExecutionModeProposal
          transact
            logRef
            node
            300
            1
            [ delta (dataKey 0 0) StorageDelta'kDeltaTypeDelete
            , delta (dataKey 0 1) (addInt 1)
            , delta (dataKey 1 1) (setBytes "after restart")
            , delta (replayKey 0) (uniquifier 20 4)
            ]
          finishBlock logRef peers node 300 3
          readItems logRef node 300 allKeys
        on impl bin dir scenario = withFakePeers $ \peers ->
          withNode impl bin dir (Just (coordinatorAddress peers)) [] $ \node -> do
            logRef <- newIORef []
            () <- scenario logRef peers node
            reverse <$> readIORef logRef
    builtByCxx <- on Cxx cxx cxxDir build
    builtByHs <- on Haskell hs hsDir build
    assertSameLog builtByCxx builtByHs
    -- Swap the directories.
    hsOnCxx <- on Haskell hs cxxDir extend
    cxxOnHs <- on Cxx cxx hsDir extend
    assertSameLog cxxOnHs hsOnCxx
    -- And once more, each on what the other just extended.
    let recovered logRef _ node = do
          _ <- sched logRef node "recovered tip" dbSched1'dbsched_get_tip ()
          readItems logRef node 300 allKeys
    again1 <- on Cxx cxx cxxDir recovered
    again2 <- on Haskell hs hsDir recovered
    assertSameLog again1 again2

-- Both build the same three blocks, are stopped, and are restarted with
-- @--recover-to-height 1@: each must come back at block 1 and serve it.
recoverToEarlierHeight :: FilePath -> FilePath -> Assertion
recoverToEarlierHeight cxx hs = do
  logs <- forM [(Cxx, cxx), (Haskell, hs)] $ \(impl, bin) ->
    withTempDir "hogdb-recover" $ \dir -> withFakePeers $ \peers -> do
      logRef <- newIORef []
      withNode impl bin dir (Just (coordinatorAddress peers)) [] $ \node -> do
        loadGenesis logRef node
        subscribeAuth logRef peers node
        fundingBlock logRef peers node
        forM_ [(100, 200, 2), (200, 300, 3)] $ \(parent, block, height) -> do
          openBlock logRef node parent block BlockExecutionMode'kBlockExecutionModeProposal
          transact logRef node block 1 [delta (dataKey 0 0) (setBytes (BC.pack (show block))), delta (dataKey 0 1) (addInt 1)]
          finishBlock logRef peers node block height
      withNode impl bin dir (Just (coordinatorAddress peers)) ["--recover-to-height", "1"] $ \node -> do
        _ <- sched logRef node "tip after recovery" dbSched1'dbsched_get_tip ()
        readItems logRef node 100 allKeys
        -- The chain continues from the recovered block.
        openBlock logRef node 100 201 BlockExecutionMode'kBlockExecutionModeProposal
        transact logRef node 201 1 [delta (dataKey 0 0) (setBytes "second history")]
        closed <- sched logRef node "close" dbSched1'dbsched_close_snapshot 201
        observe logRef "closed" closed
      reverse <$> readIORef logRef
  case logs of
    [cxxLog, hsLog] -> assertSameLog cxxLog hsLog
    _ -> assertFailure "two logs expected"

-- Several executor connections push and commit transactions at once.  Every
-- change is one that commutes with the others (additions to shared counters
-- and balances, queue inserts, writes to keys of their own), so each must be
-- accepted whatever the interleaving, and the block must end in the same
-- state, with the same hash, on both servers.
concurrentExecutors :: Scenario
concurrentExecutors logRef peers node = do
  loadGenesis logRef node
  subscribeAuth logRef peers node
  fundingBlock logRef peers node
  forM_ [(100, 200, 2), (200, 300, 3)] $ \(parent, block, height) -> do
    openBlock logRef node parent block BlockExecutionMode'kBlockExecutionModeProposal
    let workers = 8 :: Int
        perWorker = 120 :: Int
    results <- inParallel [worker block w perWorker | w <- [0 .. workers - 1]]
    observe logRef "accepted" (length (filter Prelude.id (concat results)), workers * perWorker)
    finishBlock logRef peers node block height
    readItems logRef node block allKeys
    forM_ [0 .. 3] $ \a ->
      forM_ [1 .. 3] $ \n ->
        void (exec logRef node "queue block" databaseToExecutorInterfaceV1'get_next_retrocausal_queue_block (block, dataKey a 3, n))
  where
    worker = commutingWorker node

-- One executor connection's share of commuting transactions in a block; the
-- result says, per transaction, whether every step was accepted.
commutingWorker :: Node -> BlockID -> Int -> Int -> IO [Bool]
commutingWorker node block w count =
  bracket (connectExec node) closeStream $ \stream ->
    forM [0 .. count - 1] $ \i -> do
      let tx = fromIntegral (w * 100000 + i + 1) :: TransactionID
          own = AddressAndKey {address = address (w `mod` 4), key = StorageKey'ContractData (BS.pack (replicate 28 0x0c ++ [fromIntegral w, fromIntegral (i `div` 256), fromIntegral i, fromIntegral (block `div` 100)]))}
          first =
            [ delta (dataKey (i `mod` 4) 1) (addInt (fromIntegral w + 1))
            , delta (balanceKey (w `mod` 4)) (addInt (-7))
            , delta (balanceKey ((w + 1) `mod` 4)) (addInt 7)
            ]
          second =
            [ delta (dataKey ((w + i) `mod` 4) 3) (queueInsert [BC.pack (show (block, w, i))])
            , delta own (setBytes (BC.pack (show tx)))
            ]
      let step what = timed (nodeName node ++ " worker " ++ show w ++ " tx " ++ show tx ++ " " ++ what)
      r1 <- step "push 1" $ call stream databaseToExecutorInterfaceV1'try_push_new_subtransaction (block, tx, V.fromList first, False)
      r2 <- step "push 2" $ call stream databaseToExecutorInterfaceV1'try_push_new_subtransaction (block, tx, V.fromList second, False)
      -- A third of the transactions drop their second savepoint again.
      r3 <-
        if i `mod` 3 == 0
          then step "pop" $ call stream databaseToExecutorInterfaceV1'pop_subtransactions (block, tx, 1)
          else pure RPCError'kRPCNone
      r4 <- step "root push" $ call stream databaseToExecutorInterfaceV1'try_push_new_subtransaction (block, tx, V.empty, True)
      r5 <- step "commit" $ call stream databaseToExecutorInterfaceV1'commit_transaction (block, tx, V.empty)
      let pushed r = r == TryPushSubtransactionResult'default RPCError'kRPCNone
      pure (pushed r1 && pushed r2 && r3 == RPCError'kRPCNone && pushed r4 && r5 == RPCError'kRPCNone)

-- Run actions on threads of their own and collect their results in order.
inParallel :: [IO a] -> IO [a]
inParallel actions = do
  slots <- forM actions $ \act -> do
    slot <- newEmptyMVar
    _ <- forkIO (try act >>= putMVar slot)
    pure slot
  forM slots $ \slot -> takeMVar slot >>= either (\(e :: SomeException) -> throwIO e) pure

-- Not a test: the time each server takes for the same block of commuting
-- transactions, from @workers@ connections at once.
benchmark :: FilePath -> FilePath -> Int -> Int -> IO ()
benchmark cxx hs workers count =
  forM_ [(Cxx, cxx), (Haskell, hs)] $ \(impl, bin) ->
    withTempDir "hogdb-bench" $ \dir -> withFakePeers $ \peers ->
      withNode impl bin dir (Just (coordinatorAddress peers)) [] $ \node -> do
        logRef <- newIORef []
        loadGenesis logRef node
        subscribeAuth logRef peers node
        fundingBlock logRef peers node
        openBlock logRef node 100 200 BlockExecutionMode'kBlockExecutionModeProposal
        t0 <- getMonotonicTime
        results <- inParallel [commutingWorker node 200 w count | w <- [0 .. workers - 1]]
        t1 <- getMonotonicTime
        finishBlock logRef peers node 200 2
        t2 <- getMonotonicTime
        let accepted = length (filter Prelude.id (concat results))
            total = workers * count
            perSecond = fromIntegral total / (t1 - t0) :: Double
        putStrLn $
          show impl ++ ": " ++ show total ++ " transactions in " ++ showSeconds (t1 - t0)
            ++ " (" ++ show (round perSecond :: Int) ++ "/s, 4 or 5 RPCs each; " ++ show accepted
            ++ " accepted in full, the rest refused once the block's queues are full); close and commit "
            ++ showSeconds (t2 - t1)
  where
    showSeconds t = show (fromIntegral (round (t * 1000) :: Int) / 1000 :: Double) ++ " s"

-- Calls whose arguments are arbitrary bytes, to every procedure number of the
-- executor, scheduler and gateway programs.  The two servers must judge each
-- the same way: refuse the same ones as garbage or unknown, and give the same
-- answer to those that happen to decode, whatever they then do to the
-- database.
arbitraryCalls :: Word64 -> Scenario
arbitraryCalls seed logRef peers node = do
  g <- newGen seed
  loadGenesis logRef node
  subscribeAuth logRef peers node
  fundingBlock logRef peers node
  openBlock logRef node 100 200 BlockExecutionMode'kBlockExecutionModeProposal
  transact logRef node 200 1 [delta (dataKey 0 0) (setBytes "kept"), delta (dataKey 1 3) (queueInsert ["a", "b"])]
  streams <- newIORef (M.empty :: Map String Stream)
  alive <- newIORef True
  let programs =
        [ ("exec", databaseToExecutorInterfaceV1'get_contract.procProgram, databaseToExecutorInterfaceV1'get_contract.procVersion)
        , ("mempool", dbSched1'dbsched_null.procProgram, dbSched1'dbsched_null.procVersion)
        , ("gateway", dbGateway1'dbgateway_get_items.procProgram, dbGateway1'dbgateway_get_items.procVersion)
        ]
      word = do
        kind <- below g 100
        if
          | kind < 55 -> fromIntegral <$> below g 4
          | kind < 70 -> pick g [100, 200, 300]
          | kind < 80 -> pure 0xffffffff
          | kind < 90 -> pick g [0xa0a0a0a0, 0x0b0b0b0b, 32, 31]
          | otherwise -> (fromIntegral :: Word64 -> Word32) <$> next g
  replicateM_ 500 $ do
    running <- readIORef alive
    when running $ do
      (name, prog, vers) <- pick g programs
      number <- fromIntegral <$> below g 26
      count <- below g 14
      args <- BL.toStrict . B.toLazyByteString . mconcat . map B.word32BE <$> replicateM count word
      let label = "raw " ++ name ++ " #" ++ show number ++ " " ++ encodeHex args
          raw = Procedure prog vers number "raw" "raw" B.byteString (failGet "raw") B.byteString getRemaining
      open <- M.lookup name <$> readIORef streams
      connection <- case open of
        Just stream -> pure (Just stream)
        Nothing ->
          try (connectPort node name) >>= \case
            Right stream -> Just stream <$ modifyIORef' streams (M.insert name stream)
            Left (_ :: SomeException) -> pure Nothing
      case connection of
        -- The server is gone (a refused invariant ends the process).
        Nothing -> observe logRef label ("unreachable" :: String) >> writeIORef alive False
        Just stream -> do
          answer <- timed (nodeName node ++ " " ++ label) (try (timeout 5000000 (call stream raw args)))
          let dropStream = modifyIORef' streams (M.delete name) >> closeStream stream
          described <- case answer of
            Right (Just bytes) -> pure ("ok " ++ encodeHex bytes)
            Right Nothing -> "no answer" <$ dropStream
            Left (RpcCallFailed _ msg) -> pure (showStat msg)
            Left (RpcConnectionClosed _) -> "closed" <$ dropStream
            Left (RpcBadReply _ _) -> pure "bad reply"
            Left (RpcMessageTooLarge {}) -> pure "too large"
          observe logRef label described
  -- What is left of the database afterwards.
  running <- readIORef alive
  when running $ do
    _ <- sched logRef node "tip" dbSched1'dbsched_get_tip ()
    closed <- sched logRef node "close" dbSched1'dbsched_close_snapshot 200
    observe logRef "closed" closed
    call (nodeGateway node) dbGateway1'dbgateway_get_items (V.fromList allKeys) >>= observe logRef "gateway items"
