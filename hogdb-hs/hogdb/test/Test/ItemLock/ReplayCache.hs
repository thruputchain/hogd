-- | The replay cache lock: a port of
-- @hog_db/item_lock/replay_cache_lock_test.cc@.
--
-- The C++ tests reach into the lock to plant the rows of a height and its
-- metadata without a database.  Here the same state is written to a real
-- database first, and the lock loads it the way it does in service.
--
-- Not ported: the check that the C++ conflict set's hash mixes in the
-- expiry height; that set is replaced by an ordered set here.
module Test.ItemLock.ReplayCache (tests) where

import Control.Monad
import Data.Vector qualified as V
import Hogd.Base.Int128
import Hogd.Protocol
import Hogdb.Dao
import Hogdb.ItemChange
import Hogdb.ItemLock.Context
import Hogdb.ItemLock.ReplayCache qualified as ReplayCache
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel (..))
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Test.LockSupport (expectCode, expectRight, isRight')
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao

model :: StorageCostModel
model = Cost.testCostModel 12000 1 1 7 1234

cost :: Integer -> Int128
cost = Cost.replayCacheCost model

address :: Address
address = makeAddressFromInt 0

contextAt :: Dao -> BlockHeight -> LockContext
contextAt dao h = mkLockContext dao h (makeReplayCacheItemKey address) model Params.defaultParams

-- Store a replay cache: the nonces of each height, and metadata to match.
seed :: Dao -> Address -> [(BlockHeight, [Word64])] -> IO ()
seed dao addr rows = do
  forM_ rows $ \(h, ns) -> expectRight (writeAddressReplayCacheData dao addr h ReplayCacheData {nonces = V.fromList ns})
  expectRight $
    writeAddressReplayCacheMeta
      dao
      addr
      ReplayCacheMetadata
        { size = fromIntegral (sum (map (length . snd) rows))
        , heights = V.fromList [ReplayCacheHeightCount {height = h, nonce_count = fromIntegral (length ns)} | (h, ns) <- rows, not (null ns)]
        }

u :: BlockHeight -> Word64 -> ReplayCacheIt
u h n = ReplayCacheIt Uniquifier {block_expiry_height = h, nonce = n}

add :: ReplayCache.ReplayCacheLock -> LockContext -> ReplayCacheIt -> IO (HogDbStatus Int128)
add lock ctx it = ReplayCache.tryAtomicChangeLock lock Nothing (Just it) ctx

undo :: ReplayCache.ReplayCacheLock -> LockContext -> ReplayCacheIt -> IO (HogDbStatus Int128)
undo lock ctx it = ReplayCache.tryAtomicChangeLock lock (Just it) Nothing ctx

admitted, conflicts :: IO (HogDbStatus Int128) -> IO ()
admitted act = act >>= assertBool "admitted" . isRight'
conflicts = expectCode EConflict

built :: ReplayCache.ReplayCacheLock -> LockContext -> BlockHeight -> IO [Word64]
built lock ctx h = (\(d :: ReplayCacheData) -> V.toList d.nonces) <$> expectRight (ReplayCache.buildResult lock ctx h)

-- The fixture of most cases: block height 9, and one nonce stored for the
-- next height.
height :: BlockHeight
height = 9

withFixture :: (ReplayCache.ReplayCacheLock -> LockContext -> IO ()) -> IO ()
withFixture act = withSeeded [(height + 1, [100])] height act

withSeeded :: [(BlockHeight, [Word64])] -> BlockHeight -> (ReplayCache.ReplayCacheLock -> LockContext -> IO ()) -> IO ()
withSeeded rows at act = withDao $ \dao -> do
  unless (null rows) (seed dao address rows)
  lock <- ReplayCache.newReplayCacheLock
  act lock (contextAt dao at)

tests :: TestTree
tests =
  testGroup
    "ReplayCacheLock"
    [ testCase "DisallowDuplicateConsume" $ withFixture $ \lock ctx -> do
        conflicts (add lock ctx (u (height + 1) 100))
        admitted (add lock ctx (u (height + 1) 101))
        conflicts (add lock ctx (u (height + 1) 101))
    , testCase "DisallowConsumeInThePast" $ withFixture $ \lock ctx -> do
        admitted (add lock ctx (u height 100))
        conflicts (add lock ctx (u (height - 1) 100))
    , testCase "ReservedSentinelUniquifierRejectedNotPanic" $ withSeeded [] 0 $ \lock ctx ->
        -- Expiry 0, nonce 0 packs to a value the C++ conflict set reserves.
        -- It is refused as a replay, on every node alike.
        conflicts (add lock ctx (u 0 0))
    , testCase "MergeConflict" $ withFixture $ \lock ctx -> do
        admitted (add lock ctx (u (height + 1) 101))
        admitted (add lock ctx (u (height + 1) 102))
        conflicts (add lock ctx (u (height + 1) 101))
        admitted (add lock ctx (u (height + 2) 101))
    , testCase "UndoMerge" $ withFixture $ \lock ctx -> do
        let item1 = u (height + 1) 101
            item3 = u (height + 1) 103
            item4 = u (height + 1) 104
        admitted (add lock ctx item1)
        conflicts (add lock ctx item1)
        admitted (undo lock ctx item1)
        admitted (add lock ctx item1)
        admitted (add lock ctx item3)
        admitted (add lock ctx item4)
        conflicts (add lock ctx item3)
        conflicts (add lock ctx item4)
        admitted (undo lock ctx item3)
        admitted (add lock ctx item3)
        conflicts (add lock ctx item4)
    , testCase "Expiry" $ do
        withFixture $ \lock ctx -> do
          admitted (add lock ctx (u height 101))
          conflicts (add lock ctx (u (height + 1) 100))
          admitted (add lock ctx (u (height + 1) 101))
        withSeeded [(10, [100])] 10 $ \lock ctx -> do
          admitted (add lock ctx (u 10 101))
          conflicts (add lock ctx (u 10 100))
          admitted (add lock ctx (u 11 100))
          admitted (add lock ctx (u 11 101))
          built lock ctx 10 >>= (@?= [100, 101])
          built lock ctx 11 >>= (@?= [100, 101])
    , testCase "Build" $ withDao $ \dao -> do
        seed dao address [(height + 1, [100])]
        let ctx = contextAt dao height
            item1 = u height 102
            item2 = u height 101
        lock <- ReplayCache.newReplayCacheLock
        admitted (add lock ctx item1)
        admitted (add lock ctx item2)
        out <- built lock ctx height
        out @?= [101, 102]
        outNext <- built lock ctx (height + 1)
        outNext @?= [100]
        -- A cache holding what was built refuses all of it.
        seed dao address [(height, out), (height + 1, outNext)]
        remade <- ReplayCache.newReplayCacheLock
        conflicts (add remade ctx item1)
        conflicts (add remade ctx item2)
        conflicts (add remade ctx (u (height + 1) 100))
    , testCase "MergeCost" $ withFixture $ \lock ctx -> do
        -- Each reservation is priced against the snapshot's size.
        add lock ctx (u (height + 1) 101) >>= (@?= Right (cost 2))
        add lock ctx (u (height + 1) 102) >>= (@?= Right (cost 2))
    , testCase "CommitChangeUsesCommittedAdditionsNotReservations" $
        withSeeded [(4, [100]), (5, [200]), (6, [300])] 7 $ \lock ctx -> do
          let snapshotCost = cost 3
              item2 = u 7 401
          add lock ctx (u 7 400) >>= (@?= Right (cost 4))
          add lock ctx item2 >>= (@?= Right (cost 4))
          -- All three stored entries have expired, so the first commit
          -- leaves a cache of one.
          c1 <- ReplayCache.commitChange lock snapshotCost ctx
          c1 @?= cost 1 - snapshotCost
          admitted (undo lock ctx item2)
          add lock ctx (u 7 402) >>= (@?= Right (cost 4))
          c2 <- ReplayCache.commitChange lock snapshotCost ctx
          c2 @?= cost 2 - cost 1
          c1 + c2 @?= cost 2 - snapshotCost
    , testCase "CommitChangeTelescopesAcrossManyCommitsWithPartialPrune" $
        withSeeded [(3, [100]), (4, [200]), (7, [300])] 5 $ \lock ctx -> do
          let liveAfterGc = 1
              snapshotCost = cost 3
          forM_ [0 .. 3] $ \i -> add lock ctx (u 5 (400 + i)) >>= (@?= Right (cost 4))
          deltas <- forM [0 .. 3] $ \i -> do
            d <- ReplayCache.commitChange lock snapshotCost ctx
            if i == 0
              then d @?= cost (liveAfterGc + 1) - snapshotCost
              else d @?= cost (liveAfterGc + i + 1) - cost (liveAfterGc + i)
            pure d
          sum deltas @?= cost (liveAfterGc + 4) - snapshotCost
    , testCase "CommitChangeIgnoresSnapshotCostPastFirstCommit" $
        withSeeded [(3, [100]), (4, [200])] 5 $ \lock ctx -> do
          let snapshotCost = cost 2
          forM_ [400, 401, 402] $ \n -> admitted (add lock ctx (u 5 n))
          d1 <- ReplayCache.commitChange lock snapshotCost ctx
          d1 @?= cost 1 - snapshotCost
          d2 <- ReplayCache.commitChange lock (-999999999) ctx
          d2 @?= cost 2 - cost 1
          d3 <- ReplayCache.commitChange lock (2 ^ (100 :: Int)) ctx
          d3 @?= cost 3 - cost 2
          d1 + d2 + d3 @?= cost 3 - snapshotCost
    , testCase "CommitChangeNoPruneFirstCommitMatchesSubsequent" $
        withSeeded [(5, [100]), (6, [200])] 3 $ \lock ctx -> do
          let snapshotCost = cost 2
          admitted (add lock ctx (u 3 400))
          admitted (add lock ctx (u 4 401))
          d1 <- ReplayCache.commitChange lock snapshotCost ctx
          d2 <- ReplayCache.commitChange lock snapshotCost ctx
          d1 @?= fromIntegral model.replayCacheCostPerEntry
          d2 @?= fromIntegral model.replayCacheCostPerEntry
          d1 + d2 @?= cost 4 - snapshotCost
    , testCase "CommitChangeAllPruneStartsFromEmptyLiveSize" $
        withSeeded [(3, [100, 101]), (4, [200])] 5 $ \lock ctx -> do
          let snapshotCost = cost 3
          forM_ [400, 401, 402] $ \n -> admitted (add lock ctx (u 5 n))
          d1 <- ReplayCache.commitChange lock snapshotCost ctx
          d2 <- ReplayCache.commitChange lock snapshotCost ctx
          d3 <- ReplayCache.commitChange lock snapshotCost ctx
          d1 @?= cost 1 - snapshotCost
          d2 @?= cost 2 - cost 1
          d3 @?= cost 3 - cost 2
          d1 + d2 + d3 @?= cost 3 - snapshotCost
    , testCase "ExpiryHeightEqualToCurrentIsKeptAndConsumable" $
        withSeeded [(4, [100]), (5, [200])] 5 $ \lock ctx -> do
          let snapshotCost = cost 2
          add lock ctx (u 5 201) >>= (@?= Right (cost 3))
          admitted (add lock ctx (u 5 202))
          -- One entry expired and one was added: no change in cost.
          d1 <- ReplayCache.commitChange lock snapshotCost ctx
          d1 @?= 0
          d2 <- ReplayCache.commitChange lock snapshotCost ctx
          d2 @?= fromIntegral model.replayCacheCostPerEntry
          d1 + d2 @?= cost 3 - snapshotCost
    , testCase "RemovedReservationDoesNotAdvanceCommittedCounter" $
        withSeeded [(3, [100]), (4, [200])] 5 $ \lock ctx -> do
          let snapshotCost = cost 2
              dropped = u 5 400
          admitted (add lock ctx dropped)
          admitted (undo lock ctx dropped)
          admitted (add lock ctx dropped)
          admitted (add lock ctx (u 5 401))
          d1 <- ReplayCache.commitChange lock snapshotCost ctx
          d1 @?= cost 1 - snapshotCost
          d2 <- ReplayCache.commitChange lock snapshotCost ctx
          d2 @?= cost 2 - cost 1
          d1 + d2 @?= cost 2 - snapshotCost
    , testCase "RejectsNewHeightWhenMetadataAlreadyAtCap" $ atCap 50 $ \r ->
        -- Every stored height is still alive, so there is no room for one
        -- more.
        r @?= Left EConflict
    , testCase "AdmitsNewHeightWhenMetadataIsAllExpiredAtCap" $ atCap (100 + kReplayCacheHeightsMaxLen + 1) $ \r ->
        -- Expired heights are pruned at block close; they must not use up
        -- the budget of live heights.
        assertBool "the fresh height was wrongly rejected" (isRight' r)
    , testCase "MaxExpiryHeightBuildResult" $ withSeeded [(maxBound, [100])] 0 $ \lock ctx -> do
        admitted (add lock ctx (u maxBound 42))
        built lock ctx maxBound >>= (@?= [42, 100])
    , testCase "HighBitNonces" $ do
        -- Nonces compare as unsigned numbers.
        let small = 10
            midHigh = 2 ^ (63 :: Int) + 50
            high = maxBound - 5
            newLow = 20
            newHigh = 2 ^ (63 :: Int) + 100
        withSeeded [(height + 1, [small, midHigh, high])] height $ \lock ctx -> do
          forM_ [small, midHigh, high] $ \n -> conflicts (add lock ctx (u (height + 1) n))
          admitted (add lock ctx (u (height + 1) newLow))
          admitted (add lock ctx (u (height + 1) newHigh))
          built lock ctx (height + 1) >>= (@?= [small, newLow, midHigh, newHigh, high])
    , testCase "BuildResultRangeSelectionFiltersByHeight" $ withSeeded [] height $ \lock ctx -> do
        admitted (add lock ctx (u height 10))
        admitted (add lock ctx (u (height + 1) 20))
        admitted (add lock ctx (u (height + 2) 30))
        built lock ctx (height + 1) >>= (@?= [20])
    ]
  where
    -- A cache with the maximum number of heights, starting at height 100,
    -- asked at some block height for a height far past them all.
    atCap blockHeight verdict = withDao $ \dao -> do
      let addr = makeAddressFromInt 0xabc123
          stored = [(100 + i, [fromIntegral (100 + i)]) | i <- [0 .. kReplayCacheHeightsMaxLen - 1]]
      seed dao addr stored
      lock <- ReplayCache.newReplayCacheLock
      let ctx = mkLockContext dao blockHeight (makeReplayCacheItemKey addr) model Params.defaultParams
          newHeight = max blockHeight (100 + kReplayCacheHeightsMaxLen) + 1000
      add lock ctx (u newHeight 42) >>= verdict
