-- | The item lock state machine: a port of @hog_db/item_lock_test.cc@.
--
-- Not ported: the two cases the C++ itself disables (several transactions
-- changing one address's signers, which the auth lock does not support),
-- and the three that fault the n-th heap allocation, a C++ mechanism with
-- no counterpart here.
module Test.ItemLock (tests) where

import Control.Concurrent
import Control.Monad
import Data.ByteString qualified as BS
import Data.IORef
import Data.Vector qualified as V
import Hogd.Base.Int128
import Hogd.Protocol
import Hogdb.Dao (ItemLockCacheData (..), writeRetrocausalQueueBlock, writeRetrocausalQueueMetadata)
import Hogdb.Dao qualified as Dao
import Hogdb.ItemChange
import Hogdb.ItemLock qualified as L
import Hogdb.ItemLock.Balance qualified as Balance
import Hogdb.ItemLock.Context
import Hogdb.ItemLock.NNInt128 qualified as NNInt
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel (..))
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Test.LockSupport
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao

tests :: TestTree
tests =
  testGroup
    "ItemLock"
    [ basicTests
    , exclusiveTests
    , deletionTests
    , authTests
    , balanceCreditTests
    , rcqTests
    , rcqNarrowTests
    , raceTests
    , exclusivePricingTests
    ]

base :: Int128
base = fromIntegral kTestCostModel.baseItemCost

-- A test over a fresh database, with a context for the dummy key.
withCtx :: (LockContext -> IO ()) -> IO ()
withCtx act = withDao $ \dao -> act (contextFor dao dummyKey)

basicTests :: TestTree
basicTests =
  testGroup
    "basic"
    [ testCase "BasicUsage" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        let first = makeNNIntChange 100 10
            second = makeNNIntChange 100 20
            conflicting = makeNNIntChange 50 30
        lockNew lock ctx first >>= (@?= Right base)
        lockNew lock ctx second >>= (@?= Right base)
        r3 <- lockNew lock ctx conflicting
        assertBool "a different base conflicts" (not (isRight' r3))
        commit lock ctx second >>= (@?= Right base)
        commit lock ctx first >>= (@?= Right 0)
    , testCase "CommitChangeWithSnapshotCost" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 10000
        let first = makeNNIntChange 100 10
            second = makeNNIntChange 100 20
            third = makeNNIntChange 100 30
        lockNew lock ctx first >>= (@?= Right (base - 10000))
        lockNew lock ctx second >>= (@?= Right (base - 10000))
        commit lock ctx second >>= (@?= Right (base - 10000))
        lockNew lock ctx third >>= (@?= Right (base - 10000))
        commit lock ctx third >>= (@?= Right 0)
        commit lock ctx first >>= (@?= Right 0)
    , testCase "CommitChangeWithSnapshotCostReleaseNonPermamnentExclusive" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost (base + 1000)
        let first = makeNNIntChange 100 10
            second = makeNNIntChange 100 20
            third = makeNNIntChange 100 30
        lockNew lock ctx first >>= (@?= Right 0)
        lockNew lock ctx second >>= (@?= Right 0)
        commit lock ctx second >>= (@?= Right (-1000))
        lockNew lock ctx third >>= (@?= Right 0)
        commit lock ctx third >>= (@?= Right 0)
        commit lock ctx first >>= (@?= Right 0)
    , testCase "NNIntChangeBase" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        let first = makeNNIntChange 100 10
            second = makeNNIntChange 200 20
            secondCompat = makeNNIntChange 200 30
        lockNew lock ctx first >>= (@?= Right base)
        lockNew lock ctx second >>= assertBool "new base refused" . not . isRight'
        lockModify lock ctx first second >>= assertBool "unnarrowed change refused" . not . isRight'
        second' <- narrowed second first
        assertBool "narrowing made it exclusive" (isExclusive second')
        lockModify lock ctx first second' >>= (@?= Right base)
        lockNew lock ctx secondCompat >>= assertBool "exclusively held" . not . isRight'
        commit lock ctx second' >>= (@?= Right base)
        lockNew lock ctx secondCompat >>= (@?= Right base)
        commit lock ctx secondCompat >>= (@?= Right 0)
    , testCase "NNIntChangeExclusiveAfterCommit" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        let first = makeNNIntChange 100 10
            first2 = makeNNIntChange 100 20
            second = makeNNIntChange 200 20
        lockNew lock ctx first >>= (@?= Right base)
        commit lock ctx first >>= (@?= Right base)
        lockNew lock ctx second >>= assertBool "base fixed by the commit" . not . isRight'
        lockNew lock ctx first2 >>= (@?= Right base)
        lockModify lock ctx first2 second >>= assertBool "cannot change base" . not . isRight'
        first2' <- narrowed first2 second
        assertBool "exclusive" (isExclusive first2')
        lockModify lock ctx first2 first2' >>= assertBool "no exclusive after a commit" . not . isRight'
    , testCase "ChangeItemType" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        let first = makeNNIntChange 100 10
            second = makeBytestringChange [1, 2, 3]
        lockNew lock ctx first >>= (@?= Right base)
        lockNew lock ctx second >>= assertBool "type mismatch" . not . isRight'
        second' <- narrowed second first
        assertBool "exclusive" (isExclusive second')
        lockNew lock ctx second' >>= assertBool "held by another" . not . isRight'
        lockModify lock ctx first second' >>= (@?= Right (Cost.bytestringCost kTestCostModel 3))
        commit lock ctx second' >>= (@?= Right (Cost.bytestringCost kTestCostModel 3))
    , testCase "SeveralBytestringAcquires" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        let first = makeBytestringChange [1, 2, 3]
            second = makeBytestringChange [4, 5, 6, 7, 8]
            third = makeBytestringChange [7, 8, 9, 10, 11, 12, 13]
            cost = Cost.bytestringCost kTestCostModel
        lockNew lock ctx first >>= (@?= Right (cost 3))
        second' <- narrowed second first
        assertBool "exclusive" (isExclusive second')
        lockModify lock ctx first second' >>= (@?= Right (cost 5))
        third' <- narrowed third second'
        lockModify lock ctx second' third' >>= (@?= Right (cost 7))
        commit lock ctx third' >>= (@?= Right (cost 7))
        let postCommit = makeBytestringChange [7, 8, 9, 10, 11, 12, 13]
        lockNew lock ctx postCommit >>= (@?= Right (cost 7))
        commit lock ctx postCommit >>= (@?= Right 0)
        postCommitExclusive <- narrowed postCommit first
        assertBool "exclusive" (isExclusive postCommitExclusive)
        lockNew lock ctx postCommit >>= assertBool "same bytes admitted" . isRight'
        lockModify lock ctx postCommit postCommitExclusive >>= assertBool "no exclusive after a commit" . not . isRight'
    , testCase "FinalizeExclusive" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        let first = makeNNIntChange 100 10
        second <- narrowed (makeNNIntChange 200 20) first
        lockNew lock ctx first >>= (@?= Right base)
        lockModify lock ctx first second >>= assertBool "upgrade" . isRight'
        commit lock ctx second >>= (@?= Right base)
        Just inner <- L.innerNNInt128Lock lock
        NNInt.baseAndDelta inner >>= (@?= (200, 20))
    ]

exclusiveTests :: TestTree
exclusiveTests =
  testGroup
    "permanent exclusive"
    [ testCase "PermamentExclusiveInitial" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost (base + 1000)
        let first = setPermanentExclusive (makeNNIntChange 100 10)
        lockNew lock ctx first >>= (@?= Right (-1000))
        commit lock ctx first >>= (@?= Right (-1000))
    , testCase "PermamentExclusiveDowngrade" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost (base + 1000)
        let first = setPermanentExclusive (makeNNIntChange 100 10)
        second <- narrowed (makeNNIntChange 200 20) first
        lockNew lock ctx first >>= (@?= Right (-1000))
        lockModify lock ctx first second >>= (@?= Right 0)
        commit lock ctx second >>= (@?= Right (-1000))
    , testCase "PermamentExclusiveUpgradeDowngrade" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost (base + 1000)
        let first = makeNNIntChange 100 10
        third <- narrowed (makeNNIntChange 200 20) first
        let second = setPermanentExclusive third
        lockNew lock ctx first >>= (@?= Right 0)
        lockModify lock ctx first second >>= (@?= Right (-1000))
        lockModify lock ctx second third >>= (@?= Right 0)
        commit lock ctx third >>= (@?= Right (-1000))
    , testCase "PermamentExclusiveKeepsLock" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost (base + 1000)
        let first = setPermanentExclusive (makeNNIntChange 100 10)
            second = makeNNIntChange 100 20
        lockNew lock ctx first >>= (@?= Right (-1000))
        lockNew lock ctx second >>= assertBool "refused while held" . not . isRight'
        commit lock ctx first >>= (@?= Right (-1000))
        lockNew lock ctx second >>= assertBool "refused after the commit" . not . isRight'
    , testCase "ExclusiveCommitBasic" $ withCtx $ \ctx -> do
        let first = makeNNIntChange 100 10
        second <- narrowed (makeNNIntChange 200 20) first
        assertBool "exclusive" (isExclusive second)
        lock <- L.newItemLockWithCost 0
        void (expectRight (lockNew lock ctx first))
        void (expectRight (lockModify lock ctx first second))
        commit lock ctx second >>= (@?= Right base)
    , testCase "PermanentExclusiveCommitBasic" $ withCtx $ \ctx -> do
        let change = setPermanentExclusive (makeNNIntChange 100 10)
        assertBool "permanent" (isPermanentExclusive change)
        lock <- L.newItemLockWithCost (base + 1000)
        lockNew lock ctx change >>= (@?= Right (-1000))
        commit lock ctx change >>= (@?= Right (-1000))
    , testCase "ExclusiveNNIntFailedCommitAdmissionReturnsError" $ withCtx $ \ctx ->
        -- A change that is out of bounds on its own is refused as a shared
        -- reservation.  Flagged exclusive it is priced without its bounds
        -- being looked at, so the refusal comes at commit instead, and must
        -- leave the lock unpublished.
        forM_ [(0, -1), (-1, -1), (int128Max, 1)] $ \(b, d) -> do
          shared <- L.newItemLockWithCost 0
          expectConflict DbConflictCode'BoundsExceeded (\c -> lockNew shared c (makeNNIntChange b d)) ctx
          lock <- L.newItemLockWithCost 0
          let change = setPermanentExclusive (makeNNIntChange b d)
          void (expectRight (lockNew lock ctx change))
          expectConflict DbConflictCode'BoundsExceeded (\c -> commit lock c change) ctx
          L.isFinalized lock >>= (@?= False)
    , testCase "ExclusiveNNIntDowngradeToRegularRevalidates" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        let regular = makeNNIntChange 100 10
        void (expectRight (lockNew lock ctx regular))
        exclusive <- narrowed (makeNNIntChange 200 20) regular
        assertBool "exclusive" (isExclusive exclusive)
        void (expectRight (lockModify lock ctx regular exclusive))
        let peer = makeNNIntChange 100 5
        expectConflict DbConflictCode'ExclusiveLockDenied (\c -> lockNew lock c peer) ctx
        lockModify lock ctx exclusive regular >>= (@?= Right base)
        void (expectRight (lockNew lock ctx peer))
        void (expectRight (lockRelease lock ctx peer))
        commit lock ctx regular >>= (@?= Right base)
        Just inner <- L.innerNNInt128Lock lock
        NNInt.baseAndDelta inner >>= (@?= (100, 10))
    ]

deletionTests :: TestTree
deletionTests =
  testGroup
    "deletion"
    [ testCase "DeletionChange" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        lockNew lock ctx deletionChange >>= (@?= Right 0)
        lockModify lock ctx deletionChange deletionChange >>= (@?= Right 0)
        lockNew lock ctx deletionChange >>= (@?= Right 0)
        commit lock ctx deletionChange >>= (@?= Right 0)
        commit lock ctx deletionChange >>= (@?= Right 0)
    , testCase "DeletionChangeReleaseCost" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 100
        lockNew lock ctx deletionChange >>= (@?= Right 0)
        lockNew lock ctx deletionChange >>= (@?= Right 0)
        commit lock ctx deletionChange >>= (@?= Right (-100))
        commit lock ctx deletionChange >>= (@?= Right 0)
    , testCase "DeletionChangePermamentExclusiveRelease" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 100
        let first = setPermanentExclusive deletionChange
        lockNew lock ctx first >>= (@?= Right (-100))
        lockNew lock ctx deletionChange >>= assertBool "refused" . not . isRight'
        commit lock ctx first >>= (@?= Right (-100))
    ]

authTests :: TestTree
authTests =
  testGroup
    "auth data"
    [ testCase "BaseDataConflict" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        let first = authDataChange (makeAuthDataChange [(0, makeTestPkConfig 1 100)])
            second = authDataChange (makeAuthDataChange [(1, makeTestPkConfig 2 100)])
        lockNew lock ctx first >>= (@?= Right (Cost.authDataCost kTestCostModel 1))
        lockNew lock ctx second >>= assertBool "another transaction" . not . isRight'
        lockModify lock ctx first second >>= assertBool "another base" . not . isRight'
        commit lock ctx first >>= (@?= Right (Cost.authDataCost kTestCostModel 1))
    , testCase "AuthAddKey" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        let change = authDataChange (setNewPk 1 (makeTestPkConfig 2 100) (makeAuthDataChange [(0, makeTestPkConfig 1 100)]))
        lockNew lock ctx change >>= (@?= Right (Cost.authDataCost kTestCostModel 2))
        commit lock ctx change >>= (@?= Right (Cost.authDataCost kTestCostModel 2))
    , testCase "ChangeKey" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        let change = authDataChange (setNewPk 0 (makeTestPkConfig 2 100) (makeAuthDataChange [(0, makeTestPkConfig 1 100)]))
        lockNew lock ctx change >>= (@?= Right (Cost.authDataCost kTestCostModel 1))
        commit lock ctx change >>= (@?= Right (Cost.authDataCost kTestCostModel 1))
    ]

balanceCreditTests :: TestTree
balanceCreditTests =
  testGroup
    "balance"
    [ testCase "MissingBalanceSnapshotIsFresh" $ withBalance Nothing $ \lock ctx -> do
        -- A missing balance must not be taken for a huge negative base with
        -- nearly unlimited room to add.
        void (expectRight (lockNew lock ctx (balanceChange int128Max)))
        lockNew lock ctx (balanceChange (Cost.balanceCost kTestCostModel))
          >>= assertBool "no room left" . not . isRight'
    , testCase "BalanceCreditIsTheFirstCommitOnALockNobodyHolds" $ withBalance (Just 1000) $ \lock ctx -> do
        L.isFinalized lock >>= (@?= False)
        expectRight (L.commitBalanceCredit lock 50 ctx)
        L.isFinalized lock >>= (@?= True)
        Just balance <- L.innerBalanceLock lock
        Balance.buildResult balance ctx >>= (@?= 1050)
        -- The credit took no add capacity.
        Balance.addCapacity balance >>= (@?= int128ToWord128 (int128Max - 1000))
        let debit = balanceChange (-1000)
        void (expectRight (lockNew lock ctx debit))
        void (expectRight (commit lock ctx debit))
        Balance.buildResult balance ctx >>= (@?= 50)
    , testCase "BalanceCreditIgnoresWhatOtherTransactionsReserved" $ withBalance (Just (int128Max - 100)) $ \lock ctx -> do
        let reserved = balanceChange 100
        void (expectRight (lockNew lock ctx reserved))
        lockNew lock ctx (balanceChange 60) >>= assertBool "a reservation is refused" . not . isRight'
        L.isFinalized lock >>= (@?= False)
        expectRight (L.commitBalanceCredit lock 60 ctx)
        L.isFinalized lock >>= (@?= True)
        void (expectRight (lockRelease lock ctx reserved))
        Just balance <- L.innerBalanceLock lock
        Balance.buildResult balance ctx >>= (@?= int128Max - 40)
        Balance.addCapacity balance >>= (@?= 100)
    , testCase "BalanceCreditPastTheMaximumIsRefused" $ withBalance (Just (int128Max - 9)) $ \lock ctx -> do
        expectConflict DbConflictCode'Overflow (L.commitBalanceCredit lock 10) ctx
        L.isFinalized lock >>= (@?= False)
        expectRight (L.commitBalanceCredit lock 9 ctx)
        Just balance <- L.innerBalanceLock lock
        Balance.buildResult balance ctx >>= (@?= int128Max)
    , testCase "BalanceCreditPastTheMaximumLeavesWhatOthersReserved" $ withBalance (Just (int128Max - 9)) $ \lock ctx -> do
        let reserved = balanceChange (-5)
        void (expectRight (lockNew lock ctx reserved))
        expectConflict DbConflictCode'Overflow (L.commitBalanceCredit lock 10) ctx
        L.isFinalized lock >>= (@?= False)
        void (expectRight (commit lock ctx reserved))
        Just balance <- L.innerBalanceLock lock
        Balance.buildResult balance ctx >>= (@?= int128Max - 14)
    , testCase "BalanceCreditOnALockOfAnotherTypeIsRefused" $ withDao $ \dao -> do
        lock <- L.newItemLock (0, CachedBalance (Just 1000))
        let ctx = contextFor dao balanceKey
            other = contextFor dao dummyKey
            bytes = makeBytestringChange [1, 2, 3]
        void (expectRight (lockNew lock other bytes))
        expectConflict DbConflictCode'TypeMismatch (L.commitBalanceCredit lock 50) ctx
        L.isFinalized lock >>= (@?= False)
        void (expectRight (commit lock other bytes))
        L.isFinalized lock >>= (@?= True)
        expectConflict DbConflictCode'TypeMismatch (L.commitBalanceCredit lock 50) ctx
    ]
  where
    withBalance snapshot act = withDao $ \dao -> do
      lock <- L.newItemLock (0, CachedBalance snapshot)
      act lock (contextFor dao balanceKey)

rcqTests :: TestTree
rcqTests =
  testGroup
    "retrocausal queue"
    [ testCase "ConcurrentRCQReadReturnsNulloptUntilCommit" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        first <- makeRcqInsertChange 0x01
        second <- makeRcqInsertChange 0x02
        void (expectRight (lockNew lock ctx first))
        void (expectRight (lockNew lock ctx second))
        L.getConcurrentEntry lock 0 >>= (@?= Nothing)
        L.getConcurrentEntry lock 1 >>= (@?= Nothing)
        commit lock ctx first >>= (@?= Right (Cost.retrocausalQueueCost kTestCostModel 1))
        L.getConcurrentEntry lock 0 >>= (@?= Just (BS.singleton 0x01))
        L.getConcurrentEntry lock 1 >>= (@?= Nothing)
        commit lock ctx second >>= (@?= Right 1)
        L.getConcurrentEntry lock 0 >>= (@?= Just (BS.singleton 0x01))
        L.getConcurrentEntry lock 1 >>= (@?= Just (BS.singleton 0x02))
    , testCase "ConcurrentRCQReadHidesPermanentExclusiveInsert" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        insert <- setPermanentExclusive <$> makeRcqInsertChange 0x01
        void (expectRight (lockNew lock ctx insert))
        void (expectRight (commit lock ctx insert))
        -- No later transaction in the block can observe this entry.
        L.getConcurrentEntry lock 0 >>= (@?= Nothing)
        observation <- makeRcqObservationChange 0x01
        lockNew lock ctx observation >>= assertBool "observation refused" . not . isRight'
    , testCase "ConcurrentRCQReadShowsOrdinaryExclusiveInsert" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        flagged <- setPermanentExclusive <$> makeRcqInsertChange 0x01
        narrowed' <- makeRcqInsertChange 0x01 >>= (`narrowed` flagged)
        assertBool "exclusive" (isExclusive narrowed')
        assertBool "not permanent" (not (isPermanentExclusive narrowed'))
        void (expectRight (lockNew lock ctx flagged))
        void (expectRight (lockModify lock ctx flagged narrowed'))
        void (expectRight (commit lock ctx narrowed'))
        L.getConcurrentEntry lock 0 >>= (@?= Just (BS.singleton 0x01))
        observation <- makeRcqObservationChange 0x01
        lockNew lock ctx observation >>= assertBool "observation admitted" . isRight'
    , testCase "EmptyRCQEntryCommitDoesNotCrash" $ withCtx $ \ctx -> do
        change <- rcqChange (set @"insert" RetrocausalQueueInsertDelta {added_entries = V.singleton BS.empty} emptyRcqDelta)
        lock <- L.newItemLockWithCost 0
        void (expectRight (lockNew lock ctx change))
        commit lock ctx change >>= (@?= Right (Cost.retrocausalQueueCost kTestCostModel 1))
    , testCase "RCQDroppedConsumeKeepsConsumerSlotUntilCommit" $ withCtx $ \ctx -> do
        let makeConsume = rcqChange (set @"consume" (consumeDelta 0 0 []) emptyRcqDelta)
            makeDropped earlier = makeRcqInsertChange 0x02 >>= (`narrowed` earlier)
        lock <- L.newItemLockWithCost 0
        child <- makeConsume
        void (expectRight (lockNew lock ctx child))
        root <- makeDropped child
        void (expectRight (lockModify lock ctx child root))
        other <- makeConsume
        lockNew lock ctx other
          >>= assertBool "the slot was released while a savepoint still consumes" . not . isRight'
        void (expectRight (lockModify lock ctx root child))
        lockNew lock ctx other >>= assertBool "slot still held" . not . isRight'
        rootAgain <- makeDropped child
        void (expectRight (lockModify lock ctx child rootAgain))
        void (expectRight (commit lock ctx rootAgain))
        lockNew lock ctx other
          >>= assertBool "a transaction that committed without consuming kept the slot" . isRight'
    , testCase "FailedRCQExclusiveUpgradeIsFailureAtomic" $ withDao $ \dao -> do
        let key = makeItemKeyFromInt (makeAddressFromInt 42) 3152
            consumedEntry = BS.singleton 0x11
            insertedEntry = BS.singleton 0x22
            metadata =
              RetrocausalQueueMetadata
                { consume_state = RetrocausalQueuePastBlockConsumeDelta 0 0
                , max_live_block_num = 1
                , live_entries = 1
                }
        expectRight (writeRetrocausalQueueMetadata dao key metadata)
        expectRight (writeRetrocausalQueueBlock dao key RetrocausalQueueBlock {entries = V.singleton consumedEntry, block_number = 1})
        void (expectRight (Dao.commit dao))
        let ctx = contextAt dao 1 key
        lock <- L.newItemLock (Cost.retrocausalQueueCost kTestCostModel 1, CachedRCQ)
        void (expectRight (lockNew lock ctx deletionChange))
        -- Recreate the queue, consuming as a current-block entry one that
        -- this transaction did not add: invalid under an exclusive lock.
        recreated <-
          rcqChange
            RetrocausalQueueDelta
              { consume = consumeDelta 1 0 [consumedEntry]
              , insert = RetrocausalQueueInsertDelta {added_entries = V.singleton insertedEntry}
              , observed_concurrent_entries = V.empty
              }
            >>= (`narrowed` deletionChange) . setPermanentExclusive
        assertBool "permanent" (isPermanentExclusive recreated)
        expectCode EInvalidExecutorBehavior (lockModify lock ctx deletionChange recreated)
        -- The refused upgrade left the deletion lock in place.
        lockModify lock ctx deletionChange deletionChange >>= assertBool "deletion still held" . isRight'
    ]

rcqNarrowTests :: TestTree
rcqNarrowTests =
  testGroup
    "retrocausal queue narrowing"
    [ testCase "RCQNarrowAcceptsShrinkingInserts" $ do
        first <- inserts [0x0A, 0x0B]
        second <- inserts [0x0B]
        assertBool "accepted" (isRight' (narrow second first))
    , testCase "RCQNarrowAcceptsShrinkToEmpty" $ do
        first <- inserts [0x0A]
        second <- rcqChange emptyRcqDelta
        assertBool "accepted" (isRight' (narrow second first))
    , testCase "RCQNarrowAcceptsReplaceAfterPastConsume" $ do
        first <- rcqChange (set @"consume" (consumeDelta 3 1 []) emptyRcqDelta)
        second <- rcqChange (set @"consume" RetrocausalQueueConsume'kRcqReplace (insertDelta [0x0A]))
        assertBool "accepted" (isRight' (narrow second first))
    , testCase "RCQNarrowAcceptsReplaceDroppingSelfConsume" $ do
        first <- rcqChange (set @"consume" (RetrocausalQueueConsume'kRcqReplaceConsume V.empty) emptyRcqDelta)
        second <- rcqChange (set @"consume" RetrocausalQueueConsume'kRcqReplace emptyRcqDelta)
        assertBool "accepted" (isRight' (narrow second first))
    , testCase "RCQNarrowRejectsUndoingReplace" $ do
        first <- rcqChange (set @"consume" RetrocausalQueueConsume'kRcqReplace emptyRcqDelta)
        second <- rcqChange emptyRcqDelta
        either Just (const Nothing) (narrow second first) @?= Just EInvalidExecutorBehavior
    , testCase "RCQNarrowRejectsReplaceDroppingConcurrentConsumes" $ do
        first <- rcqChange (set @"consume" (consumeDelta 0 0 [BS.singleton 0x0A]) emptyRcqDelta)
        second <- rcqChange (set @"consume" RetrocausalQueueConsume'kRcqReplace emptyRcqDelta)
        either Just (const Nothing) (narrow second first) @?= Just EInvalidExecutorBehavior
    , testCase "RCQNarrowMaxInsertCountTracksAcrossMultipleNarrows" $ do
        c1 <- inserts [0x01, 0x02, 0x03]
        c2 <- inserts [0x03] >>= (`narrowed` c1)
        c3 <- inserts [0x03, 0x04, 0x05, 0x06] >>= (`narrowed` c2)
        fmap rcqMaxInsertCount (asRetrocausalQueue c2) @?= Just 3
        fmap rcqMaxInsertCount (asRetrocausalQueue c3) @?= Just 4
    , testCase "RCQNarrowAcceptsDroppingAConsumeOfNoCurrentBlockEntries" $ do
        first <- rcqChange (set @"consume" (consumeDelta 0 0 []) emptyRcqDelta)
        second <- inserts [0x0B] >>= (`narrowed` first)
        assertBool "not exclusive" (not (isExclusive second))
    , testCase "RCQNarrowRejectsDroppingCurrentBlockConsumes" $ do
        first <- rcqChange (set @"consume" (consumeDelta 0 0 [BS.singleton 0x0A]) emptyRcqDelta)
        second <- inserts [0x0B]
        either Just (const Nothing) (narrow second first) @?= Just EInvalidExecutorBehavior
    ]
  where
    insertDelta ws = set @"insert" RetrocausalQueueInsertDelta {added_entries = V.fromList (map BS.singleton ws)} emptyRcqDelta
    inserts = rcqChange . insertDelta

-- The C++ runs these to give a race detector something to see.  Here every
-- operation on a lock runs under its mutex, so they check instead that
-- concurrent callers get coherent answers.
raceTests :: TestTree
raceTests =
  testGroup
    "concurrency"
    [ testCase "ConcurrentRCQReadDoesNotTouchUncommittedVariant" $ withCtx $ \ctx ->
        replicateM_ 50 $ do
          lock <- L.newItemLockWithCost 0
          stop <- newIORef False
          readerDone <- newEmptyMVar
          _ <- forkIO $ do
            let loop = do
                  L.getConcurrentEntry lock 0 >>= (@?= Nothing)
                  done <- readIORef stop
                  unless done loop
            loop
            putMVar readerDone ()
          replicateM_ 200 $ do
            change <- makeRcqInsertChange 0x42
            void (expectRight (lockNew lock ctx change))
            void (expectRight (lockRelease lock ctx change))
          writeIORef stop True
          takeMVar readerDone
    , testCase "FinalizedFastPathRelaxedLoadDataRace" $ withCtx $ \ctx ->
        replicateM_ 500 $ do
          lock <- L.newItemLockWithCost 0
          finalized <- newEmptyMVar
          done <- newEmptyMVar
          _ <- forkIO $ do
            let a = makeNNIntChange 100 10
            void (expectRight (lockNew lock ctx a))
            void (expectRight (commit lock ctx a))
            putMVar finalized ()
          _ <- forkIO $ do
            takeMVar finalized
            r <- lockNew lock ctx (makeNNIntChange 100 20)
            putMVar done r
          takeMVar done >>= assertBool "compatible change admitted" . isRight'
    , testCase "ConcurrentNonexclusiveCommitSingleFinalizer" $ withCtx $ \ctx ->
        replicateM_ 50 $ do
          let threads = 64
              snapshotCost = 50000
          lock <- L.newItemLockWithCost snapshotCost
          replicateM_ threads (lockNew lock ctx deletionChange >>= (@?= Right 0))
          start <- newEmptyMVar
          results <- replicateM threads $ do
            out <- newEmptyMVar
            _ <- forkIO (readMVar start >> commit lock ctx deletionChange >>= putMVar out)
            pure out
          putMVar start ()
          costs <- mapM takeMVar results
          -- Exactly one commit finalizes the lock and gets the refund.
          length (filter (== Right (negate snapshotCost)) costs) @?= 1
          length (filter (== Right 0) costs) @?= threads - 1
    , testCase "ExclusiveCommitWhileReservationsRace" $ withCtx $ \ctx ->
        replicateM_ 50 $ do
          lock <- L.newItemLockWithCost 0
          let first = makeNNIntChange 100 10
          second <- narrowed (makeNNIntChange 200 20) first
          void (expectRight (lockNew lock ctx first))
          void (expectRight (lockModify lock ctx first second))
          cost <- racingProbes lock ctx (makeNNIntChange 50 5) (commit lock ctx second)
          cost @?= Right base
    , testCase "PermanentExclusiveCommitWhileReservationsRace" $ withCtx $ \ctx ->
        replicateM_ 50 $ do
          lock <- L.newItemLockWithCost (base + 1000)
          let change = setPermanentExclusive (makeNNIntChange 100 10)
          void (expectRight (lockNew lock ctx change))
          cost <- racingProbes lock ctx (makeNNIntChange 50 5) (commit lock ctx change)
          cost @?= Right (-1000)
    , testCase "StaleUncommittedReadCannotBypassPermanentExclusive" $ withCtx $ \ctx ->
        replicateM_ 50 $ do
          let payload = replicate 1024 0x5a
              exclusive = setPermanentExclusive (makeBytestringChange payload)
          lock <- L.newItemLockWithCost 0
          void (expectRight (lockNew lock ctx exclusive))
          accepted <- newIORef False
          start <- newEmptyMVar
          racers <- replicateM 16 $ do
            done <- newEmptyMVar
            _ <- forkIO $ do
              readMVar start
              let loop = do
                    r <- lockNew lock ctx (makeBytestringChange payload)
                    finalized <- L.isFinalized lock
                    if
                        | isRight' r -> writeIORef accepted True
                        | finalized -> pure ()
                        | otherwise -> yield >> loop
              loop
              putMVar done ()
            pure done
          putMVar start ()
          void (expectRight (commit lock ctx exclusive))
          mapM_ takeMVar racers
          readIORef accepted >>= assertBool "a reservation got past a permanently exclusive lock" . not
    ]
  where
    -- Run the action while other threads keep trying to reserve and release
    -- a change that cannot be admitted alongside it.
    racingProbes lock ctx probe action = do
      stop <- newIORef False
      probes <- replicateM 8 $ do
        done <- newEmptyMVar
        _ <- forkIO $ do
          let loop = do
                r <- lockNew lock ctx probe
                when (isRight' r) (void (lockRelease lock ctx probe))
                finished <- readIORef stop
                unless finished (yield >> loop)
          loop
          putMVar done ()
        pure done
      result <- action
      writeIORef stop True
      mapM_ takeMVar probes
      pure result

exclusivePricingTests :: TestTree
exclusivePricingTests =
  testGroup
    "exclusive pricing"
    [ testCase "ExclusiveDeployContractIsPricedAndBlocksPeers" $ withCtx $ \ctx -> do
        let size = 40
            deployCost = Cost.deploymentCost kTestCostModel (makeDeployedHash 0xD0 size)
        assertBool "priced" (deployCost > 0)
        lock <- L.newItemLockWithCost 0
        let exclusive = setPermanentExclusive (makeDeployChange 0xD0 size)
        lockNew lock ctx exclusive >>= (@?= Right deployCost)
        expectConflict DbConflictCode'ExclusiveLockDenied (\c -> lockNew lock c (makeDeployChange 0xD0 size)) ctx
        commit lock ctx exclusive >>= (@?= Right deployCost)
        L.isFinalized lock >>= (@?= True)
        L.lockKind lock >>= (@?= L.KindNewDeployment)
        expectConflict DbConflictCode'ExclusiveLockDenied (\c -> lockNew lock c (makeDeployChange 0xD0 size)) ctx
    , testCase "ExclusiveDeployContractBlockedByExistingHolder" $ withCtx $ \ctx -> do
        lock <- L.newItemLockWithCost 0
        let held = makeDeployChange 0xD3 8
        void (expectRight (lockNew lock ctx held))
        expectConflict
          DbConflictCode'ExclusiveLockDenied
          (\c -> lockNew lock c (setPermanentExclusive (makeDeployChange 0xD3 8)))
          ctx
        void (expectRight (commit lock ctx held))
        L.isFinalized lock >>= (@?= True)
    , testCase "ExclusiveDeployContractReportsRefundAgainstSnapshotCost" $ withCtx $ \ctx -> do
        let deployCost = Cost.deploymentCost kTestCostModel (makeDeployedHash 0xD4 4)
        lock <- L.newItemLockWithCost (deployCost + 5000)
        let exclusive = setPermanentExclusive (makeDeployChange 0xD4 4)
        lockNew lock ctx exclusive >>= (@?= Right (-5000))
        commit lock ctx exclusive >>= (@?= Right (-5000))
    , testCase "ExclusiveCommitIsFirstOnTheTypedLock" $ withDao $ \dao -> do
        -- An exclusive change reserved as the item's only holder, so it
        -- must be the typed lock's first commit: the queue lock settles the
        -- snapshot cost on whichever commit reaches it first.  A second
        -- transaction waits for the lock to finalize and then commits; its
        -- commit must not overtake the exclusive one.
        let model = Cost.testCostModel 12000 10 8 7 1234
            snapshotCost = 12400
            key = makeItemKeyFromInt (makeAddressFromInt 4983) 0
            ctx = mkLockContext dao 0 key model (contextFor dao key).params
        Cost.bytestringCost model 40 @?= snapshotCost
        replicateM_ 200 $ do
          lock <- L.newItemLockWithCost snapshotCost
          void (expectRight (lockNew lock ctx deletionChange))
          inserted <- makeRcqInsertChange 0xa1 >>= (`narrowed` deletionChange)
          assertBool "exclusive" (isExclusive inserted && not (isPermanentExclusive inserted))
          void (expectRight (lockModify lock ctx deletionChange inserted))
          otherCharge <- newEmptyMVar
          _ <- forkIO $ do
            let wait = L.isFinalized lock >>= \f -> unless f (yield >> wait)
            wait
            shared <- makeRcqInsertChange 0xb2
            void (expectRight (lockNew lock ctx shared))
            commit lock ctx shared >>= putMVar otherCharge
          commit lock ctx inserted >>= (@?= Right (12008 - 12400))
          takeMVar otherCharge >>= (@?= Right 8)
    ]
