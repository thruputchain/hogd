-- | The cases of the first half of @hog_db_test.cc@ that commit one
-- transaction as a block and compare the state hash the block reports with
-- the hash of the whole database: one per kind of item lock, plus what the
-- rows they write look like.
module Test.HogDb.Hash1 (tests) where

import Control.Exception (try)
import Data.ByteString qualified as BS
import Data.Vector qualified as V
import Hogd.Crypto.LtHash16 qualified as LtHash
import Hogd.Base.Panic (PanicException (..))
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.ChangeSet (dbHashFromLtHash, ltHashFromDbHash)
import Hogdb.ChangeSet qualified as ChangeSet
import Hogdb.Dao
import Hogdb.Genesis (kMaxSerializedContractBytes)
import Hogdb.Invariant (enableDebugInvariants, kSingleShardIdentity)
import Hogdb.InvokeTx qualified as InvokeTx
import Hogdb.Status
import Hogdb.Store
import Hogdb.Types
import Hogdb.XdrUtil
import Test.HogDb.Support1
import Test.Tasty
import Test.Tasty.HUnit

-- An RV32 contract whose blob is the deterministic test payload.
rv32Contract :: Int -> Contract
rv32Contract size = Contract'kRv32 ContractBlob {data_ = makeCodeBytes size}

tests :: TestTree
tests =
  testGroup
    "DbHashDelta"
    [ testCase "DbHashDeltaAuthLockMatchesFullStateHash" $
        withDb $ \dao -> do
          let addr = addressOf (kAddress + 15)
          ok (writeAddressBalance dao addr 10000000)
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
            ok (InvokeTx.requestAuthData tx addr (authArgs [] (Just 0)) noFlags)
    , -- A written threshold, zero included, replaces the default of a new
      -- row.
      testCase "NewAuthRowTakesDefaultRequiredWeightUnlessWritten" $
        withDb $ \dao -> do
          let defaulted = addressOf (kAddress + 16)
              explicitZero = addressOf (kAddress + 17)
          ok (writeAddressBalance dao defaulted 10000000)
          ok (writeAddressBalance dao explicitZero 10000000)
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx -> do
            ok (InvokeTx.requestAuthData tx defaulted (authArgs [makeKeyRegistration 0 0x11] Nothing) noFlags)
            ok (InvokeTx.requestAuthData tx explicitZero (authArgs [makeKeyRegistration 0 0x12] (Just 0)) noFlags)

          defaultedRow <- ok (readAddressAuthData dao defaulted)
          assertBool "the key is registered" (defaultedRow.public_keys V.! 0 /= Nothing)
          defaultedRow.required_weight @?= kDefaultNewAddressRequiredWeight

          zeroRow <- ok (readAddressAuthData dao explicitZero)
          assertBool "the key is registered" (zeroRow.public_keys V.! 0 /= Nothing)
          zeroRow.required_weight @?= 0
    , -- Removing a key from an address with no auth row has nothing to
      -- write: no row is created and no storage is charged.
      testCase "KeyRemovalOnMissingAuthRowWritesNothing" $
        withDb $ \dao -> do
          let addr = addressOf (kAddress + 18)
              balance = 10000000
          ok (writeAddressBalance dao addr balance)
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
            ok (InvokeTx.requestAuthData tx addr (authArgs [keyRemoval 0] Nothing) noFlags)
          fails ENotFound (readAddressAuthData dao addr)
          ok (readAddressBalance dao addr) >>= (@?= balance)
    , -- A removal that replaces the transaction's own registration on an
      -- address with no auth row leaves nothing to write either.
      testCase "KeyRegistrationThenRemovalOnMissingAuthRowWritesNothing" $
        withDb $ \dao -> do
          let addr = addressOf (kAddress + 19)
              balance = 10000000
          ok (writeAddressBalance dao addr balance)
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx -> do
            ok (InvokeTx.requestAuthData tx addr (authArgs [makeKeyRegistration 0 0x13] Nothing) noFlags)
            ok (InvokeTx.requestAuthData tx addr (authArgs [keyRemoval 0] Nothing) noFlags)
          fails ENotFound (readAddressAuthData dao addr)
          ok (readAddressBalance dao addr) >>= (@?= balance)
    , -- The exclusive flag prices a removal on a missing row the same way:
      -- it reserves nothing, so an address with no balance can commit it.
      testCase "ExclusiveKeyRemovalOnMissingAuthRowReservesNothing" $
        withDb $ \dao -> do
          let addr = addressOf (kAddress + 25)
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
            ok (InvokeTx.requestAuthData tx addr (authArgs [keyRemoval 0] Nothing) exclusiveLock)
          fails ENotFound (readAddressAuthData dao addr)
    , testCase "DbHashDeltaBalanceLockMatchesFullStateHash" $
        withDb $ \dao -> do
          let addr = addressOf (kAddress + 10)
          ok (writeAddressBalance dao addr 10000)
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx -> requestBalance tx addr 123
    , testCase "DbHashDeltaNNInt128LockMatchesFullStateHash" $
        withDb $ \dao -> do
          let contractAddr = addressOf (kAddress + 11)
          setupContractAddress dao contractAddr
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
            ok (InvokeTx.requestNNInt128Add tx (makeItemKeyFromInt contractAddr 1) 321 noFlags)
    , testCase "CommittedLocksPersistCanonicalXdrBytes" $
        withDb $ \dao -> do
          let balanceAddr = addressOf (kAddress + 60)
          ok (writeAddressBalance dao balanceAddr 10000)
          _ <- commitBlockAndReturnDbHash dao 1 $ \tx -> requestBalance tx balanceAddr 123
          rawBalance <- ok (storeGetIfType (daoStore dao) (makeAddressKey balanceAddr PrefixBalance) kNNInt128)
          rawBalance @?= int128ToXdrBytes 10123
          bytesShouldDiffer rawBalance (rawInt128LeBytes 10123)

          let contractAddr = addressOf (kAddress + 61)
              key = makeItemKeyFromInt contractAddr 9
          setupContractAddress dao contractAddr
          _ <- commitBlockAndReturnDbHash dao 2 $ \tx -> ok (InvokeTx.requestNNInt128Add tx key 321 noFlags)
          rawItem <- ok (readContractDataItem dao key)
          itemValue rawItem @?= int128ToXdrBytes 321
          bytesShouldDiffer (itemValue rawItem) (rawInt128LeBytes 321)
    , testCase "DbHashDeltaNNIntLockUsesCanonicalXdrBytes" $
        withDb $ \dao -> do
          let contractAddr = addressOf (kAddress + 62)
              key = makeItemKeyFromInt contractAddr 10
              dbKey = makeContractDataKey key
              balanceKey = makeAddressKey contractAddr PrefixBalance
              initialBalance = 10000000
          setupContractAddress dao contractAddr
          baseHash <- computeFullDbHash dao

          block <- newBlock dao 1
          tx <- InvokeTx.newInvokeTx block
          ok (InvokeTx.requestNNInt128Add tx key 321 noFlags)
          sync tx
          ok (InvokeTx.commit tx)
          incremental <- ok (BlockTx.close block baseHash)
          ok (BlockTx.commit block)

          finalBalance <- ok (readAddressBalance dao contractAddr)
          -- The hash the block must report, built by hand from the rows it
          -- changed, once with the canonical bytes and once with the raw
          -- little-endian ones.
          let by encoding =
                dbHashFromLtHash
                  . LtHash.addItem dbKey kNNInt128 (encoding 321)
                  . LtHash.addItem balanceKey kNNInt128 (encoding finalBalance)
                  . LtHash.removeItem balanceKey kNNInt128 (int128ToXdrBytes initialBalance)
                  $ ltHashFromDbHash baseHash
          incremental @?= by int128ToXdrBytes
          assertBool "the hash is not over raw little-endian bytes" (incremental /= by rawInt128LeBytes)
          computeFullDbHash dao >>= (@?= incremental)
    , testCase "InvariantsAcceptCanonicalBalanceBytes" $
        withDb $ \dao -> do
          let contractAddr = addressOf (kAddress + 63)
              key = makeItemKeyFromInt contractAddr 11
          setupContractAddress dao contractAddr
          baseHash <- computeFullDbHash dao
          enableDebugInvariants dao costModel kSingleShardIdentity

          block <- newBlock dao 1
          tx <- InvokeTx.newInvokeTx block
          ok (InvokeTx.requestNNInt128Add tx key 321 noFlags)
          sync tx
          ok (InvokeTx.commit tx)
          _ <- ok (BlockTx.close block baseHash)
          ok (BlockTx.commit block)

          checkInvariants dao >>= (@?= True)
    , -- Applying flushes the staged changes in parallel and in no fixed
      -- order, so two staged changes to one key would leave the surviving
      -- value to the scheduler.  With the debug checks on, such a change set
      -- is refused.
      testCase "ApplyPanicsOnKeyStagedTwice" $
        withDb $ \dao -> do
          let balanceKey = makeAddressKey (addressOf kAddress) PrefixBalance
          changes <- createChangeSet dao True
          writer <- ChangeSet.newWriter changes
          ChangeSet.put writer balanceKey kNNInt128 (int128ToXdrBytes 1000)
          ChangeSet.put writer balanceKey kNNInt128 (int128ToXdrBytes 2000)
          try (apply dao changes) >>= \case
            Left (PanicException msg) ->
              -- "ChangeSet staged key <hex> twice"
              case words msg of
                ["ChangeSet", "staged", "key", hex, "twice"] ->
                  assertBool msg (not (null hex) && all (`elem` ("0123456789abcdef" :: String)) hex)
                _ -> assertFailure ("unexpected panic message: " ++ msg)
            Right _ -> assertFailure "expected a failed CHECK"
    , testCase "DbHashDeltaBytestringLockMatchesFullStateHash" $
        withDb $ \dao -> do
          let contractAddr = addressOf (kAddress + 12)
          setupContractAddress dao contractAddr
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
            ok (InvokeTx.requestBytes tx (makeItemKeyFromInt contractAddr 2) (BS.pack [1, 2, 3, 4]) noFlags)
    , testCase "DbHashDeltaDeletionLockMatchesFullStateHash" $
        withDb $ \dao -> do
          let contractAddr = addressOf (kAddress + 13)
              key = makeItemKeyFromInt contractAddr 3
          setupContractAddress dao contractAddr
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
            ok (InvokeTx.requestBytes tx key (BS.pack [0xAA, 0xBB]) noFlags)
          commitBlockExpectDbHashMatchesFull dao 2 $ \tx ->
            ok (InvokeTx.requestDeletion tx key noFlags)
    , testCase "DbHashDeltaNewContractLockMatchesFullStateHash" $
        withDb $ \dao ->
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
            ok (InvokeTx.requestNewContract tx (Contract'kNative (HogexecPrecompiledNativeContracts 1)))
    , -- A contract row bigger than one item commits chunked: the staged
      -- chunks' hash delta matches a full recompute, and the row reads back
      -- byte for byte.
      testCase "DbHashDeltaChunkedNewContractLockMatchesFullStateHash" $
        withDb $ \dao -> do
          let contract = rv32Contract (2 * 64 * 1024)
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx -> ok (InvokeTx.requestNewContract tx contract)
          ok (readContractCode dao (sha256 (encode contract))) >>= \code ->
            assertBool "the row reads back whole" (code == encode contract)
    , -- A serialized contract larger than the bound is executor
      -- misbehaviour, refused when it is requested rather than at block
      -- write-back, where earlier writes would already be visible.
      testCase "NewContractExceedingSerializedBoundIsInvalidExecutorBehavior" $
        withDb $ \dao -> do
          let tooBig = rv32Contract (kMaxSerializedContractBytes + 1)
              -- A blob of the bound less 8 serializes to exactly the bound:
              -- the union tag, the length, and data that needs no padding.
              atBound = rv32Contract (kMaxSerializedContractBytes - 8)
          BS.length (encode atBound) @?= kMaxSerializedContractBytes
          block <- newBlock dao 1
          tx <- InvokeTx.newInvokeTx block
          ok (InvokeTx.requestNewContract tx atBound)
          fails EInvalidExecutorBehavior (InvokeTx.requestNewContract tx tooBig)
          InvokeTx.abort tx
    , testCase "DbHashDeltaNewDeploymentLockMatchesFullStateHash" $
        withDb $ \dao -> do
          let addr = addressOf (kAddress + 14)
          ok (writeAddressBalance dao addr 10000000)
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
            ok (InvokeTx.requestDeployContract tx addr (deployedHash (sha256 (cString "deploy")) 15) noFlags)
    , testCase "DbHashDeltaReplayCacheLockMatchesFullStateHash" $
        withDb $ \dao -> do
          let addr = addressOf (kAddress + 16)
          ok (writeAddressBalance dao addr 10000000)
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
            ok (InvokeTx.requestConsumeUniquifier tx addr Uniquifier {block_expiry_height = 5, nonce = 42} noFlags)
    , testCase "DbHashDeltaRetrocausalQueueLockMatchesFullStateHash" $
        withDb $ \dao -> do
          let contractAddr = addressOf (kAddress + 17)
          setupContractAddress dao contractAddr
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
            ok
              ( InvokeTx.requestRetrocausalQueue
                  tx
                  (makeItemKeyFromInt contractAddr 4)
                  (rcqInsert [BS.singleton 0x11, BS.singleton 0x22])
                  noFlags
              )
    ]
