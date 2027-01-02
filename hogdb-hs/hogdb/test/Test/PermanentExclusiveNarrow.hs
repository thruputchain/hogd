-- | Tolerated behaviour (WAI): the permanent-exclusive bit is a property of
-- the change a transaction actually commits, not a sticky property of the
-- key.  Ported from @permanent_exclusive_narrow_wai_test.cc@.
--
-- @StorageDeltaFlags::ExclusiveLock@ is defined by the protocol as a flag on
-- a /delta/.  A transaction that pushes a key twice -- once with the flag,
-- then again without it -- is not asking for the key to stay frozen; it
-- withdrew the request before committing.  'narrow' merges the earlier
-- reservation into the later change, promoting it to ordinary exclusivity,
-- but it does not carry permanence forward, and the lock publishes its
-- permanently exclusive final state only when the committed change still
-- carries the bit.
--
-- Consequence, exercised below: an @ExclusiveLock@ push followed by an
-- unflagged push to the same key in the same transaction finalizes as an
-- ordinary lock, so a later transaction in the same block can still modify
-- the key.  Each admission test is paired with a control in which the final
-- write keeps the flag and the later transaction is rejected with
-- @ExclusiveLockDenied@.
--
-- See: https://github.com/thruputchain/hogd/issues/3006
module Test.PermanentExclusiveNarrow (tests) where

import Control.Monad (void)
import Data.ByteString qualified as BS
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Base.Int128
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.BlockTx (BlockTx)
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.Dao (Dao)
import Hogdb.Dao qualified as Dao
import Hogdb.InvokeTx (InvokeTx)
import Hogdb.InvokeTx qualified as Tx
import Hogdb.ItemChange
import Hogdb.ItemLock qualified as L
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel (..))
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Test.AcctSupport
import Test.LockSupport (commit, contextFor, dummyKey, kTestCostModel, lockModify, lockNew, makeRcqInsertChange, narrowed)
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao (withDao)

tests :: TestTree
tests = testGroup "PermanentExclusiveNarrowWai" [changeAndLockTests, dbTests]

rcqInsertDelta :: Word8 -> RetrocausalQueueDelta
rcqInsertDelta value =
  RetrocausalQueueDelta
    { consume = RetrocausalQueueConsume'kRcqNoConsume
    , insert = RetrocausalQueueInsertDelta {added_entries = V.singleton (BS.singleton value)}
    , observed_concurrent_entries = V.empty
    }

kSnapshotExcess :: Int128
kSnapshotExcess = 1000

-- What an item priced above an nnint128 cost at the snapshot.
snapshotCost :: Int128
snapshotCost = fromIntegral (baseItemCost kTestCostModel) + kSnapshotExcess

changeAndLockTests :: TestTree
changeAndLockTests =
  testGroup
    "PermanentExclusiveNarrowWaiTest"
    [ --
      -- Layer 1: narrowing a change.
      --
      -- Narrowing lifts a later change to ordinary exclusivity so it cannot
      -- be interleaved with, but the permanent-exclusive request belongs to
      -- whichever change the transaction ends up committing.
      testCase "NarrowPropagatesExclusivityNotPermanence" $ do
        -- Same item type, compatible values: the earlier change being
        -- exclusive is enough to promote the later one, but permanence is
        -- not inherited.
        do
          let earlier = setPermanentExclusive (nnint128Change 100 (-10))
          later <- nnint128Change 100 (-20) `narrowed` earlier
          assertBool "exclusive" (isExclusive later)
          assertBool "not permanent" (not (isPermanentExclusive later))

        -- Type transition (the shape reported in #3006: a flagged bytestring
        -- write replaced by an unflagged retrocausal-queue write).
        do
          let earlier = setPermanentExclusive (bytesChange "frozen")
          later <- makeRcqInsertChange 0x51 >>= (`narrowed` earlier)
          assertBool "exclusive" (isExclusive later)
          assertBool "not permanent" (not (isPermanentExclusive later))

        -- The rule is last-write-wins, not "drop the bit": a later change
        -- that carries the flag itself keeps it, whether or not the earlier
        -- one had it.
        do
          let earlier = nnint128Change 100 (-10)
          later <- setPermanentExclusive (nnint128Change 200 (-20)) `narrowed` earlier
          assertBool "exclusive" (isExclusive later)
          assertBool "permanent" (isPermanentExclusive later)
    , --
      -- Layer 2: the item lock.
      --
      -- A permanent-exclusive change reserves a negative marginal cost -- it
      -- may hand back the item's snapshot cost because nothing else can
      -- re-grow the item in this block.  Narrowing down to an unflagged
      -- change rescinds that refund in the same step that it drops the
      -- freeze.
      testCase "PermanentExclusiveRefundRescindedWhenTxNarrowsDown" $ withDao $ \dao -> do
        let ctx = contextFor dao dummyKey
        lock <- L.newItemLockWithCost snapshotCost
        let flagged = setPermanentExclusive (nnint128Change 100 10)

        r1 <- lockNew lock ctx flagged
        assertEqual "a permanent-exclusive reservation may reserve the snapshot refund" (Right (-kSnapshotExcess)) r1

        narrowedDown <- nnint128Change 200 20 `narrowed` flagged
        assertBool "exclusive" (isExclusive narrowedDown)
        assertBool "not permanent" (not (isPermanentExclusive narrowedDown))

        r2 <- lockModify lock ctx flagged narrowedDown
        assertEqual "dropping the freeze also gives back the refund it paid for" (Right 0) r2
    , -- The finalized lock state follows the committed change: narrowed down
      -- to an unflagged change it is ordinarily finalized, and a later
      -- same-block change is admitted.  The control lock, committing the
      -- flagged change unchanged, rejects the identical follower.
      testCase "NarrowedDownCommitFinalizesOrdinaryLock" $ withDao $ \dao -> do
        let ctx = contextFor dao dummyKey
        lock <- L.newItemLockWithCost snapshotCost
        let flagged = setPermanentExclusive (nnint128Change 100 10)
        narrowedDown <- nnint128Change 200 20 `narrowed` flagged
        assertBool "not permanent" (not (isPermanentExclusive narrowedDown))

        void (expectOk "flagged reservation" (lockNew lock ctx flagged))
        void (expectOk "narrowed reservation" (lockModify lock ctx flagged narrowedDown))
        commit lock ctx narrowedDown >>= (@?= Right (-kSnapshotExcess))

        let follower = nnint128Change 200 1
        admitted <- lockNew lock ctx follower
        assertBool
          ("the committed change did not request a block-long freeze: " ++ statusText admitted)
          (either (const False) (const True) admitted)

        -- Control: the same flagged change, committed without being
        -- superseded, does freeze the item for the rest of the block.
        control <- L.newItemLockWithCost snapshotCost
        let controlFlagged = setPermanentExclusive (nnint128Change 100 10)
        void (expectOk "control reservation" (lockNew control ctx controlFlagged))
        commit control ctx controlFlagged >>= (@?= Right (-kSnapshotExcess))

        rejected <- lockNew control ctx (nnint128Change 100 1)
        assertBool "the control follower is rejected" (either (const True) (const False) rejected)
    ]

--------------------------------------------------------------------------------
-- Layer 3: whole-block behaviour through InvokeTx and BlockTx.

-- The cost model of the C++ fixture: the parameters it does not name are
-- zero.
fixtureCostModel :: StorageCostModel
fixtureCostModel =
  Cost.fromXdr
    StorageCostModelXdr
      { ext = ExtensionPoint'0
      , base_data_item_cost = 12000
      , bytestring_cost_per_byte = 10
      , base_contract_deployment_cost = 12000
      , contract_deployment_cost_per_byte = 10
      , auth_per_key_cost = 0
      , rcq_cost_per_entry = 0
      , replay_cache_cost_per_entry = 7
      , balance_cost = 0
      }

kWaiAddress :: Integer
kWaiAddress = 0xdeadbeef

-- A fresh database whose test address holds a balance and a deployment.  The
-- action gets the database, a way to open the proposal block at height 1 on
-- it, and the contract data key the test works on.
withFixture :: Integer -> (Dao -> IO BlockTx -> ItemKey -> IO a) -> IO a
withFixture offset act = withDao $ \dao -> withCommitWorker $ \submit -> do
  let addr = makeAddressFromInt (fromInteger (kWaiAddress + offset))
  expectOk "balance" (Dao.writeAddressBalance dao addr 10000000)
  expectOk
    "deployment"
    ( Dao.writeAddressMetadata
        dao
        addr
        DeployedContractHash
          { -- The C++ hashes the literal with its terminator.
            hash = sha256 "seed\0"
          , contract_size = 10
          , contract_type = ContractType'kRv32
          }
    )
  act
    dao
    (openBlock dao fixtureCostModel submit 1 BlockExecutionMode'kBlockExecutionModeProposal)
    (makeItemKeyFromInt addr 1)

-- Each subtransaction ends in a balance sync, mirroring
-- @HogDbExecutorRpc::try_push_new_subtransaction@.
sync :: HasCallStack => InvokeTx -> Assertion
sync tx =
  Tx.syncBalanceLocks tx False >>= \case
    Right () -> pure ()
    Left failure -> assertFailure ("sync_balance_locks: " ++ hogDbMessage (Tx.syncError failure))

-- A transaction that has to commit.
committing :: HasCallStack => BlockTx -> (InvokeTx -> IO ()) -> Assertion
committing blockTx requests = do
  tx <- Tx.newInvokeTx blockTx
  requests tx
  sync tx
  expectOk "commit" (Tx.commit tx)

-- A transaction whose request has to be refused because the item is frozen;
-- it goes away without committing.
deniedByExclusiveLock :: HasCallStack => BlockTx -> (InvokeTx -> IO (HogDbStatus ())) -> Assertion
deniedByExclusiveLock blockTx request = do
  tx <- Tx.newInvokeTx blockTx
  request tx >>= \case
    Right () -> assertFailure "the request was admitted"
    Left code -> Tx.conflictReasonFor tx code >>= (@?= DbConflictCode'ExclusiveLockDenied)
  Tx.abort tx

zeroHash :: StorageLongHash
zeroHash = BS.replicate 2048 0

closeAndCommit :: HasCallStack => BlockTx -> Assertion
closeAndCommit blockTx = do
  void (expectOk "close" (BlockTx.close blockTx zeroHash))
  expectOk "block commit" (BlockTx.commit blockTx)

dbTests :: TestTree
dbTests =
  testGroup
    "PermanentExclusiveNarrowWaiDbTest"
    [ -- #3006 as filed: a flagged bytestring write superseded by an unflagged
      -- RCQ write on the same key.  The second transaction is admitted, both
      -- entries land in the queue, and the incremental block hash still
      -- matches the hash recomputed from the committed state -- the outcome
      -- is a plain function of the block's transaction order, not a
      -- divergence.
      testCase "BytesExclusiveThenUnflaggedRcqAdmitsLaterTx" $ withFixture 421 $ \dao open rcqKey -> do
        baseHash <- Dao.computeFullDbHash dao
        blockTx <- open

        committing blockTx $ \tx -> do
          expectOk "flagged bytes" (Tx.requestBytes tx rcqKey (BS.singleton 0xa5) kExclusiveFlags)
          -- Supersedes the flagged write, flag included.
          expectOk "unflagged queue" (Tx.requestRetrocausalQueue tx rcqKey (rcqInsertDelta 0x51) kNoFlags)

        committing blockTx $ \tx ->
          expectOk
            "the committed change carried no ExclusiveLock request"
            (Tx.requestRetrocausalQueue tx rcqKey (rcqInsertDelta 0x52) kNoFlags)

        incremental <- expectOk "close" (BlockTx.close blockTx baseHash)
        expectOk "block commit" (BlockTx.commit blockTx)
        rehashed <- Dao.computeFullDbHash dao
        assertBool "both entries are hashed consistently; nothing diverges" (incremental == rehashed)

        stored <- expectOk "queue block" (Dao.readRetrocausalQueueBlock dao rcqKey 1)
        V.toList stored.entries @?= [BS.singleton 0x51, BS.singleton 0x52]
    , -- Control for the test above: keep the flag on the RCQ write that
      -- actually commits and the later transaction is rejected.
      testCase "BytesExclusiveThenFlaggedRcqBlocksLaterTx" $ withFixture 422 $ \dao open rcqKey -> do
        blockTx <- open

        committing blockTx $ \tx -> do
          expectOk "flagged bytes" (Tx.requestBytes tx rcqKey (BS.singleton 0xa5) kExclusiveFlags)
          expectOk "flagged queue" (Tx.requestRetrocausalQueue tx rcqKey (rcqInsertDelta 0x51) kExclusiveFlags)

        deniedByExclusiveLock blockTx $ \tx ->
          Tx.requestRetrocausalQueue tx rcqKey (rcqInsertDelta 0x52) kNoFlags

        closeAndCommit blockTx
        stored <- expectOk "queue block" (Dao.readRetrocausalQueueBlock dao rcqKey 1)
        V.length stored.entries @?= 1
    , -- The NNInt shape of the same thing (amendments on #3006): a flagged
      -- NNInt reservation superseded by an unflagged NNInt write in the same
      -- transaction.
      testCase "NNIntExclusiveThenUnflaggedWriteAdmitsLaterTx" $ withFixture 423 $ \dao open dataKey -> do
        blockTx <- open

        committing blockTx $ \tx -> do
          expectOk "flagged" (Tx.requestNNInt128SetAdd tx dataKey 0 100 kExclusiveFlags)
          expectOk "unflagged" (Tx.requestNNInt128SetAdd tx dataKey 0 200 kNoFlags)

        committing blockTx $ \tx ->
          expectOk "follower" (Tx.requestNNInt128SetAdd tx dataKey 0 1 kNoFlags)

        closeAndCommit blockTx
        Dao.readNNInt128 dao dataKey >>= (@?= Right 201)
    , -- Control: the flag stays on the NNInt write that commits.
      testCase "NNIntExclusiveOnCommittedWriteBlocksLaterTx" $ withFixture 424 $ \dao open dataKey -> do
        blockTx <- open

        committing blockTx $ \tx -> do
          expectOk "flagged" (Tx.requestNNInt128SetAdd tx dataKey 0 100 kExclusiveFlags)
          expectOk "flagged again" (Tx.requestNNInt128SetAdd tx dataKey 0 200 kExclusiveFlags)

        deniedByExclusiveLock blockTx $ \tx ->
          Tx.requestNNInt128SetAdd tx dataKey 0 1 kNoFlags

        closeAndCommit blockTx
        Dao.readNNInt128 dao dataKey >>= (@?= Right 200)
    , -- A flagged deletion superseded by an unflagged NNInt write behaves the
      -- same way; the type transition is not what matters, the committed
      -- flag is.
      testCase "DeleteExclusiveThenUnflaggedNNIntAdmitsLaterTx" $ withFixture 425 $ \dao open dataKey -> do
        blockTx <- open

        committing blockTx $ \tx -> do
          expectOk "flagged deletion" (Tx.requestDeletion tx dataKey kExclusiveFlags)
          expectOk "unflagged write" (Tx.requestNNInt128SetAdd tx dataKey 0 10 kNoFlags)

        committing blockTx $ \tx ->
          expectOk "follower" (Tx.requestNNInt128SetAdd tx dataKey 0 5 kNoFlags)

        closeAndCommit blockTx
        Dao.readNNInt128 dao dataKey >>= (@?= Right 15)
    , -- The invariant narrowing exists to protect: a rollback can never fail
      -- on a lock some other transaction took in the meantime.  Ordinary
      -- exclusivity is what keeps others out while the change is pending, so
      -- the pre-savepoint permanent-exclusive version is still there to
      -- restore -- and restoring it restores the freeze too.
      testCase "RollbackToSavepointRestoresPermanentExclusiveReservation" $ withFixture 426 $ \dao open dataKey -> do
        blockTx <- open

        do
          tx <- Tx.newInvokeTx blockTx
          -- Each subtransaction is a savepoint that ends in a balance sync.
          void (Tx.createSavepoint tx)
          expectOk "flagged" (Tx.requestNNInt128SetAdd tx dataKey 0 100 kExclusiveFlags)
          sync tx

          second <- Tx.createSavepoint tx
          expectOk "unflagged" (Tx.requestNNInt128SetAdd tx dataKey 0 200 kNoFlags)
          sync tx
          Tx.rollbackToSavepoint tx (second - 1)

          sync tx
          expectOk "commit" (Tx.commit tx)

        -- The restored version is the flagged one, so the freeze applies.
        deniedByExclusiveLock blockTx $ \tx ->
          Tx.requestNNInt128SetAdd tx dataKey 0 1 kNoFlags

        closeAndCommit blockTx
        Dao.readNNInt128 dao dataKey >>= (@?= Right 100)
    ]
