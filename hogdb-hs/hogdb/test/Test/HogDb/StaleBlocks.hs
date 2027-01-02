-- | Tests of @hog_db_test.cc@ on blocks that lose to a sibling: an
-- invalidated block answers every operation with a stale-block error, a
-- viewing block refuses writes, and an exclusive queue commit that would be
-- revalidated against a sibling's rows is rejected and poisons its block.
module Test.HogDb.StaleBlocks (tests) where

import Data.ByteString qualified as BS
import Data.Word (Word8)
import Hogd.Base.Int128
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.Dao qualified as Dao
import Hogdb.InvokeTx qualified as InvokeTx
import Hogdb.ItemChange (nnint128Change)
import Hogdb.Status
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Test.HogDb.Support2
import Test.Tasty
import Test.Tasty.HUnit

tests :: TestTree
tests =
  testGroup
    "HogDbTest stale and viewing blocks"
    [ testCase "InvalidateSiblingBlockTX" invalidateSiblingBlockTx
    , testCase "InvalidatedBlockTXReadReturnsStaleBlock" invalidatedReadReturnsStaleBlock
    , testCase "InvalidatedBlockTXBalanceReadReturnsStaleBlock" invalidatedBalanceReadReturnsStaleBlock
    , testCase "InvalidatedBlockTXLockReturnsStaleBlock" invalidatedLockReturnsStaleBlock
    , testCase "InvalidatedBlockTXReleaseBalanceOverflowReturnsStaleBlock" invalidatedReleaseBalanceOverflow
    , testCase "ViewingBlockTXLockRejectsWrite" viewingLockRejectsWrite
    , testCase "ViewingBlockTXCommitRejectsWrite" viewingCommitRejectsWrite
    , testCase "StaleSiblingBytestringLockRejectsAfterSiblingCommit" staleSiblingBytestringLockRejects
    , testCase "ExclusiveRCQCommitStaleBlock" exclusiveRcqCommitStaleBlock
    , testCase "ExclusiveRCQCommitNonStaleBlockSucceeds" exclusiveRcqCommitNonStaleBlockSucceeds
    , testCase "RollbackToSavepointStaleRCQConsumeReturnsStaleBlock" rollbackToSavepointStaleRcqConsume
    , testCase "ExclusiveRCQCommitStaleBlockExceedsReservedStorageCost" exclusiveRcqCommitStaleBlockExceedsCost
    ]

viewing :: BlockExecutionMode
viewing = BlockExecutionMode'kBlockExecutionModeViewing

present :: HasCallStack => String -> IO (HogDbStatus a) -> IO ()
present what act = act >>= either (\e -> assertFailure (what ++ " is missing: " ++ hogDbMessage e)) (const (pure ()))

absent :: HasCallStack => String -> IO (HogDbStatus a) -> IO ()
absent what act = act >>= either (const (pure ())) (const (assertFailure (what ++ " should be gone")))

invalidateSiblingBlockTx :: Assertion
invalidateSiblingBlockTx = withDb $ \dao -> do
  blockA <- newBlock dao 1
  blockB <- newBlock dao 1

  BlockTx.isInvalidated blockA >>= (@?= False)
  BlockTx.isInvalidated blockB >>= (@?= False)

  BlockTx.invalidate blockB

  BlockTx.isInvalidated blockA >>= (@?= False)
  BlockTx.isInvalidated blockB >>= (@?= True)

invalidatedReadReturnsStaleBlock :: Assertion
invalidatedReadReturnsStaleBlock = withDb $ \dao -> do
  let addr = addressOf 0xABCD0001
      key = makeItemKeyFromInt addr 0
  setupContractAddress dao addr
  block <- newBlock dao 1

  _ <- ok (BlockTx.readNNInt128Base block key)
  BlockTx.invalidate block
  expectCode EStaleBlock (BlockTx.readNNInt128Base block key)

invalidatedBalanceReadReturnsStaleBlock :: Assertion
invalidatedBalanceReadReturnsStaleBlock = withDb $ \dao -> do
  let addr = addressOf 0xABCD0002
  setupContractAddress dao addr
  block <- newBlock dao 1

  _ <- ok (BlockTx.readBalanceBase block addr)
  BlockTx.invalidate block
  expectCode EStaleBlock (BlockTx.readBalanceBase block addr)

invalidatedLockReturnsStaleBlock :: Assertion
invalidatedLockReturnsStaleBlock = withDb $ \dao -> do
  let addr = addressOf 0xABCD0003
      key = makeItemKeyFromInt addr 0
  setupContractAddress dao addr
  block <- newBlock dao 1

  BlockTx.invalidate block
  expectCode EStaleBlock (BlockTx.lock block key (nnint128Change 0 10) Nothing)

-- An overflowing refund on an invalidated block is a stale block, not a
-- failed CHECK.
invalidatedReleaseBalanceOverflow :: Assertion
invalidatedReleaseBalanceOverflow = withDb $ \dao -> do
  let addr = addressOf 0xABCD0004
  setupContractAddress dao addr
  ok (Dao.writeAddressBalance dao addr (maxBound :: Int128))
  block <- newBlock dao 1

  BlockTx.invalidate block
  expectCode EStaleBlock (BlockTx.releaseBalance block addr 1)

viewingLockRejectsWrite :: Assertion
viewingLockRejectsWrite = withDb $ \dao -> do
  let addr = addressOf 0xABCD0010
      key = makeItemKeyFromInt addr 0
  setupContractAddress dao addr
  block <- newBlockWith dao costModel 1 viewing
  expectCode EInvalidExecutorBehavior (BlockTx.lock block key (nnint128Change 0 10) Nothing)

viewingCommitRejectsWrite :: Assertion
viewingCommitRejectsWrite = withDb $ \dao -> do
  block <- newBlockWith dao costModel 1 viewing
  expectCode EInvalidExecutorBehavior (BlockTx.commit block)

-- A stale sibling must not read the storage cost another sibling committed
-- as its own snapshot cost: its lock attempt is rejected.
staleSiblingBytestringLockRejects :: Assertion
staleSiblingBytestringLockRejects = withDb $ \dao -> do
  let addr = addressOf (kAddress + 301)
      jKey = makeItemKeyFromInt addr 1
      kKey = makeItemKeyFromInt addr 2
  ok (Dao.writeAddressBalance dao addr 10000000)
  ok (Dao.writeAddressMetadata dao addr (deployedHash (sha256 (cString "stale")) 10))

  blockA <- newBlock dao 1
  blockB <- newBlock dao 1

  do
    txA <- InvokeTx.newInvokeTx blockA
    ok (InvokeTx.requestNNInt128Add txA jKey 1 noFlags)
    syncOk txA
    ok (InvokeTx.commit txA)

  do
    txB <- InvokeTx.newInvokeTx blockB
    ok (InvokeTx.requestBytes txB kKey (BS.replicate 1024 0x42) noFlags)
    syncOk txB
    ok (InvokeTx.commit txB)
  ok (BlockTx.closeSkipHashForTesting blockB)
  ok (BlockTx.commit blockB)

  -- What invalidate_siblings does when B commits.
  BlockTx.invalidate blockA

  do
    txA <- InvokeTx.newInvokeTx blockA
    expectCode EStaleBlock (InvokeTx.requestBytes txA kKey "\x7F" noFlags)
    InvokeTx.abort txA

-- A consume of all of past block 1 that also inserts one entry.
consumingInsert :: Word8 -> RetrocausalQueueDelta
consumingInsert byte = rcqDelta (consume 1 0 []) [byte] []

exclusiveRcqCommitStaleBlock :: Assertion
exclusiveRcqCommitStaleBlock = withDb $ \dao -> do
  let triggerAddr = addressOf (kAddress + 18)
      controlAddr = addressOf (kAddress + 19)
      triggerKey = makeKey (kAddress + 18) 1
      controlKey = makeKey (kAddress + 19) 1
  setupContractAddress dao triggerAddr
  setupContractAddress dao controlAddr

  parentHash <- commitBlockAndReturnDbHash dao 1 $ \tx -> do
    ok (InvokeTx.requestRetrocausalQueue tx triggerKey (insertDelta [0x11]) noFlags)
    ok (InvokeTx.requestRetrocausalQueue tx controlKey (insertDelta [0x22]) noFlags)
  present "trigger metadata" (Dao.readRetrocausalQueueMetadata dao triggerKey)
  present "control metadata" (Dao.readRetrocausalQueueMetadata dao controlKey)

  staleBlock <- newBlock dao 2

  insertOnlyTx <- InvokeTx.newInvokeTx staleBlock
  ok (InvokeTx.requestDeletion insertOnlyTx controlKey exclusiveFlags)
  ok (InvokeTx.requestRetrocausalQueue insertOnlyTx controlKey (insertDelta [0x33]) noFlags)
  syncOk insertOnlyTx

  consumingTx <- InvokeTx.newInvokeTx staleBlock
  ok (InvokeTx.requestDeletion consumingTx triggerKey exclusiveFlags)
  ok (InvokeTx.requestRetrocausalQueue consumingTx triggerKey (consumingInsert 0x44) noFlags)
  syncOk consumingTx

  siblingBlock <- newBlock dao 2
  do
    siblingTx <- InvokeTx.newInvokeTx siblingBlock
    ok (InvokeTx.requestDeletion siblingTx triggerKey noFlags)
    ok (InvokeTx.requestDeletion siblingTx controlKey noFlags)
    syncOk siblingTx
    ok (InvokeTx.commit siblingTx)

  _ <- ok (BlockTx.close siblingBlock parentHash)
  BlockTx.invalidate staleBlock
  ok (BlockTx.commit siblingBlock)
  absent "trigger metadata" (Dao.readRetrocausalQueueMetadata dao triggerKey)
  absent "control metadata" (Dao.readRetrocausalQueueMetadata dao controlKey)

  -- An insert-only exclusive queue commit is rejected on a stale block: the
  -- exclusive commit path rechecks staleness after reading the live rows.
  expectCode EStaleBlock (InvokeTx.commit insertOnlyTx)

  -- The consuming one fails too: its revalidation reads deleted blocks.
  fails (InvokeTx.commit consumingTx)

  -- The failed commit poisons the block, which then refuses to close.
  BlockTx.isPoisoned staleBlock >>= (@?= True)
  fails (BlockTx.close staleBlock parentHash)

exclusiveRcqCommitNonStaleBlockSucceeds :: Assertion
exclusiveRcqCommitNonStaleBlockSucceeds = withDb $ \dao -> do
  let addr = addressOf (kAddress + 20)
      key = makeKey (kAddress + 20) 1
  setupContractAddress dao addr

  parentHash <- commitBlockAndReturnDbHash dao 1 $ \tx ->
    ok (InvokeTx.requestRetrocausalQueue tx key (insertDelta [0x11]) noFlags)
  present "metadata" (Dao.readRetrocausalQueueMetadata dao key)

  -- Exclusive delete and recreate with a consume, on a block that is not
  -- stale.
  block <- newBlock dao 2
  tx <- InvokeTx.newInvokeTx block
  ok (InvokeTx.requestDeletion tx key exclusiveFlags)
  ok (InvokeTx.requestRetrocausalQueue tx key (consumingInsert 0x22) noFlags)
  syncOk tx
  ok (InvokeTx.commit tx)

  BlockTx.isPoisoned block >>= (@?= False)
  _ <- ok (BlockTx.close block parentHash)
  ok (BlockTx.commit block)

-- Rolling back to a savepoint restores a queue consume whose past block a
-- committed sibling pruned.  The restore re-reads that block; its absence
-- must surface as a stale block, not a crash or a lock out of step with the
-- transaction.
rollbackToSavepointStaleRcqConsume :: Assertion
rollbackToSavepointStaleRcqConsume = withDb $ \dao -> do
  let queueAddr = addressOf (kAddress + 31)
      otherAddr = addressOf (kAddress + 32)
      queueKey = makeKey (kAddress + 31) 1
      otherKey = makeKey (kAddress + 32) 1
      -- Consume @partial@ entries of past block 1 and insert.
      consumeInsert :: Word64 -> [Word8] -> RetrocausalQueueDelta
      consumeInsert partial inserts = rcqDelta (consume 0 partial []) inserts []
  setupContractAddress dao queueAddr
  setupContractAddress dao otherAddr

  parentHash <- commitBlockAndReturnDbHash dao 1 $ \tx ->
    ok (InvokeTx.requestRetrocausalQueue tx queueKey (insertDelta [0x11]) noFlags)
  present "block 1" (Dao.readRetrocausalQueueBlock dao queueKey 1)

  -- The block that will go stale: a consume that reads past block 1, then a
  -- savepoint and a second consume with more inserts, so that the restore
  -- shrinks the reservation.
  staleBlock <- newBlock dao 2
  staleTx <- InvokeTx.newInvokeTx staleBlock
  ok (InvokeTx.requestRetrocausalQueue staleTx queueKey (consumeInsert 1 [0xAA]) noFlags)

  savepoint <- InvokeTx.createSavepoint staleTx
  ok (InvokeTx.requestRetrocausalQueue staleTx queueKey (consumeInsert 1 [0xAA, 0xBB]) noFlags)

  -- A sibling deletes the queue and commits, pruning block 1 and
  -- invalidating the stale block.
  siblingBlock <- newBlock dao 2
  do
    siblingTx <- InvokeTx.newInvokeTx siblingBlock
    ok (InvokeTx.requestDeletion siblingTx queueKey noFlags)
    syncOk siblingTx
    ok (InvokeTx.commit siblingTx)
  _ <- ok (BlockTx.close siblingBlock parentHash)
  BlockTx.invalidate staleBlock
  ok (BlockTx.commit siblingBlock)
  absent "block 1" (Dao.readRetrocausalQueueBlock dao queueKey 1)

  -- Must return cleanly.
  InvokeTx.rollbackToSavepoint staleTx (savepoint - 1)

  -- The block stays invalidated and the next locked operation says so.
  BlockTx.isInvalidated staleBlock >>= (@?= True)
  expectCode EStaleBlock (InvokeTx.requestBytes staleTx otherKey "\x01" noFlags)

-- A stale exclusive commit would compute a committed cost (the sibling's
-- live entry plus its own) above what it reserved; it is rejected as stale
-- instead of tripping the transaction's cost check.
exclusiveRcqCommitStaleBlockExceedsCost :: Assertion
exclusiveRcqCommitStaleBlockExceedsCost = withDb $ \dao -> do
  let rcqCostModel =
        Cost.fromXdr
          StorageCostModelXdr
            { ext = ExtensionPoint'0
            , base_data_item_cost = 12000
            , bytestring_cost_per_byte = 10
            , base_contract_deployment_cost = 12000
            , contract_deployment_cost_per_byte = 10
            , auth_per_key_cost = 1111
            , rcq_cost_per_entry = 8
            , replay_cache_cost_per_entry = 7
            , balance_cost = 0
            }
      addr = addressOf (kAddress + 302)
      key = makeKey (kAddress + 302) 1
      oneEntryCost = Cost.retrocausalQueueCost rcqCostModel 1
  setupContractAddress dao addr
  absent "metadata" (Dao.readRetrocausalQueueMetadata dao key)

  oneEntryCost @?= 12008
  Cost.retrocausalQueueCost rcqCostModel 2 - oneEntryCost @?= 8

  parentHash <- Dao.computeFullDbHash dao
  staleBlock <- newBlockWith dao rcqCostModel 1 proposal

  staleTx <- InvokeTx.newInvokeTx staleBlock
  ok (InvokeTx.requestDeletion staleTx key exclusiveFlags)
  ok (InvokeTx.requestRetrocausalQueue staleTx key (insertDelta [0xAA]) noFlags)
  syncOk staleTx

  siblingBlock <- newBlockWith dao rcqCostModel 1 proposal
  do
    siblingTx <- InvokeTx.newInvokeTx siblingBlock
    ok (InvokeTx.requestRetrocausalQueue siblingTx key (insertDelta [0xBB]) noFlags)
    syncOk siblingTx
    ok (InvokeTx.commit siblingTx)

  _ <- ok (BlockTx.close siblingBlock parentHash)
  BlockTx.invalidate staleBlock
  ok (BlockTx.commit siblingBlock)
  present "metadata" (Dao.readRetrocausalQueueMetadata dao key)

  expectCode EStaleBlock (InvokeTx.commit staleTx)

  BlockTx.isPoisoned staleBlock >>= (@?= True)
  fails (BlockTx.close staleBlock parentHash)
