-- | What a retrocausal queue lock reserves and charges, through the item
-- lock and a real database: a port of
-- @hog_db/item_lock/retrocausal_queue_lock_test.cc@.
module Test.ItemLock.RetrocausalQueue (tests) where

import Control.Concurrent
import Control.Monad
import Data.ByteString qualified as BS
import Data.List (permutations)
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Base.Int128
import Hogd.Protocol
import Hogdb.Dao hiding (commit)
import Hogdb.ItemChange
import Hogdb.ItemLock (ItemLock)
import Hogdb.ItemLock qualified as L
import Hogdb.ItemLock.Context
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Test.LockSupport (consumeDelta, emptyRcqDelta, expectRight, isRight', narrowed, rcqChange)
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao

model :: StorageCostModel
model = Cost.testCostModel 12000 10 8 7 1234

key :: ItemKey
key = makeItemKeyFromInt (makeAddressFromInt 0x4977) 1

context :: Dao -> LockContext
context dao = mkLockContext dao 2 key model Params.defaultParams

entries :: [Word8] -> V.Vector QueueEntry
entries = V.fromList . map BS.singleton

deltaWithInserts :: [Word8] -> RetrocausalQueueDelta
deltaWithInserts tags = set @"insert" RetrocausalQueueInsertDelta {added_entries = entries tags} emptyRcqDelta

-- Changes carry a mutable cell, so a test describes each as the action
-- that makes it.
insert, observe :: [Word8] -> IO ItemChange
insert = rcqChange . deltaWithInserts
observe tags = rcqChange (set @"observed_concurrent_entries" (entries tags) emptyRcqDelta)

-- Consume every stored block up to a number, and some current-block
-- entries.
consume :: Word64 -> [Word8] -> IO ItemChange
consume drained tags = rcqChange (set @"consume" (consumeDelta drained 0 (map BS.singleton tags)) emptyRcqDelta)

emptyDelta :: IO ItemChange
emptyDelta = rcqChange emptyRcqDelta

insertAndConsume :: Word64 -> [Word8] -> [Word8] -> IO ItemChange
insertAndConsume drained inserted consumedAgain =
  rcqChange (set @"consume" (consumeDelta drained 0 (map BS.singleton consumedAgain)) (deltaWithInserts inserted))

-- Consume some entries of the first stored block, and insert.
consumeStoredAndInsert :: Word64 -> [Word8] -> IO ItemChange
consumeStoredAndInsert stored tags = rcqChange (set @"consume" (consumeDelta 0 stored []) (deltaWithInserts tags))

seedBytestring :: Dao -> Int -> IO ()
seedBytestring dao n = expectRight (writeBytes dao key (BS.replicate n 0x42))

seedNNInt :: Dao -> Int128 -> IO ()
seedNNInt dao v = expectRight (writeNNInt128 dao key v)

-- One stored block holding the given entries.
seedQueue :: Dao -> [Word8] -> IO ()
seedQueue dao tags = do
  expectRight $
    writeRetrocausalQueueMetadata
      dao
      key
      RetrocausalQueueMetadata
        { consume_state = RetrocausalQueuePastBlockConsumeDelta 0 0
        , max_live_block_num = 1
        , live_entries = fromIntegral (length tags)
        }
  expectRight (writeRetrocausalQueueBlock dao key RetrocausalQueueBlock {entries = entries tags, block_number = 1})

-- The item as a block finds it.
snapshot :: Dao -> IO (Int128, ItemLockCacheData)
snapshot dao =
  getChargedStorageCostAndCacheData dao key model >>= \case
    Right s -> pure s
    Left e -> do
      e @?= ENotFound
      pure (0, CacheNone)

snapshotPrice :: Dao -> IO Int128
snapshotPrice dao = fst <$> snapshot dao

newLock :: Dao -> IO ItemLock
newLock dao = snapshot dao >>= L.newItemLock

reserve :: Dao -> ItemLock -> ItemChange -> IO Int128
reserve dao lock change = expectRight (L.tryAtomicChangeLock lock Nothing (Just change) (context dao))

commit :: Dao -> ItemLock -> ItemChange -> IO Int128
commit dao lock change = expectRight (L.commitChange lock change (context dao))

-- Whether every transaction reserves before the first commits, or each
-- reserves only after its predecessor has committed.
data Admission = UpFront | JustInTime
  deriving (Eq, Show)

data Booked = Booked {reserved :: [Int128], charged :: [Int128]}
  deriving (Eq, Show)

-- Run transactions against a fresh lock, in commit order.
book :: Dao -> [ItemChange] -> Admission -> IO Booked
book dao inCommitOrder admission = do
  lock <- newLock dao
  case admission of
    UpFront -> do
      rs <- mapM (reserve dao lock) inCommitOrder
      cs <- mapM (commit dao lock) inCommitOrder
      pure (Booked rs cs)
    JustInTime -> do
      pairs <- forM inCommitOrder $ \change -> do
        r <- reserve dao lock change
        c <- commit dao lock change
        pure (r, c)
      pure (Booked (map fst pairs) (map snd pairs))

expectBooked :: Dao -> [IO ItemChange] -> Booked -> IO ()
expectBooked dao makeChanges expected = do
  changes <- sequence makeChanges
  book dao changes UpFront >>= assertEqual "every transaction reserved before the first commit" expected
  book dao changes JustInTime >>= assertEqual "each transaction reserved after its predecessor committed" expected

-- Whatever order the transactions commit in, the block charges the same
-- in total, and no transaction is charged more than it reserved.
expectTotalInEveryCommitOrder :: Dao -> [IO ItemChange] -> Int128 -> IO ()
expectTotalInEveryCommitOrder dao makeChanges expectedTotal = do
  changes <- sequence makeChanges
  runs <- forM [(order, admission) | order <- permutations changes, admission <- [UpFront, JustInTime]] $ \(order, admission) -> do
    booked <- book dao order admission
    forM_ (zip (charged booked) (reserved booked)) $ \(c, r) ->
      assertBool ("charged " ++ show c ++ " of " ++ show r ++ " reserved") (c <= r)
    sum (charged booked) @?= expectedTotal
  length runs @?= 48

data NarrowedAgainst = AfterDeletion | AfterBytestring | AfterNNInt | AfterNarrowedQueue | AfterPermanentQueue
  deriving (Eq, Show, Enum, Bounded)

-- What the transaction pushed for the key before the queue change.
earlierPushes :: NarrowedAgainst -> IO [ItemChange]
earlierPushes = \case
  AfterDeletion -> pure [deletionChange]
  AfterBytestring -> pure [bytesChange "earlier"]
  AfterNNInt -> pure [nnint128Change 0 5]
  AfterNarrowedQueue -> (\q -> [deletionChange, q]) <$> emptyDelta
  AfterPermanentQueue -> (\q -> [setPermanentExclusive q]) <$> emptyDelta

-- Reserve the earlier pushes and then the change, each narrowed against
-- its predecessor as a transaction's successive pushes are.  Returns what
-- the last step reserved and the change as narrowed.
reserveNarrowed :: Dao -> ItemLock -> NarrowedAgainst -> ItemChange -> Bool -> IO (Int128, ItemChange)
reserveNarrowed dao lock narrowing change permanent = do
  pushes <- earlierPushes narrowing
  first <- reserve dao lock (head pushes)
  let steps = drop 1 pushes ++ [if permanent then setPermanentExclusive change else change]
      go (_, previous) next = do
        next' <- narrowed next previous
        r <- expectRight (L.tryAtomicChangeLock lock (Just previous) (Just next') (context dao))
        pure (r, next')
  (r, final) <- foldM go (first, head pushes) steps
  assertBool "exclusive" (isExclusive final)
  isPermanentExclusive final @?= permanent
  pure (r, final)

reserveShared :: Dao -> ItemChange -> IO Int128
reserveShared dao change = do
  assertBool "not exclusive" (not (isExclusive change))
  lock <- newLock dao
  reserve dao lock change

queueChanges :: Int -> [(String, IO ItemChange)]
queueChanges storedEntries =
  [ ("one insert", insert [0xa1])
  , ("three inserts", insert [0xa1, 0xa2, 0xa3])
  , ("two inserts, one consumed again", insertAndConsume storedBlocks [0xa1, 0xa2] [0xa1])
  , ("one insert, consumed again", insertAndConsume storedBlocks [0xa1] [0xa1])
  , ("no insert", emptyDelta)
  ]
    ++ [ change
       | storedEntries > 0
       , change <-
          [ ("stored queue drained, one insert", insertAndConsume storedBlocks [0xa1] [])
          , ("one stored entry consumed, one insert", consumeStoredAndInsert 1 [0xa1])
          ]
       ]
  where
    storedBlocks = if storedEntries > 0 then 1 else 0

-- A change that became exclusive only by narrowing reserves what the same
-- change reserves on a shared lock: a validator pushes it once, not
-- exclusive, and has to afford the shared amount.
expectNarrowedReservesWhatSharedReserves :: Dao -> Int -> Int128 -> IO ()
expectNarrowedReservesWhatSharedReserves dao storedEntries oneInsertPrice = do
  insert [0xa1] >>= reserveShared dao >>= (@?= oneInsertPrice)
  forM_ [minBound .. maxBound] $ \narrowing ->
    forM_ (queueChanges storedEntries) $ \(what, makeChange) -> do
      let label = what ++ ", " ++ show narrowing
      shared <- makeChange >>= reserveShared dao
      lock <- newLock dao
      (r, final) <- makeChange >>= \c -> reserveNarrowed dao lock narrowing c False
      assertEqual label shared r
      c <- commit dao lock final
      assertBool (label ++ ": charged more than reserved") (c <= r)

observerConsumerAndTwoInserters :: Word64 -> [IO ItemChange]
observerConsumerAndTwoInserters storedBlocks =
  [observe [0xa1], consume storedBlocks [0xb2], insert [0xa1], insert [0xb2]]

overBytestring :: Int -> Int128 -> (Dao -> IO ()) -> IO ()
overBytestring n price act = withDao $ \dao -> do
  seedBytestring dao n
  snapshotPrice dao >>= (@?= price)
  act dao

overNNInt :: (Dao -> IO ()) -> IO ()
overNNInt act = withDao $ \dao -> do
  seedNNInt dao 7
  snapshotPrice dao >>= (@?= 12000)
  act dao

overQueue :: (Dao -> IO ()) -> IO ()
overQueue act = withDao $ \dao -> do
  seedQueue dao [0x01, 0x02]
  snapshotPrice dao >>= (@?= 12016)
  act dao

overAbsentKey :: (Dao -> IO ()) -> IO ()
overAbsentKey act = withDao $ \dao -> do
  snapshotPrice dao >>= (@?= 0)
  act dao

tests :: TestTree
tests =
  testGroup
    "RetrocausalQueueLock"
    [ testCase "ObservationCommittedBeforeInsertOverBytestring" $ overBytestring 3 12030 $ \dao ->
        expectBooked dao [observe [0xa1], insert [0xa1]] (Booked [0, 12008] [-12030, 12008])
    , testCase "InsertCommittedBeforeObservationOverBytestring" $ overBytestring 3 12030 $ \dao ->
        expectBooked dao [insert [0xa1], observe [0xa1]] (Booked [12008, 0] [-22, 0])
    , testCase "OnlyTheFirstOfSeveralObservationsIsRefunded" $ overBytestring 3 12030 $ \dao ->
        expectBooked
          dao
          [observe [0xa1], observe [0xa1], observe [0xa1], insert [0xa1]]
          (Booked [0, 0, 0, 12008] [-12030, 0, 0, 12008])
    , testCase "EmptyDeltaCommittedBeforeInsertOverBytestring" $ overBytestring 3 12030 $ \dao ->
        expectBooked dao [emptyDelta, insert [0xa1]] (Booked [0, 12008] [-12030, 12008])
    , testCase "OnlyTheFirstOfSeveralEmptyDeltasIsRefunded" $ overBytestring 3 12030 $ \dao ->
        expectBooked dao [emptyDelta, emptyDelta, emptyDelta] (Booked [0, 0, 0] [-12030, 0, 0])
    , testCase "ConsumeCommittedBeforeInsertOverBytestring" $ overBytestring 3 12030 $ \dao ->
        expectBooked dao [consume 0 [0xa1], insert [0xa1]] (Booked [0, 12008] [-12030, 0])
    , testCase "SelfConsumedInsertCommittedBeforeInsertOverBytestring" $ overBytestring 3 12030 $ \dao ->
        expectBooked dao [consume 0 [], insert [0xa1]] (Booked [0, 12008] [-12030, 12008])
    , testCase "ObservationCommittedBeforeInsertOverNNInt" $ overNNInt $ \dao ->
        expectBooked dao [observe [0xa1], insert [0xa1]] (Booked [0, 12008] [-12000, 12008])
    , testCase "ObservationCommittedBeforeInsertOverQueue" $ overQueue $ \dao ->
        expectBooked dao [observe [0xa1], insert [0xa1]] (Booked [0, 12008] [0, 8])
    , testCase "ObservationCommittedBeforeInsertOverAbsentKey" $ overAbsentKey $ \dao ->
        expectBooked dao [observe [0xa1], insert [0xa1]] (Booked [0, 12008] [0, 12008])
    , testCase "TotalChargeIgnoresCommitOrderOverBytestring" $ overBytestring 3 12030 $ \dao ->
        expectTotalInEveryCommitOrder dao (observerConsumerAndTwoInserters 0) (-22)
    , testCase "TotalChargeIgnoresCommitOrderOverNNInt" $ overNNInt $ \dao ->
        expectTotalInEveryCommitOrder dao (observerConsumerAndTwoInserters 0) 8
    , testCase "TotalChargeIgnoresCommitOrderOverAbsentKey" $ overAbsentKey $ \dao ->
        expectTotalInEveryCommitOrder dao (observerConsumerAndTwoInserters 0) 12008
    , testCase "TotalChargeIgnoresCommitOrderOverQueue" $ overQueue $ \dao ->
        expectTotalInEveryCommitOrder dao (observerConsumerAndTwoInserters 1) (-8)
    , testCase "ExclusiveEmptyQueueCommittedBeforeInsert" $ overBytestring 3 12030 $ \dao -> do
        lock <- newLock dao
        reserve dao lock deletionChange >>= (@?= 0)
        emptied <- emptyDelta >>= (`narrowed` deletionChange)
        assertBool "exclusive" (isExclusive emptied)
        expectRight (L.tryAtomicChangeLock lock (Just deletionChange) (Just emptied) (context dao)) >>= (@?= 0)
        commit dao lock emptied >>= (@?= -12030)
        inserted <- insert [0xa1]
        reserve dao lock inserted >>= (@?= 12008)
        commit dao lock inserted >>= (@?= 12008)
    , testCase "QueueInsertNarrowedAfterDeletionOverBytestring" $ overBytestring 40 12400 $ \dao -> do
        lock <- newLock dao
        (r, inserted) <- insert [0xa1] >>= \c -> reserveNarrowed dao lock AfterDeletion c False
        r @?= 12008
        commit dao lock inserted >>= (@?= 12008 - 12400)
        second <- insert [0xb2]
        reserve dao lock second >>= (@?= 12008)
        commit dao lock second >>= (@?= 8)
    , testCase "NarrowedQueueChangeReservesSharedPriceOverBytestring" $ overBytestring 40 12400 $ \dao ->
        expectNarrowedReservesWhatSharedReserves dao 0 12008
    , testCase "NarrowedQueueChangeReservesSharedPriceOverNNInt" $ overNNInt $ \dao ->
        expectNarrowedReservesWhatSharedReserves dao 0 12008
    , testCase "NarrowedQueueChangeReservesSharedPriceOverQueue" $ overQueue $ \dao ->
        expectNarrowedReservesWhatSharedReserves dao 2 12008
    , testCase "NarrowedQueueChangeReservesSharedPriceOverAbsentKey" $ overAbsentKey $ \dao ->
        expectNarrowedReservesWhatSharedReserves dao 0 12008
    , testCase "PermanentExclusiveQueueChangeKeepsTightPrice" $ overBytestring 40 12400 $ \dao -> do
        do
          lock <- newLock dao
          inserted <- setPermanentExclusive <$> insert [0xa1]
          reserve dao lock inserted >>= (@?= 12008 - 12400)
          commit dao lock inserted >>= (@?= 12008 - 12400)
        forM_ [minBound .. maxBound] $ \narrowing -> do
          lock <- newLock dao
          (r, inserted) <- insert [0xa1, 0xa2] >>= \c -> reserveNarrowed dao lock narrowing c True
          assertEqual (show narrowing) (12016 - 12400) r
          commit dao lock inserted >>= assertEqual (show narrowing) (12016 - 12400)
    , testCase "PermanentExclusiveQueueChangeKeepsTightPriceOverQueue" $ overQueue $ \dao -> do
        forM_ [minBound .. maxBound] $ \narrowing -> do
          lock <- newLock dao
          (r, inserted) <- insert [0xa1] >>= \c -> reserveNarrowed dao lock narrowing c True
          assertEqual (show narrowing) 8 r
          commit dao lock inserted >>= assertEqual (show narrowing) 8
        -- Drain the two stored entries and insert one.
        lock <- newLock dao
        (r, restarted) <- insertAndConsume 1 [0xa1] [] >>= \c -> reserveNarrowed dao lock AfterDeletion c True
        r @?= -8
        commit dao lock restarted >>= (@?= -8)
    , testCase "SharedCommitRacingAnExclusiveCommit" $ overBytestring 40 12400 $ \dao -> do
        -- A second transaction waits for the lock to finalize and commits
        -- at once.  The exclusive commit must still be first on the queue
        -- lock: it, not the latecomer, settles the snapshot's cost.
        blockStart <- snapshot dao
        replicateM_ 200 $ do
          lock <- L.newItemLock blockStart
          void (reserve dao lock deletionChange)
          inserted <- insert [0xa1] >>= (`narrowed` deletionChange)
          r <- expectRight (L.tryAtomicChangeLock lock (Just deletionChange) (Just inserted) (context dao))
          otherCharged <- newEmptyMVar
          _ <- forkIO $ do
            let wait = L.isFinalized lock >>= \f -> unless f (yield >> wait)
            wait
            shared <- insert [0xb2]
            admitted <- L.tryAtomicChangeLock lock Nothing (Just shared) (context dao)
            assertBool "shared insert admitted" (isRight' admitted)
            L.commitChange lock shared (context dao) >>= putMVar otherCharged
          exclusiveCharged <- commit dao lock inserted
          other <- takeMVar otherCharged
          assertBool "charged within the reservation" (exclusiveCharged <= r)
          exclusiveCharged @?= 12008 - 12400
          other @?= Right 8
    ]
