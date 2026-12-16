-- | Tests of @hog_db_test.cc@ on the reason a transaction records when a
-- request conflicts, on nonnegative integer writes under an exclusive lock
-- being validated when they are reserved, and on exclusive deployments.
module Test.HogDb.ConflictReasons (tests) where

import Hogd.Base.Int128
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.Dao qualified as Dao
import Hogdb.InvokeTx qualified as InvokeTx
import Hogdb.Status
import Hogdb.Types
import Test.HogDb.Support2
import Test.Tasty
import Test.Tasty.HUnit

tests :: TestTree
tests =
  testGroup
    "HogDbTest conflict reasons and exclusive locks"
    [ testCase "BytestringConflictRecordsDbConflictReason" bytestringConflictRecordsDbConflictReason
    , testCase "ConflictReasonTypeMismatch" conflictReasonTypeMismatch
    , testCase "ConflictReasonReplayProtection" conflictReasonReplayProtection
    , testCase "ConflictReasonExclusiveLockBalanceFlag" conflictReasonExclusiveLockBalanceFlag
    , testCase "ExclusiveLockOnReplayCacheIsInvalidExecutorBehavior" exclusiveLockOnReplayCacheIsInvalidExecutorBehavior
    , testCase "ExclusiveNNIntNegativeAddOnNegativeBaseRejectedAtReservation" negativeAddOnNegativeBase
    , testCase "ExclusiveNNIntNegativeAddOnFreshKeyRejectedAtReservation" negativeAddOnFreshKey
    , testCase "ExclusiveNNIntOverflowRejectedAtReservation" overflowRejectedAtReservation
    , testCase "ExclusiveNNIntNegativeAddOnBytestringRejectedAtReservation" negativeAddOnBytestring
    , testCase "ExclusiveDeployBlocksConcurrentDeploy" exclusiveDeployBlocksConcurrentDeploy
    , testCase "NonExclusiveDeployAdmitsConcurrentIdenticalDeploy" nonExclusiveDeployAdmitsConcurrentIdenticalDeploy
    , testCase "ExclusiveDeployStaysLockedAfterCommitAndPersists" exclusiveDeployStaysLockedAfterCommitAndPersists
    , testCase "DbHashDeltaExclusiveDeploymentMatchesFullStateHash" dbHashDeltaExclusiveDeployment
    ]

-- A bytestring that differs from the one another transaction reserved.
bytestringConflictRecordsDbConflictReason :: Assertion
bytestringConflictRecordsDbConflictReason = withDb $ \dao -> do
  let addr = addressOf (kAddress + 302)
      key = makeItemKeyFromInt addr 0
  setupContractAddress dao addr
  block <- newBlock dao 1

  txA <- InvokeTx.newInvokeTx block
  ok (InvokeTx.requestBytes txA key "\xAA" noFlags)
  syncOk txA

  txB <- InvokeTx.newInvokeTx block
  expectCode EConflict (InvokeTx.requestBytes txB key "\xBB" noFlags)
  expectLastConflict txB DbConflictCode'ValueMismatch

  InvokeTx.abort txB
  InvokeTx.abort txA

-- A different item type than the one already locked at the key.
conflictReasonTypeMismatch :: Assertion
conflictReasonTypeMismatch = withDb $ \dao -> do
  let addr = addressOf (kAddress + 303)
      key = makeItemKeyFromInt addr 0
  setupContractAddress dao addr
  block <- newBlock dao 1

  txA <- InvokeTx.newInvokeTx block
  ok (InvokeTx.requestBytes txA key "\xAA" noFlags)
  syncOk txA

  txB <- InvokeTx.newInvokeTx block
  expectCode EConflict (InvokeTx.requestNNInt128SetAdd txB key 0 1 noFlags)
  expectLastConflict txB DbConflictCode'TypeMismatch

  InvokeTx.abort txB
  InvokeTx.abort txA

-- The same uniquifier twice in one block.
conflictReasonReplayProtection :: Assertion
conflictReasonReplayProtection = withDb $ \dao -> do
  let addr = addressOf (kAddress + 304)
  ok (Dao.writeAddressBalance dao addr 10000000)
  block <- newBlock dao 1

  txA <- InvokeTx.newInvokeTx block
  ok (InvokeTx.requestConsumeUniquifier txA addr (uniquifier 5 42) noFlags)
  syncOk txA

  txB <- InvokeTx.newInvokeTx block
  expectCode EConflict (InvokeTx.requestConsumeUniquifier txB addr (uniquifier 5 42) noFlags)
  expectLastConflict txB DbConflictCode'ReplayProtection

  InvokeTx.abort txB
  InvokeTx.abort txA

-- An exclusive lock on a balance key is refused by the transaction itself,
-- before any lock is reached.
conflictReasonExclusiveLockBalanceFlag :: Assertion
conflictReasonExclusiveLockBalanceFlag = withDb $ \dao -> do
  let addr = addressOf (kAddress + 305)
  ok (Dao.writeAddressBalance dao addr 10000000)
  block <- newBlock dao 1
  tx <- InvokeTx.newInvokeTx block

  expectCode EConflict (InvokeTx.requestNNInt128Add tx (makeAddressBalanceItemKey addr) 100 exclusiveFlags)
  expectLastConflict tx DbConflictCode'ExclusiveLockDenied

  InvokeTx.abort tx

-- No honest executor sets the exclusive flag on a replay cache delta, so it
-- is misbehaviour rather than a recoverable conflict.
exclusiveLockOnReplayCacheIsInvalidExecutorBehavior :: Assertion
exclusiveLockOnReplayCacheIsInvalidExecutorBehavior = withDb $ \dao -> do
  let addr = addressOf (kAddress + 306)
  ok (Dao.writeAddressBalance dao addr 10000000)
  block <- newBlock dao 1
  tx <- InvokeTx.newInvokeTx block

  expectCode EInvalidExecutorBehavior (InvokeTx.requestConsumeUniquifier tx addr (uniquifier 5 42) exclusiveFlags)
  -- Not a conflict, so no conflict diagnostic is recorded.
  InvokeTx.lastConflictReason tx >>= (@?= Nothing)

  InvokeTx.abort tx

-- A negative snapshot is a legal committed state; an exclusive add-only -1
-- against it must fail when reserved, with a structured conflict.
negativeAddOnNegativeBase :: Assertion
negativeAddOnNegativeBase = withDb $ \dao -> do
  let addr = addressOf (kAddress + 320)
      key = makeKey (kAddress + 320) 1
  setupContractAddress dao addr

  commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
    ok (InvokeTx.requestNNInt128SetAdd tx key (-1) 0 noFlags)
  ok (Dao.readNNInt128 dao key) >>= (@?= (-1))

  do
    block <- newBlock dao 2
    tx <- InvokeTx.newInvokeTx block

    expectCode EConflict (InvokeTx.requestNNInt128Add tx key (-1) exclusiveFlags)
    expectLastConflict tx DbConflictCode'BoundsExceeded

    -- The explicit set-add form of the same delta is rejected identically.
    expectCode EConflict (InvokeTx.requestNNInt128SetAdd tx key (-1) (-1) exclusiveFlags)

    InvokeTx.abort tx

  -- A valid exclusive add against the same negative base commits cleanly.
  commitBlockExpectDbHashMatchesFull dao 2 $ \tx ->
    ok (InvokeTx.requestNNInt128Add tx key 1 exclusiveFlags)
  ok (Dao.readNNInt128 dao key) >>= (@?= 0)

-- On a key with no committed item the base is an implicit zero.
negativeAddOnFreshKey :: Assertion
negativeAddOnFreshKey = withDb $ \dao -> do
  let addr = addressOf (kAddress + 321)
      key = makeKey (kAddress + 321) 1
  setupContractAddress dao addr
  block <- newBlock dao 1
  tx <- InvokeTx.newInvokeTx block

  expectCode EConflict (InvokeTx.requestNNInt128Add tx key (-1) exclusiveFlags)
  expectLastConflict tx DbConflictCode'BoundsExceeded

  -- The rejection does not depend on the flag.
  expectCode EConflict (InvokeTx.requestNNInt128Add tx key (-1) noFlags)

  InvokeTx.abort tx

-- Setting the maximum and adding one is an overflow when reserved; the
-- largest valid sum commits.
overflowRejectedAtReservation :: Assertion
overflowRejectedAtReservation = withDb $ \dao -> do
  let kMax = maxBound :: Int128
      addr = addressOf (kAddress + 322)
      key = makeKey (kAddress + 322) 1
  setupContractAddress dao addr

  commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
    ok (InvokeTx.requestNNInt128SetAdd tx key (kMax - 1) 1 exclusiveFlags)
  ok (Dao.readNNInt128 dao key) >>= (@?= kMax)

  do
    block <- newBlock dao 2
    tx <- InvokeTx.newInvokeTx block
    expectCode EOverflow (InvokeTx.requestNNInt128SetAdd tx key kMax 1 exclusiveFlags)
    -- Add-only, against the committed maximum.
    expectCode EOverflow (InvokeTx.requestNNInt128Add tx key 1 exclusiveFlags)
    InvokeTx.abort tx

  ok (Dao.readNNInt128 dao key) >>= (@?= kMax)

-- Against a committed bytestring the base of an add-only write is zero.
negativeAddOnBytestring :: Assertion
negativeAddOnBytestring = withDb $ \dao -> do
  let addr = addressOf (kAddress + 323)
      key = makeKey (kAddress + 323) 1
  setupContractAddress dao addr

  commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
    ok (InvokeTx.requestBytes tx key "bytestring base for nnint add" noFlags)

  do
    block <- newBlock dao 2
    tx <- InvokeTx.newInvokeTx block
    expectCode EConflict (InvokeTx.requestNNInt128Add tx key (-1) exclusiveFlags)
    expectLastConflict tx DbConflictCode'BoundsExceeded
    InvokeTx.abort tx

  -- The committed bytestring is untouched.
  _ <- ok (Dao.readBytes dao key)
  pure ()

-- @make_test_deployed_hash(seed, size)@; the seed is a string view, so it
-- is hashed without a terminating NUL.
testDeployedHash :: ByteString -> Word32 -> DeployedContractHash
testDeployedHash seed = deployedHash (sha256 seed)

-- An exclusive deploy locks the address's metadata key against every other
-- transaction of the block, even one deploying the identical hash.
exclusiveDeployBlocksConcurrentDeploy :: Assertion
exclusiveDeployBlocksConcurrentDeploy = withDb $ \dao -> do
  let addr = addressOf (kAddress + 330)
      h = testDeployedHash "exclusive deploy" 32
  ok (Dao.writeAddressBalance dao addr 10000000)
  block <- newBlock dao 1

  txA <- InvokeTx.newInvokeTx block
  ok (InvokeTx.requestDeployContract txA addr h exclusiveFlags)
  syncOk txA

  txB <- InvokeTx.newInvokeTx block
  expectCode EConflict (InvokeTx.requestDeployContract txB addr h noFlags)
  expectLastConflict txB DbConflictCode'ExclusiveLockDenied

  InvokeTx.abort txB
  InvokeTx.abort txA

-- Without the flag, two transactions deploying the same hash to the same
-- address share the deployment lock.
nonExclusiveDeployAdmitsConcurrentIdenticalDeploy :: Assertion
nonExclusiveDeployAdmitsConcurrentIdenticalDeploy = withDb $ \dao -> do
  let addr = addressOf (kAddress + 331)
      h = testDeployedHash "shared deploy" 32
  ok (Dao.writeAddressBalance dao addr 10000000)
  block <- newBlock dao 1

  txA <- InvokeTx.newInvokeTx block
  ok (InvokeTx.requestDeployContract txA addr h noFlags)
  syncOk txA

  txB <- InvokeTx.newInvokeTx block
  ok (InvokeTx.requestDeployContract txB addr h noFlags)
  syncOk txB

  InvokeTx.abort txB
  InvokeTx.abort txA

-- The lock of an exclusive deploy outlives its transaction's commit and
-- keeps the key closed for the rest of the block; the deployment lands.
exclusiveDeployStaysLockedAfterCommitAndPersists :: Assertion
exclusiveDeployStaysLockedAfterCommitAndPersists = withDb $ \dao -> do
  let addr = addressOf (kAddress + 332)
      h = testDeployedHash "permanent deploy" 24
  ok (Dao.writeAddressBalance dao addr 10000000)

  baseHash <- Dao.computeFullDbHash dao
  block <- newBlock dao 1

  txA <- InvokeTx.newInvokeTx block
  ok (InvokeTx.requestDeployContract txA addr h exclusiveFlags)
  syncOk txA
  ok (InvokeTx.commit txA)

  txB <- InvokeTx.newInvokeTx block
  expectCode EConflict (InvokeTx.requestDeployContract txB addr h noFlags)
  expectLastConflict txB DbConflictCode'ExclusiveLockDenied
  InvokeTx.abort txB

  incremental <- ok (BlockTx.close block baseHash)
  ok (BlockTx.commit block)

  ok (Dao.readAddressMetadata dao addr) >>= (@?= h)
  full <- Dao.computeFullDbHash dao
  incremental @?= full

-- The exclusive commit path stages the same rows as the ordinary deployment
-- lock.
dbHashDeltaExclusiveDeployment :: Assertion
dbHashDeltaExclusiveDeployment = withDb $ \dao -> do
  let addr = addressOf (kAddress + 333)
  ok (Dao.writeAddressBalance dao addr 10000000)
  commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
    ok (InvokeTx.requestDeployContract tx addr (testDeployedHash "hashed deploy" 15) exclusiveFlags)
