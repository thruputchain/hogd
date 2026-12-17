-- | The executor-facing RPC service (@hog_db/rpc_from_exec_test.cc@): what a
-- failed push reports and leaves behind, and that what the database stores
-- reaches the executor intact.
--
-- The C++ file answers a failed push differently in debug and release
-- builds; each such case runs here once as either build.
module Test.Rpc.Exec (tests) where

import Control.Monad
import Data.ByteString qualified as BS
import Data.List (sort)
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Base.Bytes (putBE32)
import Hogd.Base.Int128
import Hogd.Protocol
import Hogdb.Dao qualified as Dao
import Hogdb.InvokeTx qualified as Tx
import Hogdb.Rpc.Exec
import Hogdb.RpcContext
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Hogdb.XdrUtil
import Test.LockSupport (expectRight)
import Test.RpcSupport
import Test.Tasty
import Test.Tasty.HUnit
import X23.Rpc (Service)

--------------------------------------------------------------------------------
-- Fixture

data Fixture = Fixture
  { ctx :: RpcContext
  , exec :: Service
  }

-- | The funded address of the fixture: bytes 1, 2, 3, ...
addr :: ContractAddress
addr = sequentialAddress 1

-- A context over a database in which 'addr' holds a balance, with block 1
-- open as a proposal.
withFixture :: (Fixture -> IO a) -> IO a
withFixture act = withContext seed $ \c -> do
  stockContext c
  void (expectRight (openBlockTx c 1 BlockExecutionMode'kBlockExecutionModeProposal))
  act (Fixture c (executorService c))
  where
    seed dao = void (expectRight (Dao.writeAddressBalance dao (mkAddress addr) 1000000000))

bytesDelta :: AddressAndKey -> Word8 -> FlaggedStorageDelta
bytesDelta addrkey byte =
  FlaggedStorageDelta {addrkey = addrkey, delta = StorageDelta'kDeltaTypeBytestringSet (BS.singleton byte), flags = noFlags}

balanceDelta :: ContractAddress -> Int128 -> FlaggedStorageDelta
balanceDelta address amount =
  FlaggedStorageDelta
    { addrkey = balanceQuery address
    , delta = StorageDelta'kDeltaTypeNonnegativeIntAdd (int128ToXdr amount)
    , flags = noFlags
    }

-- Requests to consume a uniquifier for an address.  The request itself
-- succeeds (a fresh replay-cache entry); it is the balance lock it charges
-- storage cost against that can later fail when the balance locks sync.
consumeUniquifierDelta :: ContractAddress -> Uniquifier -> FlaggedStorageDelta
consumeUniquifierDelta address uniquifier =
  FlaggedStorageDelta
    { addrkey = AddressAndKey {address = address, key = StorageKey'ReplayCache}
    , delta = StorageDelta'kDeltaTypeConsumeUniquifier ConsumeUniquifierArgs {uniquifier = uniquifier}
    , flags = noFlags
    }

deployDelta :: ContractAddress -> Word8 -> StorageDeltaFlagSet -> FlaggedStorageDelta
deployDelta address hashByte flagSet =
  FlaggedStorageDelta
    { addrkey = AddressAndKey {address = address, key = StorageKey'Metadata}
    , delta =
        StorageDelta'kDeltaTypeDeployContract
          DeployedContractHash {hash = BS.replicate 32 hashByte, contract_size = 32, contract_type = ContractType'kRv32}
    , flags = flagSet
    }

exclusiveLock :: StorageDeltaFlagSet
exclusiveLock = case StorageDeltaFlags'ExclusiveLock of StorageDeltaFlags v -> fromIntegral v

-- | Push through the service, as whichever build this process is.
push :: Fixture -> BlockID -> TransactionID -> [FlaggedStorageDelta] -> Bool -> IO TryPushSubtransactionResult
push f block tx batch root =
  invoke (exec f) databaseToExecutorInterfaceV1'try_push_new_subtransaction (block, tx, V.fromList batch, root)

-- | Push as a debug build (true) or a release build (false).
pushAs :: Bool -> Fixture -> BlockID -> TransactionID -> [FlaggedStorageDelta] -> Bool -> IO TryPushSubtransactionResult
pushAs debugBuild f block tx batch = tryPushNewSubtransactionAs debugBuild (ctx f) block tx (V.fromList batch)

errorOf :: TryPushSubtransactionResult -> RPCError
errorOf = disc_TryPushSubtransactionResult

expectOk :: HasCallStack => TryPushSubtransactionResult -> IO ()
expectOk r = errorOf r @?= RPCError'kRPCNone

-- | The conflict report of a push that failed as a storage write failure.
expectWriteFailed :: HasCallStack => TryPushSubtransactionResult -> IO DbConflictResult
expectWriteFailed = \case
  TryPushSubtransactionResult'kRPCStorageWriteFailed conflict -> pure conflict
  other -> assertFailure ("expected a storage write failure, got " ++ show other)

-- Pushes a winning write at a key from a transaction, so that a differing
-- write at the same key conflicts.
seedConflict :: HasCallStack => Fixture -> BlockID -> TransactionID -> AddressAndKey -> IO ()
seedConflict f block tx key = push f block tx [bytesDelta key 0xAA] False >>= expectOk

openTx :: HasCallStack => Fixture -> BlockID -> TransactionID -> IO Tx.InvokeTx
openTx f block tx = getInvokeTx (ctx f) block tx >>= maybe (assertFailure "the transaction does not exist") pure

-- | A case the C++ answers differently per build, as each build.
perBuild :: String -> (Bool -> Fixture -> Assertion) -> [TestTree]
perBuild name body =
  [ testCase (name ++ " (debug build)") (withFixture (body True))
  , testCase (name ++ " (release build)") (withFixture (body False))
  ]

-- | Decodes a reply as the executor does, from its wire bytes, after
-- checking those bytes are exactly what the decoded value encodes as.
decodeReply :: (HasCallStack, Xdr r) => ByteString -> IO r
decodeReply wire = case decode wire of
  Left e -> assertFailure ("reply does not decode: " ++ show e)
  Right decoded -> do
    encode decoded @?= wire
    pure decoded

-- | The padding cases (1 and 3 bytes short of a word, and 13 in the
-- interior) and both bounds of a Bytestring.
kBytestringLengths :: [Int]
kBytestringLengths = [0, 1, 3, 13, kBytestringCeilingLen]

-- | An opaque as XDR writes it: length, bytes, zero padding to a word.
wireOpaque :: ByteString -> ByteString
wireOpaque bytes = putBE32 (fromIntegral (BS.length bytes)) <> bytes <> BS.replicate ((4 - BS.length bytes `mod` 4) `mod` 4) 0

rv32Contract :: Int -> Contract
rv32Contract len = Contract'kRv32 ContractBlob {data_ = patternedBytes len}

--------------------------------------------------------------------------------

tests :: TestTree
tests =
  testGroup
    "rpc_from_exec"
    [ testGroup "RpcFromExecDiagnosticsTest" diagnostics
    , testGroup "BorrowedQueueEntryReplyTest" [testCase "MatchesExpectedQueueEntryOnTheWire" queueEntryOnTheWire]
    , testGroup "StorageItemReplyTest" [testCase "MatchesExpectedStorageItemOnTheWire" storageItemOnTheWire]
    ]

diagnostics :: [TestTree]
diagnostics =
  concat
    [ perBuild "ValidationModeReturnsNoDiagnostics" validationModeReturnsNoDiagnostics
    ,
      [ testCase "LastSavepointIsLeftForTheRootPush" (withFixture lastSavepointIsLeftForTheRootPush)
      , testCase "DiagnosticLevelFollowsModeAndBuild" diagnosticLevels
      ]
    , perBuild "ProposalModeReportsConflicts" proposalModeReportsConflicts
    , perBuild "OutboundInsertsCountTowardTheBlockLimit" outboundInsertsCountTowardTheBlockLimit
    , [testCase "OutboundQueueSnapshotReadIsInvalid" (withFixture outboundQueueSnapshotReadIsInvalid)]
    , perBuild "ProposalModeReportsAllBalanceConflicts" proposalModeReportsAllBalanceConflicts
    , perBuild "FailedPushRollsBackRegardlessOfLevel" failedPushRollsBackRegardlessOfLevel
    , perBuild "FailedBalancePushRetainsNoEntries" failedBalancePushRetainsNoEntries
    , perBuild "FailedDataPushRetainsNoEntries" failedDataPushRetainsNoEntries
    , perBuild "DeployContractExclusiveFlagBlocksConcurrent" deployContractExclusiveFlagBlocksConcurrent
    ,
      [ testCase "DeployContractWithoutFlagAdmitsConcurrent" (withFixture deployContractWithoutFlagAdmitsConcurrent)
      , testCase "MalformedContractRowReportsCorruption" (withFixture malformedContractRowReportsCorruption)
      , testCase "SnapshotBytestringReachesClientIntact" (withFixture snapshotBytestringReachesClientIntact)
      , testCase "OversizedBytestringRowReportsCorruption" (withFixture oversizedBytestringRowReportsCorruption)
      , testCase "ContractRowReachesClientIntact" (withFixture contractRowReachesClientIntact)
      ]
    ]

validationModeReturnsNoDiagnostics :: Bool -> Fixture -> Assertion
validationModeReturnsNoDiagnostics debugBuild f = do
  void (expectRight (openBlockTx (ctx f) 2 BlockExecutionMode'kBlockExecutionModeValidation))
  let key = dataKey addr 1
  seedConflict f 2 1 key
  r <- pushAs debugBuild f 2 2 [bytesDelta key 0xBB] False
  conflict <- expectWriteFailed r
  conflict @?= DbConflictResult'kDbDiagnosticNone

-- The mapping the per-build cases rest on.
diagnosticLevels :: Assertion
diagnosticLevels = do
  diagnosticLevelFor True BlockExecutionMode'kBlockExecutionModeProposal @?= DbDiagnosticLevel'kDbDiagnosticAll
  diagnosticLevelFor False BlockExecutionMode'kBlockExecutionModeProposal @?= DbDiagnosticLevel'kDbDiagnosticFirst
  forM_ [True, False] $ \debugBuild ->
    forM_ [BlockExecutionMode'kBlockExecutionModeValidation, BlockExecutionMode'kBlockExecutionModeViewing] $ \mode ->
      diagnosticLevelFor debugBuild mode @?= DbDiagnosticLevel'kDbDiagnosticNone

-- A subtransaction push may not take the last savepoint the chain allows: it
-- fails as a storage write failure with no diagnostic, and only the root
-- push takes that savepoint.
lastSavepointIsLeftForTheRootPush :: Fixture -> Assertion
lastSavepointIsLeftForTheRootPush f = do
  push f 1 1 [] False >>= expectOk
  itx <- openTx f 1 1
  let limit = fromIntegral (Tx.maxSavepointDepth itx) :: Int
      fill = do
        depth <- Tx.getSavepointHead itx
        when (depth + 1 < limit) (push f 1 1 [] False >>= expectOk >> fill)
  fill

  refused <- push f 1 1 [] False
  conflict <- expectWriteFailed refused
  conflict @?= DbConflictResult'kDbDiagnosticNone
  Tx.getSavepointHead itx >>= \depth -> depth + 1 @?= limit

  push f 1 1 [] True >>= expectOk
  Tx.getSavepointHead itx >>= (@?= limit)

proposalModeReportsConflicts :: Bool -> Fixture -> Assertion
proposalModeReportsConflicts debugBuild f = do
  let keyA = dataKey addr 1
      keyB = dataKey addr 2
  seedConflict f 1 1 keyA
  -- Second winner, separate tx, second key.
  push f 1 2 [bytesDelta keyB 0xAA] False >>= expectOk

  r <- pushAs debugBuild f 1 3 [bytesDelta keyA 0xBB, bytesDelta keyB 0xBB] False
  conflict <- expectWriteFailed r
  if debugBuild
    then case conflict of
      DbConflictResult'kDbDiagnosticAll conflicts -> do
        -- key_a then key_b, both ValueMismatch: batch order is preserved.
        V.toList conflicts
          @?= [ DbConflictDiagnostic {addrkey = keyA, code = DbConflictCode'ValueMismatch}
              , DbConflictDiagnostic {addrkey = keyB, code = DbConflictCode'ValueMismatch}
              ]
      other -> assertFailure ("expected every conflict, got " ++ show other)
    else conflict @?= DbConflictResult'kDbDiagnosticFirst DbConflictDiagnostic {addrkey = keyA, code = DbConflictCode'ValueMismatch}

outboundDelta :: ContractAddress -> Word32 -> FlaggedStorageDelta
outboundDelta address inserts =
  FlaggedStorageDelta
    { addrkey = AddressAndKey {address = address, key = StorageKey'OutboundQueue}
    , delta = StorageDelta'kDeltaTypeOutboundQueueInsert inserts
    , flags = noFlags
    }

-- An outbound insert count arrives as a storage delta.  Each push carries the
-- transaction's count so far, held against the sender's block limit; popping
-- the subtransaction gives it back.
outboundInsertsCountTowardTheBlockLimit :: Bool -> Fixture -> Assertion
outboundInsertsCountTowardTheBlockLimit debugBuild f = do
  let blockLimit = 256 -- kDefaultMaxOutboundQueueBlockEntries
      pushCount tx inserts = pushAs debugBuild f 1 tx [outboundDelta addr inserts] False
  pushCount 1 (blockLimit - 1) >>= expectOk
  pushCount 1 blockLimit >>= expectOk

  refused <- pushCount 2 1
  conflict <- expectWriteFailed refused
  let expected = DbConflictDiagnostic {addrkey = (outboundDelta addr 1).addrkey, code = DbConflictCode'CapacityExceeded}
  if debugBuild
    then case conflict of
      DbConflictResult'kDbDiagnosticAll conflicts -> (conflicts V.!? 0) @?= Just expected
      other -> assertFailure ("expected every conflict, got " ++ show other)
    else conflict @?= DbConflictResult'kDbDiagnosticFirst expected

  -- Popping transaction 1's second push leaves it holding one less than the
  -- limit.
  popped <- invoke (exec f) databaseToExecutorInterfaceV1'pop_subtransactions (1, 1, 1)
  popped @?= RPCError'kRPCNone
  pushCount 2 1 >>= expectOk

-- An executor never reads an outbound queue key: reading one is invalid
-- executor behaviour.
outboundQueueSnapshotReadIsInvalid :: Fixture -> Assertion
outboundQueueSnapshotReadIsInvalid f = do
  reply <- invoke (exec f) databaseToExecutorInterfaceV1'get_snapshot_item (1, (outboundDelta addr 1).addrkey)
  disc_ExpectedStorageItem reply @?= RPCError'kRPCUnrecoverable

proposalModeReportsAllBalanceConflicts :: Bool -> Fixture -> Assertion
proposalModeReportsAllBalanceConflicts debugBuild f = do
  -- Neither address has a seeded balance (unlike 'addr'), so consuming a
  -- uniquifier locks a positive storage cost against a balance delta that
  -- starts at zero, driving it negative and failing bounds at sync, for
  -- both addresses, since the per-delta requests themselves succeed and
  -- only balance sync fails.
  let addrA = sequentialAddress 0x10
      addrB = sequentialAddress 0x30
      batch =
        [ consumeUniquifierDelta addrA Uniquifier {block_expiry_height = 100, nonce = 1}
        , consumeUniquifierDelta addrB Uniquifier {block_expiry_height = 100, nonce = 2}
        ]
  r <- pushAs debugBuild f 1 5 batch False
  conflict <- expectWriteFailed r
  if debugBuild
    then case conflict of
      DbConflictResult'kDbDiagnosticAll conflicts -> do
        V.length conflicts @?= 2
        forM_ conflicts $ \d -> do
          d.code @?= DbConflictCode'InsufficientFunds
          d.addrkey.key @?= StorageKey'FreeNativeTokenBalance
        sort (map (\d -> d.addrkey.address) (V.toList conflicts)) @?= sort [addrA, addrB]
      other -> assertFailure ("expected every conflict, got " ++ show other)
    else case conflict of
      DbConflictResult'kDbDiagnosticFirst first -> do
        first.code @?= DbConflictCode'InsufficientFunds
        first.addrkey.key @?= StorageKey'FreeNativeTokenBalance
        assertBool "one of the two addresses" (first.addrkey.address `elem` [addrA, addrB])
      other -> assertFailure ("expected the first conflict, got " ++ show other)

failedPushRollsBackRegardlessOfLevel :: Bool -> Fixture -> Assertion
failedPushRollsBackRegardlessOfLevel debugBuild f = do
  let keyA = dataKey addr 1
      keyB = dataKey addr 2
  seedConflict f 1 1 keyA

  -- Tx 3: one good delta (key_b) and one conflicting delta (key_a).
  r <- pushAs debugBuild f 1 3 [bytesDelta keyB 0xCC, bytesDelta keyA 0xBB] False
  void (expectWriteFailed r)

  -- The whole subtransaction rolled back: tx 4 can now claim key_b with
  -- different bytes (no residue from tx 3's successful key_b delta).
  pushAs debugBuild f 1 4 [bytesDelta keyB 0xDD] False >>= expectOk

-- A failed push must leave the root transaction holding nothing for the
-- keys only the failed child touched.  Retained empty entries are invisible
-- to commit, abort and sync, but rollback skips empty vectors, so they would
-- survive every later rollback, letting a contract that repeats a failing
-- TryInvoke against fresh addresses grow the live transaction's maps.
failedBalancePushRetainsNoEntries :: Bool -> Fixture -> Assertion
failedBalancePushRetainsNoEntries debugBuild f = do
  -- Under the cost model's balance cost, so crediting a fresh receiver
  -- never pays for its own balance row: its lock is rejected on first
  -- admission, before any entry can be published.
  let transferAmount = 100 :: Int128
  assertBool "the transfer is below the balance cost" (transferAmount < Cost.balanceCost Cost.defaultCostModel)

  forM_ [0 .. 7 :: Word8] $ \i -> do
    let receiver = BS.cons i (BS.drop 1 (sequentialAddress 0xB0))
    -- 'addr' is funded, so the debit locks successfully and is then rolled
    -- back; the fresh receiver's credit is what fails.
    r <- pushAs debugBuild f 1 9 [balanceDelta addr (negate transferAmount), balanceDelta receiver transferAmount] False
    void (expectWriteFailed r)

    itx <- openTx f 1 9
    Tx.getSavepointHead itx >>= (@?= 0)
    Tx.changeEntryCountForTesting itx >>= (@?= 0)
    Tx.balanceEntryCountForTesting itx >>= (@?= 0)

-- Same invariant for ordinary storage keys: the successful key_b write and
-- the storage cost it locked against the address's balance are both rolled
-- back, and neither leaves an entry behind.
failedDataPushRetainsNoEntries :: Bool -> Fixture -> Assertion
failedDataPushRetainsNoEntries debugBuild f = do
  let keyA = dataKey addr 1
      keyB = dataKey addr 2
  seedConflict f 1 1 keyA

  r <- pushAs debugBuild f 1 3 [bytesDelta keyB 0xCC, bytesDelta keyA 0xBB] False
  void (expectWriteFailed r)

  itx <- openTx f 1 3
  Tx.getSavepointHead itx >>= (@?= 0)
  Tx.changeEntryCountForTesting itx >>= (@?= 0)
  Tx.balanceEntryCountForTesting itx >>= (@?= 0)

-- An exclusive lock requested on a deploy must not be downgraded to an
-- ordinary reservation.  The two cases pin both halves: the flag blocks,
-- and its absence still admits an identical concurrent deploy.
deployContractExclusiveFlagBlocksConcurrent :: Bool -> Fixture -> Assertion
deployContractExclusiveFlagBlocksConcurrent debugBuild f = do
  push f 1 1 [deployDelta addr 0xD1 exclusiveLock] False >>= expectOk

  -- Same address, same contract hash: without the exclusive lock this
  -- would be admitted alongside (see the control case).
  r <- pushAs debugBuild f 1 2 [deployDelta addr 0xD1 noFlags] False
  conflict <- expectWriteFailed r
  let expected =
        DbConflictDiagnostic
          { addrkey = AddressAndKey {address = addr, key = StorageKey'Metadata}
          , code = DbConflictCode'ExclusiveLockDenied
          }
  if debugBuild
    then conflict @?= DbConflictResult'kDbDiagnosticAll (V.singleton expected)
    else conflict @?= DbConflictResult'kDbDiagnosticFirst expected

deployContractWithoutFlagAdmitsConcurrent :: Fixture -> Assertion
deployContractWithoutFlagAdmitsConcurrent f = do
  push f 1 1 [deployDelta addr 0xD2 noFlags] False >>= expectOk
  push f 1 2 [deployDelta addr 0xD2 noFlags] False >>= expectOk

-- A persistent contract-code row that is not even a whole number of XDR
-- words (tampered on-disk state, say) must surface as a structured
-- corruption error rather than go out in a reply that cannot be framed.
malformedContractRowReportsCorruption :: Fixture -> Assertion
malformedContractRowReportsCorruption f = do
  let h = BS.replicate 32 0x98
  void (expectRight (Dao.writeContractCode (getDao (ctx f)) h (BS.pack [0, 0, 0])))
  result <- invoke (exec f) databaseToExecutorInterfaceV1'get_contract (1, h)
  disc_ExpectedContract result @?= RPCError'kRPCUnrecoverable

-- The C++ serves a queue entry out of a reply type that borrows the entry;
-- what must hold of it is that the wire carries an ExpectedQueueEntry, on
-- every arm and length.  Here the reply is an ExpectedQueueEntry, so this
-- pins the bytes of one.
queueEntryOnTheWire :: Assertion
queueEntryOnTheWire = do
  -- 0 and kQueueEntryMaxLen are the bounds; 1 and 3 are the sub-word cases
  -- and 13 is the interior case that needs padding.
  forM_ [0, 1, 3, 13, kQueueEntryMaxLen] $ \len -> do
    let entry = patternedBytes len
        wire = encode (ExpectedQueueEntry'kRPCNone entry)
    wire @?= encode RPCError'kRPCNone <> wireOpaque entry
    decode wire @?= Right (ExpectedQueueEntry'kRPCNone entry)
  -- Every other discriminant selects the void arm, which carries no entry.
  forM_ [RPCError'kRPCNotFound, RPCError'kRPCBadBlockID, RPCError'kRPCUnrecoverable] $ \e -> do
    encode (ExpectedQueueEntry'default e) @?= encode e
    decode (encode e) @?= Right (ExpectedQueueEntry'default e)

-- Likewise for a storage item: a bytestring row goes out as the row read,
-- and what arrives must be the ExpectedStorageItem holding it.
storageItemOnTheWire :: Assertion
storageItemOnTheWire = do
  forM_ kBytestringLengths $ \len -> do
    let bytes = patternedBytes len
        wire = encode (ExpectedStorageItem'kRPCNone (WireStorageItem'kItemTypeBytestring bytes))
    wire @?= encode RPCError'kRPCNone <> encode StorageItemType'kItemTypeBytestring <> wireOpaque bytes
    decode wire @?= Right (ExpectedStorageItem'kRPCNone (WireStorageItem'kItemTypeBytestring bytes))

  -- Anything else travels as the ExpectedStorageItem it is.
  let nnint = ExpectedStorageItem'kRPCNone (WireStorageItem'kItemTypeNonnegativeInt (int128ToXdr 42))
  encode nnint
    @?= encode RPCError'kRPCNone <> encode StorageItemType'kItemTypeNonnegativeInt <> int128ToXdrBytes 42
  decode (encode nnint) @?= Right nnint

  forM_ [RPCError'kRPCNotFound, RPCError'kRPCBadBlockID, RPCError'kRPCUnrecoverable] $ \e -> do
    encode (ExpectedStorageItem'default e) @?= encode e
    disc_ExpectedStorageItem (ExpectedStorageItem'default e) @?= e

snapshotBytestringReachesClientIntact :: Fixture -> Assertion
snapshotBytestringReachesClientIntact f = do
  let dao = getDao (ctx f)
      getItem key = invokeWire (exec f) databaseToExecutorInterfaceV1'get_snapshot_item (1, key) >>= decodeReply
  forM_ (zip [0 ..] kBytestringLengths) $ \(i, len) -> do
    let key = dataKey addr (0x60 + i)
        bytes = patternedBytes len
    void (expectRight (Dao.writeBytes dao (makeItemKey key) bytes))
    item <- getItem key
    item @?= ExpectedStorageItem'kRPCNone (WireStorageItem'kItemTypeBytestring bytes)

  missing <- getItem (dataKey addr 0x5F)
  disc_ExpectedStorageItem missing @?= RPCError'kRPCNotFound

  balance <- getItem (balanceQuery addr)
  case balance of
    ExpectedStorageItem'kRPCNone item -> disc_WireStorageItem item @?= StorageItemType'kItemTypeNonnegativeInt
    other -> assertFailure ("expected the balance, got " ++ show other)

-- A stored row longer than any Bytestring is corrupt state: the reply
-- carries the error, not an opaque the executor's decode would reject.
oversizedBytestringRowReportsCorruption :: Fixture -> Assertion
oversizedBytestringRowReportsCorruption f = do
  let key = dataKey addr 0x70
  void (expectRight (Dao.writeBytes (getDao (ctx f)) (makeItemKey key) (patternedBytes (kBytestringCeilingLen + 4))))
  reply <- invokeWire (exec f) databaseToExecutorInterfaceV1'get_snapshot_item (1, key) >>= decodeReply
  disc_ExpectedStorageItem reply @?= RPCError'kRPCUnrecoverable

-- get_contract serves the stored row as is, so whatever is stored must
-- reach the executor as the Contract it encodes: inline and chunked rows,
-- every padding case, and each arm.
contractRowReachesClientIntact :: Fixture -> Assertion
contractRowReachesClientIntact f = do
  let dao = getDao (ctx f)
      contracts =
        map rv32Contract [0, 1, 3, 13, 200000]
          ++ [ Contract'kMockTest (7 :: Int32)
             , Contract'kNative HogexecPrecompiledNativeContracts'kNativeContractDefaultWallet
             ]
      getContract h = invokeWire (exec f) databaseToExecutorInterfaceV1'get_contract (1 :: BlockID, h) >>= decodeReply
  forM_ (zip [0 ..] contracts) $ \(i, contract) -> do
    let h = BS.replicate 32 (0x10 + i)
        row = encode contract
    void (expectRight (Dao.writeContractCode dao h row))
    getContract h >>= \case
      ExpectedContract'kRPCNone served -> encode served @?= row
      other -> assertFailure ("contract " ++ show i ++ ": " ++ show (disc_ExpectedContract other))

  missing <- getContract (BS.replicate 32 0x9F)
  disc_ExpectedContract missing @?= RPCError'kRPCNotFound
