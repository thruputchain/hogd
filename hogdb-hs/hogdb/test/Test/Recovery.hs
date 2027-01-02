-- | What a context and the DAO make of a database on reopening it
-- (@hog_db/recovery_tests.cc@): state that was committed survives, and rows
-- no honest history could have written are rejected as corruption.
module Test.Recovery (tests) where

import Control.Monad
import Data.Bits (shiftL)
import Data.ByteString qualified as BS
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Protocol
import Hogdb.AuthSubscriptions (kMaxKeyChangesPerChunk, newAuthSubscriptions)
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.ChangeSet (emptyDbHash)
import Hogdb.Dao (Dao)
import Hogdb.Dao qualified as Dao
import Hogdb.InvokeTx qualified as Tx
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.RpcContext
import Hogdb.Status
import Hogdb.StorageCost qualified as Cost
import Hogdb.Store
import Hogdb.Types
import Hogdb.XdrUtil
import Ramdb qualified
import Test.LockSupport (expectCode, expectPanic, expectRight)
import Test.RpcSupport
import Test.TempDao
import Test.Tasty
import Test.Tasty.HUnit

-- | The state hash of an empty database: all zeroes.
zeroLongHash :: StorageLongHash
zeroLongHash = BS.replicate (BS.length emptyDbHash) 0

-- | The address that is zero but for its first byte.
addressTagged :: Word8 -> Address
addressTagged tag = mkAddress (BS.cons tag (BS.replicate 31 0))

-- | The contract data key of an address whose first byte is a tag.
dataItemKey :: Address -> Word8 -> ItemKey
dataItemKey address tag = mkContractDataKey address (BS.cons tag (BS.replicate 31 0))

-- | The queue every queue case uses.
rcqKey :: ItemKey
rcqKey = dataItemKey (addressTagged 7) 42

-- | Make what a database holds durable, as the C++ @dao.commit()@.
syncDao :: HasCallStack => Dao -> IO ()
syncDao dao = void (expectRight (Dao.commit dao))

-- | Write to a database in a directory, sync it and close it; then reopen
-- it for the action.
writeThenReopen :: (Dao -> IO ()) -> (Dao -> IO a) -> IO a
writeThenReopen write act = withTempDir $ \dir -> do
  withDaoAt dir (\dao -> write dao >> syncDao dao)
  withDaoAt dir act

insertOne :: RetrocausalQueueDelta
insertOne =
  RetrocausalQueueDelta
    { consume = RetrocausalQueueConsume'kRcqNoConsume
    , insert = RetrocausalQueueInsertDelta {added_entries = V.singleton (BS.singleton 1)}
    , observed_concurrent_entries = V.empty
    }

metadata :: Word64 -> Word64 -> Word64 -> Word64 -> RetrocausalQueueMetadata
metadata live maxLive fullyConsumed partial =
  RetrocausalQueueMetadata
    { consume_state =
        RetrocausalQueuePastBlockConsumeDelta
          { max_fully_consumed_block_number = fullyConsumed
          , partial_consumed_number = partial
          }
    , max_live_block_num = maxLive
    , live_entries = live
    }

tests :: TestTree
tests =
  testGroup
    "recovery"
    [ testGroup
        "RecoveryTests"
        [ testCase "RPCContextAcceptsMissingDbTipAsFresh" acceptsMissingDbTipAsFresh
        , testCase "RPCContextRejectsNonNotFoundDbTipError" rejectsNonNotFoundDbTipError
        , testCase "RPCContextRejectsRecoveredNonCanonicalNetworkConfig" rejectsNonCanonicalNetworkConfig
        , testCase "SnapshotStalenessTracksScalarCommittedTip" snapshotStalenessTracksCommittedTip
        , testCase "RecoveryVaryingItems" recoveryVaryingItems
        , testCase "RCQInsertRejectedAtMaxLiveEntries" $
            expectCode EConflict (insertIntoRecoveredRcq Dao.kMaxRetrocausalQueueLiveEntries)
        , testCase "RCQInsertAdmittedJustBelowMaxLiveEntries" $
            void (expectRight (insertIntoRecoveredRcq (Dao.kMaxRetrocausalQueueLiveEntries - 1)))
        , testCase "RecoveredConsistentRCQMetadataAcceptedOnLoad" $ do
            recovered <- expectRight (reopenAndReadRcqMetadata (metadata 5 3 1 2))
            recovered.live_entries @?= 5
            recovered.max_live_block_num @?= 3
        , testCase "RecoveredOverCapRCQLiveEntriesRejectedOnLoad" $
            expectCode ECorruption (reopenAndReadRcqMetadata (metadata (1 `shiftL` 63) 0 0 0))
        , testCase "RecoveredInvertedRCQHeadTailRejectedOnLoad" $
            expectCode ECorruption (reopenAndReadRcqMetadata (metadata 1 0 1 0))
        , testCase "RecoveredMaxRCQTailRejectedOnLoad" $
            expectCode ECorruption (reopenAndReadRcqMetadata (metadata 1 maxBound 1 0))
        , testCase "RecoveredDanglingRCQPartialCursorRejectedOnLoad" $
            expectCode ECorruption (reopenAndReadRcqMetadata (metadata 1 1 1 1))
        , testCase "RecoveredConsistentRCQBlockAcceptedOnLoad" $ do
            recovered <- expectRight (reopenAndReadRcqBlock (queueBlock 1 1) 1)
            V.length recovered.entries @?= 1
        , testCase "RecoveredMisfiledRCQBlockRejectedOnLoad" $
            expectCode ECorruption (reopenAndReadRcqBlock (queueBlock 2 1) 1)
        , testCase "RecoveredEmptyRCQBlockRejectedOnLoad" $
            expectCode ECorruption (reopenAndReadRcqBlock (queueBlock 1 0) 1)
        , testCase "RecoveredOversizedRCQBlockRejectedOnLoad" $
            expectCode ECorruption (reopenAndReadRcqBlock (queueBlock 1 (kRetrocausalQueueBlockEntriesMaxLen + 1)) 1)
        , testCase "RecoveredKnownContractTypeAcceptedOnLoad" $ do
            recovered <- expectRight (reopenAndReadAddressMetadata ContractType'kRv32)
            recovered.contract_type @?= ContractType'kRv32
        , testCase "RecoveredUnknownContractTypeRejectedOnLoad" $
            expectCode ECorruption (reopenAndReadAddressMetadata (ContractType 0))
        , testCase "RecoveredCorruptRCQMetadataDiesOnFirstTouch" corruptRcqMetadataDiesOnFirstTouch
        , testCase "DefaultWalletPersistsAcrossReopen" defaultWalletPersistsAcrossReopen
        , testCase "RecoveredMaxBlockHeightRejectsSnapshotCreation" maxBlockHeightRejectsSnapshotCreation
        ]
    ]

acceptsMissingDbTipAsFresh :: Assertion
acceptsMissingDbTipAsFresh = withContext (const (pure ())) $ \ctx -> do
  tip <- getTip ctx
  hasCommittedTip tip @?= False
  tip.storage_long_hash @?= zeroLongHash

-- A tip row that cannot be read, for any reason but its absence, stops the
-- context from being built.
rejectsNonNotFoundDbTipError :: Assertion
rejectsNonNotFoundDbTipError = withDao $ \dao -> do
  let wrongType = 1
  Ramdb.put (storeDatabase (Dao.daoStore dao)) "<DBTIP" wrongType (BS.singleton 0)
    >>= either (\e -> assertFailure ("put failed: " ++ Ramdb.dbCodeMessage e)) pure
  expectCode ETypeMismatch (Dao.readDbTip dao)
  expectPanic (newRpcContext dao Nothing)

-- A corrupt tip row can carry a noncanonical network config.  Recovery must
-- fail loudly, with a clear message, rather than trip over it deep inside
-- the parameter code.
rejectsNonCanonicalNetworkConfig :: Assertion
rejectsNonCanonicalNetworkConfig = writeThenReopen write $ \dao ->
  expectPanicWith "network config is not canonical" (newRpcContext dao Nothing)
  where
    write dao = do
      fullHash <- Dao.computeFullDbHash dao
      let config = NetworkConfigV0 {params = V.singleton (Params.makeParam ConfigParamID'kConfigParamMaxCrossInvokeDepth 256)}
          tip = set @"storage_long_hash" fullHash (set @"network_config" (NetworkConfig'0 config) def_DbTip)
      Params.isCanonical config @?= False
      void (expectRight (Dao.writeDbTip dao tip))

snapshotStalenessTracksCommittedTip :: Assertion
snapshotStalenessTracksCommittedTip = withTempDir $ \dir -> do
  let installedBlock = 16
      firstBlock = 17
      secondBlock = 18
  withContextAt dir $ \ctx -> do
    isSnapshotReadStale ctx firstBlock >>= (@?= True)

    setTip ctx (set @"id" installedBlock (tipAtHeight 0))
    isSnapshotReadStale ctx installedBlock >>= (@?= False)
    isSnapshotReadStale ctx firstBlock >>= (@?= True)

    commitTip ctx firstBlock 1
    isSnapshotReadStale ctx firstBlock >>= (@?= False)

    commitTip ctx secondBlock 2
    isSnapshotReadStale ctx firstBlock >>= (@?= True)
    isSnapshotReadStale ctx secondBlock >>= (@?= False)
    syncDao (getDao ctx)

  withContextAt dir $ \recovered -> do
    isSnapshotReadStale recovered firstBlock >>= (@?= True)
    isSnapshotReadStale recovered secondBlock >>= (@?= False)
    getTip recovered >>= isCommittedReadStale recovered >>= (@?= False)

recoveryVaryingItems :: Assertion
recoveryVaryingItems = withTempDir $ \dir -> do
  let zero = addressTagged 0
      model =
        Cost.fromXdr
          . set @"base_data_item_cost" 12000
          . set @"bytestring_cost_per_byte" 10
          . set @"base_contract_deployment_cost" 12000
          . set @"contract_deployment_cost_per_byte" 10
          $ def_StorageCostModelXdr
  (dbHash, initialTip) <- withDaoAt dir $ \dao -> do
    Dao.computeFullDbHash dao >>= (@?= zeroLongHash)

    -- An item that is not in the state hash.
    let age =
          NativeTokenAge
            { address = addressBytes zero
            , num_native_tokens = V.replicate 3 (word128ToXdr 0)
            , average_ages = V.replicate 3 4
            }
    void (expectRight (Dao.writeAddressAverageNativeTokenAge dao age))

    ctx <- newRpcContext dao Nothing
    initializeCostModel ctx model
    void (expectRight (Dao.writeCostModel dao model))
    void (expectRight (openBlockTx ctx 1 BlockExecutionMode'kBlockExecutionModeProposal))

    -- Items that are in the state hash.
    itx <- getInvokeTx ctx 1 1 >>= maybe (assertFailure "the transaction does not exist") pure
    void (Tx.createSavepoint itx)
    let funding = Cost.nnintCost model + Cost.bytestringCost model 6 + Cost.balanceCost model
    void (expectRight (Tx.requestNNInt128Add itx (makeAddressBalanceItemKey zero) funding noFlags))
    void (expectRight (Tx.requestNNInt128Add itx (dataItemKey zero 0) 10 noFlags))
    -- The C++ passes the string literal's whole array, terminator included.
    void (expectRight (Tx.requestBytes itx (dataItemKey zero 1) "hello\0" noFlags))
    expectSynced itx
    void (expectRight (Tx.commit itx))
    closeInvokeTx ctx 1 1 itx

    arc <- getBlockTx ctx 1 False >>= maybe (assertFailure "the block does not exist") pure
    -- Closing stages the changes and computes the hash; it comes before
    -- the commit.
    tip <- getTip ctx
    dbHash <- expectRight (BlockTx.close (arcBlock arc) tip.storage_long_hash)
    void (expectRight (BlockTx.commit (arcBlock arc)))
    void (expectRight (updateDbTip ctx 1 (tipAtHeight 1).value dbHash))
    initiateShutdown arc >>= (@?= True)
    removeShutdownBlockTx ctx 1

    -- Commit to disk.
    lsn <- expectRight (Dao.commit dao)
    lsn @?= 1

    initialTip <- getTip ctx
    Dao.computeFullDbHash dao >>= (@?= dbHash)
    closeRpcContext ctx
    pure (dbHash, initialTip)

  -- Now reload the database.
  withDaoAt dir $ \dao -> do
    Dao.computeFullDbHash dao >>= (@?= dbHash)
    initialTip.storage_long_hash @?= dbHash
    expectRight (Dao.readAddressBalance dao zero) >>= (@?= 0)
    void (expectRight (Dao.readCostModel dao))

-- The harness of the insert-admission boundary cases: persists a queue
-- whose committed size is a given number of live entries, reopens the
-- database, and issues a single-entry insert against the recovered queue.
-- Returns the result of the insert request, committing the transaction (and
-- block) when it is admitted.
insertIntoRecoveredRcq :: HasCallStack => Word64 -> IO (HogDbStatus ())
insertIntoRecoveredRcq liveEntries = writeThenReopen write $ \dao -> do
  -- The value is within the valid domain and survives recovery.
  recovered <- expectRight (Dao.readRetrocausalQueueMetadata dao rcqKey)
  recovered.live_entries @?= liveEntries

  subs <- newAuthSubscriptions kMaxKeyChangesPerChunk
  withWorker subs $ \worker -> do
    block <- directBlock dao Cost.defaultCostModel worker 1
    tx <- Tx.newInvokeTx block
    void (Tx.createSavepoint tx)
    Tx.requestRetrocausalQueue tx rcqKey insertOne noFlags >>= \case
      Left e -> do
        Tx.lastConflictReason tx >>= (@?= Just DbConflictCode'CapacityExceeded)
        Tx.rollbackToSavepoint tx 0
        pure (Left e)
      Right () -> do
        -- Admitted: drive the change through commit accounting and block
        -- staging, which exercises the signed cost arithmetic at the
        -- boundary.
        expectSynced tx
        void (expectRight (Tx.commit tx))
        void (expectRight (BlockTx.close block emptyDbHash))
        void (expectRight (BlockTx.commit block))
        updated <- expectRight (Dao.readRetrocausalQueueMetadata dao rcqKey)
        updated.live_entries @?= liveEntries + 1
        pure (Right ())
  where
    write dao = do
      -- Enough to cover the storage reservation of a maximal queue.
      void (expectRight (Dao.writeAddressBalance dao (itemKeyAddress rcqKey) (2 ^ (70 :: Int))))
      void (expectRight (Dao.writeRetrocausalQueueMetadata dao rcqKey (metadata liveEntries 0 0 0)))

-- Persists queue metadata, reopens the database, and returns what the DAO
-- makes of the recovered row.
reopenAndReadRcqMetadata :: RetrocausalQueueMetadata -> IO (HogDbStatus RetrocausalQueueMetadata)
reopenAndReadRcqMetadata meta =
  writeThenReopen
    (\dao -> void (expectRight (Dao.writeRetrocausalQueueMetadata dao rcqKey meta)))
    (\dao -> Dao.readRetrocausalQueueMetadata dao rcqKey)

-- | A queue block claiming a number, holding that many one-byte entries.
queueBlock :: Word64 -> Int -> RetrocausalQueueBlock
queueBlock number entries = RetrocausalQueueBlock {entries = V.replicate entries (BS.singleton 1), block_number = number}

-- Persists a block under the row key of a block number, reopens the
-- database, and returns what the DAO makes of the recovered row when asked
-- for that number.
reopenAndReadRcqBlock :: RetrocausalQueueBlock -> Word64 -> IO (HogDbStatus RetrocausalQueueBlock)
reopenAndReadRcqBlock block storedAs =
  writeThenReopen
    ( \dao ->
        Ramdb.put (storeDatabase (Dao.daoStore dao)) (makeRetrocausalQueueBlockKey rcqKey storedAs) 0 (encode block)
          >>= either (\e -> assertFailure ("put failed: " ++ Ramdb.dbCodeMessage e)) pure
    )
    (\dao -> Dao.readRetrocausalQueueBlock dao rcqKey storedAs)

-- Persists a deployment of a contract type as the metadata of an address,
-- reopens the database, and returns what the DAO makes of the recovered
-- row.  An enum decodes as any integer, so a type outside the enum parses;
-- the DAO must reject it.
reopenAndReadAddressMetadata :: ContractType -> IO (HogDbStatus DeployedContractHash)
reopenAndReadAddressMetadata contractType =
  writeThenReopen
    (\dao -> void (expectRight (Dao.writeAddressMetadata dao address deployment)))
    (\dao -> Dao.readAddressMetadata dao address)
  where
    address = addressTagged 7
    deployment = DeployedContractHash {hash = zeroHash, contract_size = 10, contract_type = contractType}

-- First touch prices the key through the DAO; corrupt state stops the
-- process there, with the key in the message.
corruptRcqMetadataDiesOnFirstTouch :: Assertion
corruptRcqMetadataDiesOnFirstTouch = writeThenReopen write $ \dao -> do
  subs <- newAuthSubscriptions kMaxKeyChangesPerChunk
  withWorker subs $ \worker -> do
    block <- directBlock dao Cost.defaultCostModel worker 1
    tx <- Tx.newInvokeTx block
    void (Tx.createSavepoint tx)
    expectPanicWith "corrupt persisted state under key" (Tx.requestRetrocausalQueue tx rcqKey insertOne noFlags)
  where
    write dao = do
      void (expectRight (Dao.writeAddressBalance dao (itemKeyAddress rcqKey) (2 ^ (40 :: Int))))
      void (expectRight (Dao.writeRetrocausalQueueMetadata dao rcqKey (metadata 1 0 1 0)))

defaultWalletPersistsAcrossReopen :: Assertion
defaultWalletPersistsAcrossReopen = withTempDir $ \dir -> do
  let wallet = DeployedContractHash {hash = BS.replicate 32 0xCD, contract_size = 0, contract_type = ContractType'kNative}
  withContextAt dir $ \ctx -> do
    -- Genesis-order operations: install the config, then commit the tip.
    -- Advancing the tip only replaces the id, the value and the hash, so
    -- the wallet must survive it.
    setDefaultWallet ctx wallet
    commitTip ctx 21 0
    getTip ctx >>= \tip -> tip.default_wallet.hash @?= wallet.hash
    syncDao (getDao ctx)

  withContextAt dir $ \recovered -> do
    tip <- getTip recovered
    tip.default_wallet.hash @?= wallet.hash
    tip.default_wallet.contract_type @?= ContractType'kNative

-- A recovered tip row can carry the maximum height while keeping the
-- genuine id and state hash: the row is outside the state hash and its
-- height is not bounded on load.  Opening the successor block must fail
-- cleanly rather than overflow the height, and must not insert the block.
maxBlockHeightRejectsSnapshotCreation :: Assertion
maxBlockHeightRejectsSnapshotCreation = writeThenReopen write $ \dao -> do
  ctx <- newRpcContext dao Nothing
  tip <- getTip ctx
  tip.id @?= parentBlock
  tip.value.proposal_header.block_height @?= maxBound

  openBlockTx ctx freshBlock BlockExecutionMode'kBlockExecutionModeProposal >>= \case
    Left e -> e @?= EOverflow
    Right _ -> assertFailure "the successor of the maximum height was opened"
  getBlockTx ctx freshBlock False >>= \found -> assertBool "the fresh block was not inserted" (maybe True (const False) found)
  closeRpcContext ctx
  where
    parentBlock = 42
    freshBlock = 43
    write dao = do
      fullHash <- Dao.computeFullDbHash dao
      let tip = set @"id" parentBlock (set @"storage_long_hash" fullHash (tipAtHeight maxBound))
      void (expectRight (Dao.writeDbTip dao tip))
