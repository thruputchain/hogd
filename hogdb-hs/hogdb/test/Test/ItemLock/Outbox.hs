-- | The outbox key, change and lock: a port of
-- @hog_db/item_lock/outbox_lock_test.cc@.
module Test.ItemLock.Outbox (tests) where

import Control.Monad
import Hogd.Base.Int128 (Int128)
import Hogd.Protocol
import Hogdb.BlockTx (BlockTx)
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.Dao (Dao)
import Hogdb.Dao qualified as Dao
import Hogdb.InvokeTx (InvokeTx)
import Hogdb.InvokeTx qualified as InvokeTx
import Hogdb.ItemChange
import Hogdb.ItemLock qualified as L
import Hogdb.ItemLock.Context
import Hogdb.ItemLock.Outbox qualified as Outbox
import Hogdb.NetworkConfigParams (NetworkConfigParams)
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types hiding (isOutbox)
import Hogdb.Types qualified as Types
import Test.LockSupport
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao

kCostModel :: StorageCostModel
kCostModel = Cost.testCostModel 12000 10 8 7 1234

kHeight :: BlockHeight
kHeight = 2

-- The per-block message limit the lock-level tests run under.
kLimit :: Word32
kLimit = 8

owner :: Address
owner = makeAddressFromInt 0x0b0c

outboxKey :: ItemKey
outboxKey = makeOutboxItemKey owner

paramsWithLimit :: Word32 -> NetworkConfigParams
paramsWithLimit limit =
  case Params.setParam Params.statedDefaults ConfigParamID'kConfigParamMaxOutboundQueueBlockEntries (fromIntegral limit) of
    NetworkConfig'0 config -> Params.fromConfig config

contextWith :: Dao -> NetworkConfigParams -> LockContext
contextWith dao = mkLockContext dao kHeight outboxKey kCostModel

-- A context under the limit of 'kLimit'.
withCtx :: (Dao -> LockContext -> IO ()) -> IO ()
withCtx act = withDao $ \dao -> act dao (contextWith dao (paramsWithLimit kLimit))

-- A transaction holding n inserts.
inserts :: Word64 -> OutboxIt
inserts = OutboxIt

kBalance :: Int128
kBalance = 1000000

kProposal, kValidation :: BlockExecutionMode
kProposal = BlockExecutionMode'kBlockExecutionModeProposal
kValidation = BlockExecutionMode'kBlockExecutionModeValidation

kNoFlags :: StorageDeltaFlagSet
kNoFlags = 0

-- The fixture of OutboxBlockTest: a database in which the owner has a
-- balance.
withOwner :: (Dao -> IO ()) -> IO ()
withOwner act = withDao $ \dao -> do
  _ <- expectRight (Dao.writeAddressBalance dao owner kBalance)
  act dao

openBlock :: Dao -> BlockExecutionMode -> Word32 -> IO BlockTx
openBlock dao mode limit = BlockTx.newBlockTx dao kCostModel (\_ -> pure ()) kHeight mode (paramsWithLimit limit)

kDefaultLimit :: Word32
kDefaultLimit = 256

syncOk :: HasCallStack => InvokeTx -> IO ()
syncOk tx =
  InvokeTx.syncBalanceLocks tx False >>= \case
    Right () -> pure ()
    Left _ -> assertFailure "sync_balance_locks failed"

tests :: TestTree
tests =
  testGroup
    "Outbox"
    [ testGroup
        "OutboxKeyTest"
        [ testCase "DistinctFromOtherKeysOfTheSameAddress" $ do
            assertBool "is an outbox key" (Types.isOutbox outboxKey)
            outboxKey @?= makeOutboxItemKey owner
            assertBool "another address" (outboxKey /= makeOutboxItemKey (makeAddressFromInt 0x0b0d))
            assertBool "the replay cache key" (outboxKey /= makeReplayCacheItemKey owner)
            assertBool "the balance key" (outboxKey /= makeAddressBalanceItemKey owner)
            assertBool "a replay cache key is no outbox" (not (Types.isOutbox (makeReplayCacheItemKey owner)))
            show outboxKey @?= show owner ++ ":outbox"
        ]
    , testGroup
        "OutboxItTest"
        [ testCase "NarrowAlwaysCommutes" $ do
            later <- narrowed (outboxChange 3) (outboxChange 1)
            assertBool "not exclusive" (not (isExclusive later))
            assertBool "an outbox change" (isOutbox later)
        , testCase "NarrowRejectsADroppingCount" $ do
            -- The outbox is append-only: a forward push carries the running
            -- total, which never drops.  Only a rollback restores an earlier
            -- count.
            void (narrowed (outboxChange 4) (outboxChange 4))
            either (@?= EInvalidExecutorBehavior) (\_ -> assertFailure "a dropping count narrowed") $
              narrow (outboxChange 2) (outboxChange 4)
        ]
    , testGroup
        "OutboxLockTest"
        [ testCase "HoldsAndReleasesWithoutStorageCost" $ withCtx $ \_ ctx -> do
            lock <- Outbox.newOutboxLock
            let a = inserts 2
                b = inserts 1
            expectRight (Outbox.tryAtomicChangeLock lock Nothing (Just a) ctx) >>= (@?= 0)
            void (expectRight (Outbox.tryAtomicChangeLock lock Nothing (Just b) ctx))
            Outbox.heldMessageCount lock >>= (@?= 3)
            -- Grow a, then release it.
            let a2 = inserts 3
            void (expectRight (Outbox.tryAtomicChangeLock lock (Just a) (Just a2) ctx))
            Outbox.heldMessageCount lock >>= (@?= 4)
            void (expectRight (Outbox.tryAtomicChangeLock lock (Just a2) Nothing ctx))
            Outbox.heldMessageCount lock >>= (@?= 1)
        , testCase "RefusedPastTheBlockLimit" $ withCtx $ \_ ctx -> do
            lock <- Outbox.newOutboxLock
            let most = inserts (fromIntegral kLimit - 1)
            void (expectRight (Outbox.tryAtomicChangeLock lock Nothing (Just most) ctx))
            expectConflict DbConflictCode'CapacityExceeded (Outbox.tryAtomicChangeLock lock Nothing (Just (inserts 2))) ctx
            -- A refusal changes nothing.
            Outbox.heldMessageCount lock >>= (@?= fromIntegral kLimit - 1)
            let one = inserts 1
            void (expectRight (Outbox.tryAtomicChangeLock lock Nothing (Just one) ctx))
            Outbox.heldMessageCount lock >>= (@?= fromIntegral kLimit)
            -- Growing a held change past the limit is refused too.
            expectCode EConflict (Outbox.tryAtomicChangeLock lock (Just one) (Just (inserts 2)) ctx)
            Outbox.heldMessageCount lock >>= (@?= fromIntegral kLimit)
            -- Shrinking is always admitted.
            void (expectRight (Outbox.tryAtomicChangeLock lock (Just most) (Just (inserts 0)) ctx))
            Outbox.heldMessageCount lock >>= (@?= 1)
        , testCase "ZeroLimitAdmitsNoMessage" $ withDao $ \dao -> do
            lock <- Outbox.newOutboxLock
            let ctx = contextWith dao (paramsWithLimit 0)
            expectConflict DbConflictCode'CapacityExceeded (Outbox.tryAtomicChangeLock lock Nothing (Just (inserts 1))) ctx
            void (expectRight (Outbox.tryAtomicChangeLock lock Nothing (Just (inserts 0)) ctx))
        , testCase "ShrinkNeverChecksTheLimit" $ withCtx $ \dao ctx -> do
            lock <- Outbox.newOutboxLock
            let a = inserts 3
                b = inserts 2
            void (expectRight (Outbox.tryAtomicChangeLock lock Nothing (Just a) ctx))
            void (expectRight (Outbox.tryAtomicChangeLock lock Nothing (Just b) ctx))
            -- A shrink passes even where the limit is below what the outbox
            -- holds.
            let noLimit = contextWith dao (paramsWithLimit 0)
            void (expectRight (Outbox.tryAtomicChangeLock lock (Just b) Nothing noLimit))
            void (expectRight (Outbox.tryAtomicChangeLock lock (Just a) (Just (inserts 1)) noLimit))
            Outbox.heldMessageCount lock >>= (@?= 1)
        , testCase "CommittedCountIsTheSumWhateverTheCommitOrder" $ withCtx $ \_ ctx ->
            forM_ [[0, 1, 2], [2, 1, 0], [1, 2, 0]] $ \order -> do
              lock <- Outbox.newOutboxLock
              let txs = [inserts 2, inserts 1, inserts 4]
              forM_ txs $ \tx -> void (expectRight (Outbox.tryAtomicChangeLock lock Nothing (Just tx) ctx))
              forM_ order $ \i -> Outbox.commitChange lock 0 (txs !! i) >>= (@?= 0)
              Outbox.committedMessageCount lock >>= (@?= 7)
        ]
    , testGroup
        "OutboxItemLockTest"
        [ testCase "ConcurrentInsertersCommitWithoutCost" $ withCtx $ \_ ctx -> do
            lock <- L.newItemLockWithCost 0
            let a = outboxChange 1
                b = outboxChange 2
            expectRight (lockNew lock ctx a) >>= (@?= 0)
            expectRight (lockNew lock ctx b) >>= (@?= 0)
            expectRight (commit lock ctx b) >>= (@?= 0)
            expectRight (commit lock ctx a) >>= (@?= 0)
            L.innerOutboxLock lock >>= \case
              Nothing -> assertFailure "the item lock holds an outbox lock"
              Just outbox -> Outbox.committedMessageCount outbox >>= (@?= 3)
        , testCase "LimitHoldsAfterFinalize" $ withCtx $ \_ ctx -> do
            lock <- L.newItemLockWithCost 0
            let first = outboxChange (fromIntegral kLimit)
            void (expectRight (lockNew lock ctx first))
            void (expectRight (commit lock ctx first))
            L.isFinalized lock >>= assertBool "finalized"
            expectConflict DbConflictCode'CapacityExceeded (\c -> lockNew lock c (outboxChange 1)) ctx
        ]
    , testGroup
        "OutboxBlockTest"
        [ testCase "BlockWritesNothingAndChargesNothing" $ withOwner $ \dao -> do
            hashAtStart <- Dao.computeFullDbHash dao
            block <- openBlock dao kValidation kDefaultLimit
            tx1 <- InvokeTx.newInvokeTx block
            tx2 <- InvokeTx.newInvokeTx block
            expectRight (InvokeTx.requestOutbox tx1 outboxKey 1 kNoFlags)
            -- A later request carries every insert the transaction has made.
            expectRight (InvokeTx.requestOutbox tx1 outboxKey 2 kNoFlags)
            expectRight (InvokeTx.requestOutbox tx2 outboxKey 1 kNoFlags)
            syncOk tx1
            syncOk tx2
            expectRight (InvokeTx.commit tx2)
            expectRight (InvokeTx.commit tx1)
            expectRight (BlockTx.close block hashAtStart) >>= (@?= hashAtStart)
            expectRight (BlockTx.commit block)
            Dao.computeFullDbHash dao >>= (@?= hashAtStart)
            expectRight (Dao.readAddressBalance dao owner) >>= (@?= kBalance)
        , testCase "ProposerLeavesOutTransactionOverTheLimit" $ withOwner $ \dao -> do
            block <- openBlock dao kProposal 2
            BlockTx.maxOutboxBlockMessages block @?= 2
            overTheLimit block
        , -- A validator pushes each transaction once, with its final count,
          -- so it refuses at lock time exactly what takes the block past
          -- the limit.
          testCase "ValidatorRefusesTransactionOverTheLimit" $ withOwner $ \dao ->
            openBlock dao kValidation 2 >>= overTheLimit
        , testCase "ValidatorAcceptsBlockAtTheLimit" $ withOwner $ \dao -> do
            hashAtStart <- Dao.computeFullDbHash dao
            block <- openBlock dao kValidation 3
            tx1 <- InvokeTx.newInvokeTx block
            tx2 <- InvokeTx.newInvokeTx block
            expectRight (InvokeTx.requestOutbox tx1 outboxKey 2 kNoFlags)
            expectRight (InvokeTx.requestOutbox tx2 outboxKey 1 kNoFlags)
            syncOk tx1
            syncOk tx2
            expectRight (InvokeTx.commit tx2)
            expectRight (InvokeTx.commit tx1)
            void (expectRight (BlockTx.close block hashAtStart))
        , testCase "ForwardPushThatLowersTheCountIsInvalid" $ withOwner $ \dao -> do
            block <- openBlock dao kProposal kDefaultLimit
            tx <- InvokeTx.newInvokeTx block
            expectRight (InvokeTx.requestOutbox tx outboxKey 4 kNoFlags)
            expectCode EInvalidExecutorBehavior (InvokeTx.requestOutbox tx outboxKey 2 kNoFlags)
        , testCase "ZeroCountIsInvalid" $ withOwner $ \dao -> do
            block <- openBlock dao kValidation kDefaultLimit
            tx <- InvokeTx.newInvokeTx block
            expectCode EInvalidExecutorBehavior (InvokeTx.requestOutbox tx outboxKey 0 kNoFlags)
        , testCase "ExclusiveLockFlagIsDenied" $ withOwner $ \dao -> do
            block <- openBlock dao kProposal kDefaultLimit
            tx <- InvokeTx.newInvokeTx block
            expectCode EConflict (InvokeTx.requestOutbox tx outboxKey 1 1)
            InvokeTx.conflictReasonFor tx EConflict >>= (@?= DbConflictCode'ExclusiveLockDenied)
        , testCase "StorageKeyMapsToTheOutbox" $
            makeItemKey AddressAndKey {address = addressBytes owner, key = StorageKey'OutboundQueue} @?= outboxKey
        , testCase "RollbackReturnsCapacity" $ withOwner $ \dao -> do
            let blockLimit = 4
            block <- openBlock dao kProposal blockLimit
            tx1 <- InvokeTx.newInvokeTx block
            tx2 <- InvokeTx.newInvokeTx block
            expectRight (InvokeTx.requestOutbox tx1 outboxKey (blockLimit `div` 2) kNoFlags)
            depth <- InvokeTx.createSavepoint tx1
            expectRight (InvokeTx.requestOutbox tx1 outboxKey blockLimit kNoFlags)
            -- tx1 now holds the whole outbox.
            expectCode EConflict (InvokeTx.requestOutbox tx2 outboxKey 1 kNoFlags)
            InvokeTx.conflictReasonFor tx2 EConflict >>= (@?= DbConflictCode'CapacityExceeded)
            -- Discard what tx1 did since the savepoint.
            InvokeTx.rollbackToSavepoint tx1 (depth - 1)
            expectRight (InvokeTx.requestOutbox tx2 outboxKey 1 kNoFlags)
        ]
    ]
  where
    -- One transaction takes the whole limit of 2; another's single insert is
    -- then refused for capacity.
    overTheLimit block = do
      tx1 <- InvokeTx.newInvokeTx block
      tx2 <- InvokeTx.newInvokeTx block
      expectRight (InvokeTx.requestOutbox tx1 outboxKey 2 kNoFlags)
      InvokeTx.requestOutbox tx2 outboxKey 1 kNoFlags >>= \case
        Right () -> assertFailure "an insert past the limit was admitted"
        Left e -> InvokeTx.conflictReasonFor tx2 e >>= (@?= DbConflictCode'CapacityExceeded)
