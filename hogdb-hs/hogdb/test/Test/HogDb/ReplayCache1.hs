-- | The replay cache cases of the first half of @hog_db_test.cc@: a
-- uniquifier reserved, committed, staged and read back through an item lock.
module Test.HogDb.ReplayCache1 (tests) where

import Data.Vector qualified as V
import Hogd.Protocol
import Hogdb.Dao (getChargedStorageCostAndCacheData, readAddressReplayCacheData, readAddressReplayCacheMeta)
import Hogdb.ItemChange (replayCacheChange)
import Hogdb.ItemLock qualified as ItemLock
import Hogdb.ItemLock.Context (mkLockContext)
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.StorageCost (StorageCostModel (..))
import Hogdb.Types
import Test.HogDb.Support1
import Test.LockSupport (commit, lockNew)
import Test.Tasty
import Test.Tasty.HUnit

uniquifier :: BlockHeight -> Word64 -> Uniquifier
uniquifier expiry n = Uniquifier {block_expiry_height = expiry, nonce = n}

heightCounts :: ReplayCacheMetadata -> [(BlockHeight, Word32)]
heightCounts meta = [(h.height, h.nonce_count) | h <- V.toList meta.heights]

tests :: TestTree
tests =
  testGroup
    "ReplayCache"
    [ testCase "ItemChangeReplayCache" $
        withDb $ \dao -> do
          let rckey = makeReplayCacheItemKey (makeAddressFromString "abcd")
              addr = itemKeyAddress rckey
              ctxAt height = mkLockContext dao height rckey costModel Params.defaultParams
              baseCost = fromIntegral costModel.baseItemCost
              perEntry = fromIntegral costModel.replayCacheCostPerEntry

          -- Height 9: a uniquifier that expires at height 10, on a lock over
          -- no existing data.
          let c1 = replayCacheChange (uniquifier 10 101)
          lock <- ItemLock.newItemLockWithCost 0
          _ <- ok (lockNew lock (ctxAt 9) c1)
          commit lock (ctxAt 9) c1 >>= (@?= Right (baseCost + perEntry))
          stageAndApply dao (ItemLock.stageCommittedChanges lock (ctxAt 9))

          -- What the previous block wrote.
          meta <- ok (readAddressReplayCacheMeta dao addr)
          meta.size @?= 1
          heightCounts meta @?= [(10, 1)]
          ok (readAddressReplayCacheData dao addr 10) >>= \d -> V.toList d.nonces @?= [101]

          -- Height 10: a lock that starts from the cost already charged.
          (snapshotCost, _) <- ok (getChargedStorageCostAndCacheData dao rckey costModel)
          lock2 <- ItemLock.newItemLockWithCost snapshotCost
          -- The uniquifier that expires now cannot be added again.
          lockNew lock2 (ctxAt 10) (replayCacheChange (uniquifier 10 101)) >>= \r ->
            assertBool "an expired, used uniquifier is refused" (either (const True) (const False) r)
          let c3 = replayCacheChange (uniquifier 11 102)
          lockNew lock2 (ctxAt 10) c3 >>= (@?= Right perEntry)
          commit lock2 (ctxAt 10) c3 >>= (@?= Right perEntry)
          stageAndApply dao (ItemLock.stageCommittedChanges lock2 (ctxAt 10))

          -- Two nonces over two heights.
          finalMeta <- ok (readAddressReplayCacheMeta dao addr)
          finalMeta.size @?= 2
          heightCounts finalMeta @?= [(10, 1), (11, 1)]
          ok (readAddressReplayCacheData dao addr 10) >>= \d -> V.toList d.nonces @?= [101]
          ok (readAddressReplayCacheData dao addr 11) >>= \d -> V.toList d.nonces @?= [102]
    , -- Staging must not overflow when an active height is the largest
      -- height there is.
      testCase "ReplayCacheMaxExpiryHeightStageAndApply" $
        withDb $ \dao -> do
          let maxHeight = maxBound :: BlockHeight
              rckey = makeReplayCacheItemKey (makeAddressFromString "abcd")
              addr = itemKeyAddress rckey
              ctx = mkLockContext dao 9 rckey costModel Params.defaultParams
              c = replayCacheChange (uniquifier maxHeight 7)
          lock <- ItemLock.newItemLockWithCost 0
          _ <- ok (lockNew lock ctx c)
          _ <- ok (commit lock ctx c)
          stageAndApply dao (ItemLock.stageCommittedChanges lock ctx)

          ok (readAddressReplayCacheData dao addr maxHeight) >>= \d -> V.toList d.nonces @?= [7]
          meta <- ok (readAddressReplayCacheMeta dao addr)
          meta.size @?= 1
          heightCounts meta @?= [(maxHeight, 1)]
    ]
