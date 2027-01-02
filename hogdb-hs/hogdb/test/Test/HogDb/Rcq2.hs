-- | Retrocausal queue tests of @hog_db_test.cc@ that drive whole blocks:
-- type changes away from a queue, consumes within and across transactions,
-- replaces, deletion, and the storage refunds they produce.
module Test.HogDb.Rcq2 (tests) where

import Control.Monad
import Data.Vector qualified as V
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.ChangeSet (emptyDbHash)
import Hogdb.Dao (Dao)
import Hogdb.Dao qualified as Dao
import Hogdb.InvokeTx (InvokeTx)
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
    "HogDbTest retrocausal queues in blocks"
    [ typeChangeRemovesAllBlocks "RCQBlockIntegrityTypeChangeBytestringRemovesAllBlocksFromDbHash" $ \tx key ->
        InvokeTx.requestBytes tx key (cString "test") noFlags
    , typeChangeRemovesAllBlocks "RCQBlockIntegrityTypeChangeNNIntRemovesAllBlocksFromDbHash" $ \tx key ->
        InvokeTx.requestNNInt128Add tx key 100 noFlags
    , testCase "RCQFullyConsumedDbHashMatchesEmptyDb" rcqFullyConsumedDbHashMatchesEmptyDb
    , testCase "RCQInsertAndCurrentBlockConsumeSameBlock" rcqInsertAndCurrentBlockConsumeSameBlock
    , testCase "RCQPartialDuplicateCurrentBlockConsume" rcqPartialDuplicateCurrentBlockConsume
    , testCase "RCQConsumeAllPastAndCurrentEntries" rcqConsumeAllPastAndCurrentEntries
    , testCase "RCQReplaceConsumesCommittedQueue" rcqReplaceConsumesCommittedQueue
    , testCase "RCQReplaceOfNonEmptyQueueIsTheConsumer" rcqReplaceOfNonEmptyQueueIsTheConsumer
    , testCase "RCQReplaceOfEmptyKeyIsNotTheConsumer" rcqReplaceOfEmptyKeyIsNotTheConsumer
    , testCase "DeleteRCQWithMultipleBlocks" deleteRcqWithMultipleBlocks
    , testCase "TwoInvokeTXsSameRCQ" twoInvokeTxsSameRcq
    , testCase "RCQPartialPastBlockConsumption" rcqPartialPastBlockConsumption
    , testCase "RCQInsertThenConsumeCurrentBlockDiffInvokeTX" rcqInsertThenConsumeCurrentBlockDiffInvokeTx
    , testCase "ReleaseBalanceRefundOnFreshAddressCrossTx" releaseBalanceRefundOnFreshAddressCrossTx
    , testCase "ReleaseBalanceRefundOnFreshAddressSameTx" releaseBalanceRefundOnFreshAddressSameTx
    , testCase "ObservationOnlyRCQCommitRefundsSnapshotOnce" observationOnlyRcqCommitRefundsSnapshotOnce
    ]

-- A request on a queue, which must succeed.
queue :: HasCallStack => InvokeTx -> ItemKey -> RetrocausalQueueDelta -> IO ()
queue tx key delta = ok (InvokeTx.requestRetrocausalQueue tx key delta noFlags)

-- Sync, commit the transaction.
finish :: HasCallStack => InvokeTx -> IO ()
finish tx = syncOk tx >> ok (InvokeTx.commit tx)

absent :: HasCallStack => String -> IO (HogDbStatus a) -> IO ()
absent what act =
  act >>= \case
    Left _ -> pure ()
    Right _ -> assertFailure (what ++ " should have been removed")

-- Changing a three-block queue into an item of another type removes all of
-- its blocks and its metadata, from the database and from the state hash.
typeChangeRemovesAllBlocks :: String -> (InvokeTx -> ItemKey -> IO (HogDbStatus ())) -> TestTree
typeChangeRemovesAllBlocks name request = testCase name $ withDb $ \dao -> do
  let contractAddr = addressOf kAddress
      rcqKey = makeKey kAddress 4
      entriesPerBlock = 100 :: Int
      numBlocks = 3 :: Int
  ok (Dao.writeAddressBalance dao contractAddr 10000000)
  ok (Dao.writeAddressMetadata dao contractAddr (deployedHash (sha256 (cString "delete")) 10))

  forM_ [0 .. numBlocks - 1] $ \blockIdx -> do
    block <- newBlock dao (fromIntegral blockIdx + 1)
    tx <- InvokeTx.newInvokeTx block
    queue tx rcqKey (insertDelta (replicate entriesPerBlock (fromIntegral blockIdx)))
    finish tx
    _ <- ok (BlockTx.close block emptyDbHash)
    ok (BlockTx.commit block)

  hashBefore <- Dao.computeFullDbHash dao

  block <- newBlock dao (fromIntegral numBlocks + 1)
  tx <- InvokeTx.newInvokeTx block
  ok (request tx rcqKey)
  finish tx
  hashAfter <- ok (BlockTx.close block hashBefore)
  ok (BlockTx.commit block)

  full <- Dao.computeFullDbHash dao
  hashAfter @?= full
  assertBool
    "db hash did not change after type change - blocks may not have been removed from db"
    (hashBefore /= hashAfter)

  forM_ [1 .. numBlocks] $ \n ->
    absent ("block " ++ show n) (Dao.readRetrocausalQueueBlock dao rcqKey (fromIntegral n))
  absent "metadata" (Dao.readRetrocausalQueueMetadata dao rcqKey)

-- A queue that was filled and then fully consumed leaves nothing in the
-- state hash.
rcqFullyConsumedDbHashMatchesEmptyDb :: Assertion
rcqFullyConsumedDbHashMatchesEmptyDb = withDb $ \dao -> withDb $ \dao2 -> do
  let contractAddr = addressOf kAddress
      rcqKey = makeKey kAddress 5
      numBlocks = 3 :: Int
      setup db = do
        ok (Dao.writeAddressBalance db contractAddr 10000000)
        ok (Dao.writeAddressMetadata db contractAddr (deployedHash (sha256 (cString "rcq_consumed")) 10))
  setup dao
  setup dao2

  forM_ [0 .. numBlocks - 1] $ \blockIdx -> do
    block <- newBlock dao (fromIntegral blockIdx + 1)
    tx <- InvokeTx.newInvokeTx block
    queue tx rcqKey (insertDelta [fromIntegral blockIdx, fromIntegral blockIdx + 0x10])
    finish tx
    _ <- ok (BlockTx.close block emptyDbHash)
    ok (BlockTx.commit block)

  do
    block <- newBlock dao (fromIntegral numBlocks + 1)
    tx <- InvokeTx.newInvokeTx block
    queue tx rcqKey (rcqDelta (consume (fromIntegral numBlocks) 0 []) [] [])
    finish tx
    _ <- ok (BlockTx.close block emptyDbHash)
    ok (BlockTx.commit block)

  forM_ [1 .. numBlocks] $ \n ->
    absent ("block " ++ show n) (Dao.readRetrocausalQueueBlock dao rcqKey (fromIntegral n))
  absent "metadata" (Dao.readRetrocausalQueueMetadata dao rcqKey)

  consumedHash <- Dao.computeFullDbHash dao
  emptyHash <- Dao.computeFullDbHash dao2
  assertBool "Fully consumed RCQ should leave no residual state in the db hash" (consumedHash == emptyHash)

rcqInsertAndCurrentBlockConsumeSameBlock :: Assertion
rcqInsertAndCurrentBlockConsumeSameBlock = withDb $ \dao -> do
  let addr = addressOf (kAddress + 34)
      rcqKey = makeKey (kAddress + 34) 1
  setupContractAddress dao addr
  commitBlockExpectDbHashMatchesFull dao 1 $ \tx -> queue tx rcqKey (insertDelta [0x01, 0x02])
  -- Insert new entries and consume one of them.
  commitBlockExpectDbHashMatchesFull dao 2 $ \tx ->
    queue tx rcqKey (rcqDelta (consume 0 0 [0x20]) [0x10, 0x20, 0x30] [])

-- Duplicate inserts with a single same-block consume leave the surplus
-- copies behind.
rcqPartialDuplicateCurrentBlockConsume :: Assertion
rcqPartialDuplicateCurrentBlockConsume = withDb $ \dao -> do
  let addr = addressOf (kAddress + 36)
      rcqKey = makeKey (kAddress + 36) 1
  setupContractAddress dao addr
  commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
    queue tx rcqKey (rcqDelta (consume 0 0 [0x07]) [0x09, 0x07, 0x07, 0x01, 0x07] [])

  block <- ok (Dao.readRetrocausalQueueBlock dao rcqKey 1)
  -- One 0x07 was consumed and two remain; blocks are stored sorted.
  let expected = map entry [0x01, 0x07, 0x07, 0x09]
  V.toList block.entries @?= expected
  meta <- ok (Dao.readRetrocausalQueueMetadata dao rcqKey)
  meta.live_entries @?= fromIntegral (length expected)

rcqConsumeAllPastAndCurrentEntries :: Assertion
rcqConsumeAllPastAndCurrentEntries = withDb $ \dao -> do
  let addr = addressOf (kAddress + 35)
      rcqKey = makeKey (kAddress + 35) 1
  setupContractAddress dao addr
  commitBlockExpectDbHashMatchesFull dao 1 $ \tx -> queue tx rcqKey (insertDelta [0x01])
  -- Insert, consume every past block and everything just inserted.
  commitBlockExpectDbHashMatchesFull dao 2 $ \tx ->
    queue tx rcqKey (rcqDelta (consume 1 0 [0xAA, 0xBB]) [0xAA, 0xBB] [])

-- A replace consumes every committed entry without the executor naming the
-- past-block position, and prunes the old blocks.
rcqReplaceConsumesCommittedQueue :: Assertion
rcqReplaceConsumesCommittedQueue = withDb $ \dao -> do
  let addr = addressOf (kAddress + 77390)
      rcqKey = makeKey (kAddress + 77390) 1
  setupContractAddress dao addr

  forM_ [1, 2] $ \i ->
    commitBlockExpectDbHashMatchesFull dao (fromIntegral i) $ \tx -> queue tx rcqKey (insertDelta [i, i + 0x10])

  -- Leave block 1 partially consumed.
  commitBlockExpectDbHashMatchesFull dao 3 $ \tx -> queue tx rcqKey (rcqDelta (consume 0 1 []) [] [])

  commitBlockExpectDbHashMatchesFull dao 4 $ \tx ->
    queue tx rcqKey (rcqDelta RetrocausalQueueConsume'kRcqReplace [0xCC] [])

  meta <- ok (Dao.readRetrocausalQueueMetadata dao rcqKey)
  meta.live_entries @?= 1
  meta.consume_state.max_fully_consumed_block_number @?= 2
  meta.consume_state.partial_consumed_number @?= 0
  meta.max_live_block_num @?= 3
  absent "block 1" (Dao.readRetrocausalQueueBlock dao rcqKey 1)
  absent "block 2" (Dao.readRetrocausalQueueBlock dao rcqKey 2)
  block <- ok (Dao.readRetrocausalQueueBlock dao rcqKey 3)
  V.toList block.entries @?= [entry 0xCC]

-- Replacing a queue that still has live entries consumes them, so it takes
-- the block's single consumer slot even though the delta carries no consume.
rcqReplaceOfNonEmptyQueueIsTheConsumer :: Assertion
rcqReplaceOfNonEmptyQueueIsTheConsumer = withDb $ \dao -> do
  let addr = addressOf (kAddress + 77391)
      rcqKey = makeKey (kAddress + 77391) 1
  setupContractAddress dao addr
  commitBlockExpectDbHashMatchesFull dao 1 $ \tx -> queue tx rcqKey (insertDelta [0x01])

  block <- newBlock dao 2
  do
    tx <- InvokeTx.newInvokeTx block
    queue tx rcqKey (rcqDelta RetrocausalQueueConsume'kRcqReplace [0x02] [])
    finish tx
  do
    tx <- InvokeTx.newInvokeTx block
    expectCode EConflict (InvokeTx.requestRetrocausalQueue tx rcqKey (rcqDelta (consume 1 0 []) [] []) noFlags)
    InvokeTx.abort tx

-- With nothing committed at the key, a replace consumes nothing and leaves
-- the consumer slot to another transaction.
rcqReplaceOfEmptyKeyIsNotTheConsumer :: Assertion
rcqReplaceOfEmptyKeyIsNotTheConsumer = withDb $ \dao -> do
  let addr = addressOf (kAddress + 77392)
      rcqKey = makeKey (kAddress + 77392) 1
  setupContractAddress dao addr

  baseHash <- Dao.computeFullDbHash dao
  block <- newBlock dao 1
  do
    tx <- InvokeTx.newInvokeTx block
    queue tx rcqKey (rcqDelta RetrocausalQueueConsume'kRcqReplace [0x01, 0x02] [])
    finish tx
  do
    tx <- InvokeTx.newInvokeTx block
    queue tx rcqKey (rcqDelta (consume 0 0 [0x01]) [] [])
    finish tx

  h <- ok (BlockTx.close block baseHash)
  ok (BlockTx.commit block)
  full <- Dao.computeFullDbHash dao
  h @?= full

  meta <- ok (Dao.readRetrocausalQueueMetadata dao rcqKey)
  meta.live_entries @?= 1

-- Explicit deletion removes every block and the metadata from the hash.
deleteRcqWithMultipleBlocks :: Assertion
deleteRcqWithMultipleBlocks = withDb $ \dao -> do
  let addr = addressOf (kAddress + 38)
      rcqKey = makeKey (kAddress + 38) 1
  setupContractAddress dao addr
  forM_ [1 .. 3] $ \i ->
    commitBlockExpectDbHashMatchesFull dao (fromIntegral i) $ \tx -> queue tx rcqKey (insertDelta [i])
  commitBlockExpectDbHashMatchesFull dao 4 $ \tx -> ok (InvokeTx.requestDeletion tx rcqKey noFlags)

-- Two transactions of one block inserting into the same queue.
twoInvokeTxsSameRcq :: Assertion
twoInvokeTxsSameRcq = withDb $ \dao -> do
  let addr = addressOf (kAddress + 41)
      rcqKey = makeKey (kAddress + 41) 1
  setupContractAddress dao addr
  twoTransactions dao 1 "Two InvokeTXs adding to same RCQ should produce matching hash"
    (\tx -> queue tx rcqKey (insertDelta [0x01, 0x02]))
    (\tx -> queue tx rcqKey (insertDelta [0x03]))

-- A block of two transactions whose incremental hash must match a rehash.
twoTransactions :: HasCallStack => Dao -> BlockHeight -> String -> (InvokeTx -> IO ()) -> (InvokeTx -> IO ()) -> IO ()
twoTransactions dao height message first second = do
  baseHash <- Dao.computeFullDbHash dao
  block <- newBlock dao height
  forM_ [first, second] $ \body -> do
    tx <- InvokeTx.newInvokeTx block
    body tx
    finish tx
  incremental <- ok (BlockTx.close block baseHash)
  ok (BlockTx.commit block)
  full <- Dao.computeFullDbHash dao
  assertBool message (incremental == full)

-- Consume part of a past block, then the rest of it.
rcqPartialPastBlockConsumption :: Assertion
rcqPartialPastBlockConsumption = withDb $ \dao -> do
  let addr = addressOf (kAddress + 42)
      rcqKey = makeKey (kAddress + 42) 1
  setupContractAddress dao addr
  commitBlockExpectDbHashMatchesFull dao 1 $ \tx -> queue tx rcqKey (insertDelta [0x01, 0x02, 0x03])
  -- Two of block 1's three entries, and a new entry.
  commitBlockExpectDbHashMatchesFull dao 2 $ \tx -> queue tx rcqKey (rcqDelta (consume 0 2 []) [0x10] [])
  -- The remaining entry of block 1.
  commitBlockExpectDbHashMatchesFull dao 3 $ \tx -> queue tx rcqKey (rcqDelta (consume 1 0 []) [0x20] [])

-- One transaction inserts; another of the same block consumes a past block
-- and one of the entries the first inserted.
rcqInsertThenConsumeCurrentBlockDiffInvokeTx :: Assertion
rcqInsertThenConsumeCurrentBlockDiffInvokeTx = withDb $ \dao -> do
  let addr = addressOf (kAddress + 49)
      rcqKey = makeKey (kAddress + 49) 1
  setupContractAddress dao addr
  commitBlockExpectDbHashMatchesFull dao 1 $ \tx -> queue tx rcqKey (insertDelta [0x01])
  twoTransactions dao 2 "RCQ insert then consume current block in different InvokeTXs"
    (\tx -> queue tx rcqKey (insertDelta [0xAA, 0xBB]))
    (\tx -> queue tx rcqKey (rcqDelta (consume 1 0 [0xAA]) [0xCC] []))

-- A storage refund to an address that exists only as of this block, from a
-- later transaction than the one that funded it.
releaseBalanceRefundOnFreshAddressCrossTx :: Assertion
releaseBalanceRefundOnFreshAddressCrossTx = withDb $ \dao -> do
  let addr = addressOf (kAddress + 99)
      rcqKey = makeKey (kAddress + 99) 1
  block <- newBlock dao 1

  -- Fund the fresh address and insert entries.
  do
    tx <- InvokeTx.newInvokeTx block
    ok (InvokeTx.requestNNInt128Add tx (makeAddressBalanceItemKey addr) 100000 noFlags)
    queue tx rcqKey (insertDelta [0 .. 9])
    finish tx

  -- Consume half of them, producing a small refund.
  do
    tx <- InvokeTx.newInvokeTx block
    queue tx rcqKey (rcqDelta (consume 0 0 [0 .. 4]) [] [])
    syncOk tx
    ok (InvokeTx.commit tx)

-- The same refund within the transaction that funded the address: the
-- balance must be committed before the queue that refunds to it.
releaseBalanceRefundOnFreshAddressSameTx :: Assertion
releaseBalanceRefundOnFreshAddressSameTx = withDb $ \dao -> do
  let addr = addressOf (kAddress + 100)
      rcqKey = makeKey (kAddress + 100) 1
  block <- newBlock dao 1
  tx <- InvokeTx.newInvokeTx block
  ok (InvokeTx.requestNNInt128Add tx (makeAddressBalanceItemKey addr) 100000 noFlags)
  queue tx rcqKey (insertDelta [0 .. 9])
  syncOk tx

  -- A child frame: the cumulative delta keeps every insert and adds a
  -- consume.
  _ <- InvokeTx.createSavepoint tx
  queue tx rcqKey (rcqDelta (consume 0 0 [0 .. 4]) [0 .. 9] [])
  syncOk tx
  ok (InvokeTx.commit tx)

-- An observation-only queue commit over a bytestring refunds the
-- bytestring's cost; a later insert must not refund it again.
observationOnlyRcqCommitRefundsSnapshotOnce :: Assertion
observationOnlyRcqCommitRefundsSnapshotOnce = withDb $ \dao -> do
  let initialBalance = 10000000
      owner = addressOf (kAddress + 400)
      key = makeItemKeyFromInt owner 1
      bytes = "\x42"
  ok (Dao.writeAddressBalance dao owner initialBalance)
  ok (Dao.writeBytes dao key bytes)
  baseHash <- Dao.computeFullDbHash dao

  block <- newBlockWith dao costModel 1 BlockExecutionMode'kBlockExecutionModeValidation
  forM_ [True, False] $ \observe -> do
    tx <- InvokeTx.newInvokeTx block
    queue tx key $
      if observe
        then rcqDelta RetrocausalQueueConsume'kRcqNoConsume [] [0x7a]
        else insertDelta [0x7a]
    finish tx

  h <- ok (BlockTx.close block baseHash)
  ok (BlockTx.commit block)
  full <- Dao.computeFullDbHash dao
  h @?= full

  balance <- ok (Dao.readAddressBalance dao owner)
  balance @?= initialBalance + Cost.bytestringCost costModel 1 - Cost.retrocausalQueueCost costModel 1
