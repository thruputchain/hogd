-- | Replay cache tests of @hog_db_test.cc@ that drive whole blocks: garbage
-- collection of expired heights, the refund it produces, and reservations
-- on a fresh expiry height that are aborted.
module Test.HogDb.ReplayCacheGc (tests) where

import Control.Monad
import Data.Vector qualified as V
import Hogd.Protocol
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.ChangeSet (emptyDbHash)
import Hogdb.Dao (Dao)
import Hogdb.Dao qualified as Dao
import Hogdb.InvokeTx (InvokeTx, SyncFailure (..))
import Hogdb.InvokeTx qualified as InvokeTx
import Hogdb.Status
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Test.HogDb.Support2
import Test.Tasty
import Test.Tasty.HUnit

tests :: TestTree
tests =
  testGroup
    "HogDbTest replay caches in blocks"
    [ testCase "ReplayCacheGCOnNextModificationUpdatesHash" gcOnNextModificationUpdatesHash
    , testCase "ReplayCacheGCOnlyRunsOnCommittedReplayCacheTouch" gcOnlyRunsOnCommittedReplayCacheTouch
    , testCase "ReplayCacheGCRefundsCommittedNetStorageDecrease" gcRefundsCommittedNetStorageDecrease
    , testCase "ReplayCacheGCPrunesMultipleHeightsAtOnce" gcPrunesMultipleHeightsAtOnce
    , testCase "ReplayCacheNonceLifecycleAddThenGCAtExpiryBoundary" nonceLifecycleAddThenGcAtExpiryBoundary
    , testCase "TwoInvokeTXsSameReplayCache" twoInvokeTxsSameReplayCache
    , testCase "AbortedFreshHeightDoesNotPersistEmptyReplayCacheHeight" abortedFreshHeightDoesNotPersistEmptyHeight
    , testCase "AbortedFreshHeightStaysAbsentInNextBlock" abortedFreshHeightStaysAbsentInNextBlock
    , testCase "AbortedOneOfTwoFreshReservationsKeepsFreshHeight" abortedOneOfTwoFreshReservationsKeepsFreshHeight
    , testCase "AbortedFreshHeightHashEquivalentToCleanBlock" abortedFreshHeightHashEquivalentToCleanBlock
    ]

-- Consume a uniquifier, which must succeed.
use :: HasCallStack => InvokeTx -> Address -> BlockHeight -> Word64 -> IO ()
use tx addr expiry nonce = ok (InvokeTx.requestConsumeUniquifier tx addr (uniquifier expiry nonce) noFlags)

-- A block of one transaction that consumes one uniquifier.
useInBlock :: HasCallStack => Dao -> BlockHeight -> Address -> BlockHeight -> Word64 -> IO ()
useInBlock dao height addr expiry nonce =
  commitBlockExpectDbHashMatchesFull dao height (\tx -> use tx addr expiry nonce)

-- Two nonces that expire at height 3, added in blocks 1 and 2.
populateTwoExpiringEntries :: HasCallStack => Dao -> Address -> IO ()
populateTwoExpiringEntries dao addr = do
  useInBlock dao 1 addr 3 100
  useInBlock dao 2 addr 3 200

nonces :: HasCallStack => Dao -> Address -> BlockHeight -> IO [Word64]
nonces dao addr height = do
  d <- ok (Dao.readAddressReplayCacheData dao addr height)
  pure (V.toList d.nonces)

noData :: HasCallStack => Dao -> Address -> BlockHeight -> IO ()
noData dao addr height =
  Dao.readAddressReplayCacheData dao addr height >>= \case
    Left _ -> pure ()
    Right _ -> assertFailure ("replay cache data at height " ++ show height ++ " should be absent")

-- Height-3 nonces are collected when a later block touches the cache.
gcOnNextModificationUpdatesHash :: Assertion
gcOnNextModificationUpdatesHash = withDb $ \dao -> do
  let addr = addressOf (kAddress + 20)
  ok (Dao.writeAddressBalance dao addr 10000000)
  useInBlock dao 1 addr 3 100
  useInBlock dao 2 addr 3 200
  -- Block height 5 is past expiry 3.
  useInBlock dao 5 addr 7 300

gcOnlyRunsOnCommittedReplayCacheTouch :: Assertion
gcOnlyRunsOnCommittedReplayCacheTouch = withDb $ \dao -> do
  let addr = addressOf (kAddress + 52)
  ok (Dao.writeAddressBalance dao addr 10000000)
  populateTwoExpiringEntries dao addr

  do
    block <- newBlock dao 5
    tx <- InvokeTx.newInvokeTx block
    use tx addr 7 300
    syncOk tx
    InvokeTx.abort tx
    _ <- ok (BlockTx.close block emptyDbHash)
    ok (BlockTx.commit block)

  metaAfterAbort <- ok (Dao.readAddressReplayCacheMeta dao addr)
  metaAfterAbort.size @?= 2
  heightCounts metaAfterAbort @?= [(3, 2)]
  nonces dao addr 3 >>= (@?= [100, 200])

  useInBlock dao 6 addr 8 300

  metaAfterCommit <- ok (Dao.readAddressReplayCacheMeta dao addr)
  metaAfterCommit.size @?= 1
  heightCounts metaAfterCommit @?= [(8, 1)]
  noData dao addr 3

gcRefundsCommittedNetStorageDecrease :: Assertion
gcRefundsCommittedNetStorageDecrease = withDb $ \dao -> do
  let perEntry = fromIntegral costModel.replayCacheCostPerEntry
      conflictAddr = addressOf (kAddress + 50)
  ok (Dao.writeAddressBalance dao conflictAddr (Cost.replayCacheCost costModel 2))
  populateTwoExpiringEntries dao conflictAddr

  ok (Dao.readAddressBalance dao conflictAddr) >>= (@?= 0)

  do
    block <- newBlock dao 5
    tx <- InvokeTx.newInvokeTx block
    _ <- InvokeTx.createSavepoint tx
    use tx conflictAddr 7 300

    failure <- syncFails tx
    syncError failure @?= EConflict
    expectLastConflict tx DbConflictCode'InsufficientFunds
    syncFirstAddress failure @?= Just (addressBytes conflictAddr)

    InvokeTx.rollbackToSavepoint tx 0

  let chargedAddr = addressOf (kAddress + 51)
  ok (Dao.writeAddressBalance dao chargedAddr (Cost.replayCacheCost costModel 2 + perEntry))
  populateTwoExpiringEntries dao chargedAddr

  ok (Dao.readAddressBalance dao chargedAddr) >>= (@?= perEntry)

  useInBlock dao 5 chargedAddr 7 300

  ok (Dao.readAddressBalance dao chargedAddr)
    >>= (@?= Cost.replayCacheCost costModel 2 + perEntry - Cost.replayCacheCost costModel 1)

  meta <- ok (Dao.readAddressReplayCacheMeta dao chargedAddr)
  meta.size @?= 1
  heightCounts meta @?= [(7, 1)]

-- Heights 3 and 5 expire together at block 7; height 8 survives.
gcPrunesMultipleHeightsAtOnce :: Assertion
gcPrunesMultipleHeightsAtOnce = withDb $ \dao -> do
  let addr = addressOf (kAddress + 53)
  ok (Dao.writeAddressBalance dao addr 10000000)

  -- Seeded at ascending blocks, where none of the heights has expired yet.
  useInBlock dao 1 addr 3 100
  useInBlock dao 2 addr 5 200
  useInBlock dao 3 addr 8 800

  beforeGc <- ok (Dao.readAddressReplayCacheMeta dao addr)
  beforeGc.size @?= 3
  heightCounts beforeGc @?= [(3, 1), (5, 1), (8, 1)]
  balanceBefore <- ok (Dao.readAddressBalance dao addr)

  -- Two entries pruned, one added: the size goes from 3 to 2.
  useInBlock dao 7 addr 7 700

  afterGc <- ok (Dao.readAddressReplayCacheMeta dao addr)
  afterGc.size @?= 2
  heightCounts afterGc @?= [(7, 1), (8, 1)]

  noData dao addr 3
  noData dao addr 5
  nonces dao addr 8 >>= (@?= [800])
  nonces dao addr 7 >>= (@?= [700])

  balanceAfter <- ok (Dao.readAddressBalance dao addr)
  balanceAfter - balanceBefore @?= Cost.replayCacheCost costModel 3 - Cost.replayCacheCost costModel 2

-- A nonce is kept through the block at its expiry height and collected by
-- the first touch after it.
nonceLifecycleAddThenGcAtExpiryBoundary :: Assertion
nonceLifecycleAddThenGcAtExpiryBoundary = withDb $ \dao -> do
  let addr = addressOf (kAddress + 54)
  ok (Dao.writeAddressBalance dao addr 10000000)

  useInBlock dao 1 addr 5 100

  afterAdd <- ok (Dao.readAddressReplayCacheMeta dao addr)
  afterAdd.size @?= 1
  heightCounts afterAdd @?= [(5, 1)]
  nonces dao addr 5 >>= (@?= [100])

  -- A touch at the exact expiry height does not collect the entry.
  useInBlock dao 5 addr 8 200

  atExpiry <- ok (Dao.readAddressReplayCacheMeta dao addr)
  atExpiry.size @?= 2
  heightCounts atExpiry @?= [(5, 1), (8, 1)]
  nonces dao addr 5 >>= (@?= [100])

  -- The first block strictly past the expiry does.
  useInBlock dao 6 addr 9 300

  afterGc <- ok (Dao.readAddressReplayCacheMeta dao addr)
  afterGc.size @?= 2
  heightCounts afterGc @?= [(8, 1), (9, 1)]
  noData dao addr 5

twoInvokeTxsSameReplayCache :: Assertion
twoInvokeTxsSameReplayCache = withDb $ \dao -> do
  let addr = addressOf (kAddress + 45)
  ok (Dao.writeAddressBalance dao addr 10000000)

  baseHash <- Dao.computeFullDbHash dao
  block <- newBlock dao 1
  forM_ [100, 200] $ \nonce -> do
    tx <- InvokeTx.newInvokeTx block
    use tx addr 3 nonce
    syncOk tx
    ok (InvokeTx.commit tx)

  incremental <- ok (BlockTx.close block baseHash)
  ok (BlockTx.commit block)
  full <- Dao.computeFullDbHash dao
  assertBool "Two InvokeTXs adding nonces to same replay cache should match" (incremental == full)

-- One transaction reserves a nonce on a fresh expiry height and stays open;
-- another commits a nonce at the given height; the first then aborts.  The
-- block is closed and committed.
reserveCommitAbort :: HasCallStack => Dao -> Address -> BlockHeight -> IO ()
reserveCommitAbort dao addr committedHeight = do
  baseHash <- Dao.computeFullDbHash dao
  block <- newBlock dao 1

  txA <- InvokeTx.newInvokeTx block
  use txA addr 99999 100
  syncOk txA

  do
    txB <- InvokeTx.newInvokeTx block
    use txB addr committedHeight 200
    syncOk txB
    ok (InvokeTx.commit txB)

  InvokeTx.abort txA

  _ <- ok (BlockTx.close block baseHash)
  ok (BlockTx.commit block)

-- Aborting the only reservation on a fresh expiry height leaves neither
-- zero-count metadata nor an empty data row.
abortedFreshHeightDoesNotPersistEmptyHeight :: Assertion
abortedFreshHeightDoesNotPersistEmptyHeight = withDb $ \dao -> do
  let addr = addressOf (kAddress + 53)
  ok (Dao.writeAddressBalance dao addr 10000000)
  reserveCommitAbort dao addr 3

  meta <- ok (Dao.readAddressReplayCacheMeta dao addr)
  meta.size @?= 1
  heightCounts meta @?= [(3, 1)]
  nonces dao addr 3 >>= (@?= [200])
  noData dao addr 99999

-- The phantom stays absent after a later block reloads and rewrites the
-- address's metadata.
abortedFreshHeightStaysAbsentInNextBlock :: Assertion
abortedFreshHeightStaysAbsentInNextBlock = withDb $ \dao -> do
  let addr = addressOf (kAddress + 54)
  ok (Dao.writeAddressBalance dao addr 10000000)
  reserveCommitAbort dao addr 3

  useInBlock dao 2 addr 77777 900

  meta <- ok (Dao.readAddressReplayCacheMeta dao addr)
  meta.size @?= 2
  heightCounts meta @?= [(3, 1), (77777, 1)]
  noData dao addr 99999

-- Aborting one of two reservations on the same fresh height removes only
-- the aborted nonce.
abortedOneOfTwoFreshReservationsKeepsFreshHeight :: Assertion
abortedOneOfTwoFreshReservationsKeepsFreshHeight = withDb $ \dao -> do
  let addr = addressOf (kAddress + 55)
  ok (Dao.writeAddressBalance dao addr 10000000)
  reserveCommitAbort dao addr 99999

  meta <- ok (Dao.readAddressReplayCacheMeta dao addr)
  meta.size @?= 1
  heightCounts meta @?= [(99999, 1)]
  nonces dao addr 99999 >>= (@?= [200])

-- A block that reserves and aborts a fresh expiry height leaves the same
-- state as one that never tried.
abortedFreshHeightHashEquivalentToCleanBlock :: Assertion
abortedFreshHeightHashEquivalentToCleanBlock = do
  withAborted <- scenario True
  withoutAborted <- scenario False
  assertBool "the aborted reservation left a trace in the state hash" (withAborted == withoutAborted)
  where
    scenario includeAbortedAttempt = withDb $ \dao -> do
      let addr = addressOf (kAddress + 56)
      ok (Dao.writeAddressBalance dao addr 10000000)
      if includeAbortedAttempt
        then reserveCommitAbort dao addr 3
        else do
          baseHash <- Dao.computeFullDbHash dao
          block <- newBlock dao 1
          tx <- InvokeTx.newInvokeTx block
          use tx addr 3 200
          syncOk tx
          ok (InvokeTx.commit tx)
          _ <- ok (BlockTx.close block baseHash)
          ok (BlockTx.commit block)
      Dao.computeFullDbHash dao
