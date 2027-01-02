-- | The retrocausal queue block integrity cases of the first half of
-- @hog_db_test.cc@: a queue's blocks are part of the state hash, and leave
-- it when they are consumed or the queue is deleted.
module Test.HogDb.Rcq1 (tests) where

import Control.Monad (forM_)
import Data.ByteString qualified as BS
import Data.Vector qualified as V
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.ChangeSet (emptyDbHash)
import Hogdb.Dao
import Hogdb.InvokeTx (InvokeTx)
import Hogdb.InvokeTx qualified as InvokeTx
import Hogdb.Types
import Test.HogDb.Support1
import Test.Tasty
import Test.Tasty.HUnit

kEntriesPerBlock, kNumBlocks :: Int
kEntriesPerBlock = 100
kNumBlocks = 3

-- A funded contract address and one queue of it, filled by three blocks of
-- a hundred entries each; an entry is one byte, the index of its block.
setupQueue :: HasCallStack => Dao -> Word64 -> BS.ByteString -> IO ItemKey
setupQueue dao item seed = do
  let contractAddr = addressOf kAddress
      rcqKey = makeKey kAddress item
  ok (writeAddressBalance dao contractAddr 10000000)
  ok (writeAddressMetadata dao contractAddr (deployedHash (sha256 (cString seed)) 10))
  forM_ [0 .. kNumBlocks - 1] $ \blockIdx ->
    oneTxBlock dao (fromIntegral blockIdx + 1) emptyDbHash $ \tx ->
      ok
        ( InvokeTx.requestRetrocausalQueue
            tx
            rcqKey
            (rcqInsert (replicate kEntriesPerBlock (BS.singleton (fromIntegral blockIdx))))
            noFlags
        )
  pure rcqKey

-- One transaction as a block on top of a base hash; the hash the block
-- reports.
oneTxBlock :: HasCallStack => Dao -> BlockHeight -> StorageLongHash -> (InvokeTx -> IO ()) -> IO StorageLongHash
oneTxBlock dao height baseHash fn = do
  block <- newBlock dao height
  tx <- InvokeTx.newInvokeTx block
  fn tx
  sync tx
  ok (InvokeTx.commit tx)
  h <- ok (BlockTx.close block baseHash)
  ok (BlockTx.commit block)
  pure h

noBlocksLeft :: HasCallStack => Dao -> ItemKey -> IO ()
noBlocksLeft dao rcqKey =
  forM_ [1 .. fromIntegral kNumBlocks] $ \blockNum ->
    readRetrocausalQueueBlock dao rcqKey blockNum >>= \r ->
      assertBool ("block " ++ show blockNum ++ " is gone") (either (const True) (const False) r)

tests :: TestTree
tests =
  testGroup
    "RCQBlockIntegrity"
    [ -- Changing a block's content behind the transaction layer changes the
      -- hash of the database: block contents are integrity protected.
      testCase "RCQBlockIntegrityBlockContentModificationChangesDbHash" $
        withDb $ \dao -> do
          rcqKey <- setupQueue dao 1 "x"
          originalHash <- computeFullDbHash dao

          original <- ok (readRetrocausalQueueBlock dao rcqKey 1)
          assertBool "the block has entries" (not (V.null original.entries))

          -- Change the first entry from 0 to 255, directly in the store.
          let modified = set @"entries" (original.entries V.// [(0, BS.singleton 255)]) original
          ok (writeRetrocausalQueueBlock dao rcqKey modified)
          _ <- ok (commit dao)

          reread <- ok (readRetrocausalQueueBlock dao rcqKey 1)
          assertBool "the entry changed" (BS.head (original.entries V.! 0) /= BS.head (reread.entries V.! 0))
          BS.head (reread.entries V.! 0) @?= 255
          assertBool "the block's bytes changed" (sha256 (encode original) /= sha256 (encode reread))

          computeFullDbHash dao >>= \now ->
            assertBool "modifying a queue block changes the state hash" (now /= originalHash)
    , testCase "RCQBlockIntegrityConsumeRemovesBlocksFromDbHash" $
        withDb $ \dao -> do
          rcqKey <- setupQueue dao 2 "consume"
          beforeHash <- computeFullDbHash dao

          -- Consume the first block completely.
          afterHash <- oneTxBlock dao (fromIntegral kNumBlocks + 1) beforeHash $ \tx ->
            ok (InvokeTx.requestRetrocausalQueue tx rcqKey (rcqConsumeUpTo 1) noFlags)

          computeFullDbHash dao >>= (@?= afterHash)
          assertBool "consuming a block changes the state hash" (afterHash /= beforeHash)
          readRetrocausalQueueBlock dao rcqKey 1 >>= \r ->
            assertBool "block 1 is gone" (either (const True) (const False) r)
    , testCase "RCQBlockIntegrityDeleteRemovesAllBlocksFromDbHash" $
        withDb $ \dao -> do
          rcqKey <- setupQueue dao 3 "delete"
          beforeHash <- computeFullDbHash dao

          -- Empty the queue by consuming every block.
          afterHash <- oneTxBlock dao (fromIntegral kNumBlocks + 1) beforeHash $ \tx ->
            ok (InvokeTx.requestRetrocausalQueue tx rcqKey (rcqConsumeUpTo (fromIntegral kNumBlocks)) noFlags)

          computeFullDbHash dao >>= (@?= afterHash)
          assertBool "emptying the queue changes the state hash" (afterHash /= beforeHash)
          noBlocksLeft dao rcqKey
    , -- Deleting the item outright, through the deletion lock, removes the
      -- queue's blocks and its metadata too.
      testCase "RCQBlockIntegrityExplicitDeletionRemovesAllBlocksFromDbHash" $
        withDb $ \dao -> do
          rcqKey <- setupQueue dao 4 "delete"
          beforeHash <- computeFullDbHash dao

          afterHash <- oneTxBlock dao (fromIntegral kNumBlocks + 1) beforeHash $ \tx ->
            ok (InvokeTx.requestDeletion tx rcqKey noFlags)

          computeFullDbHash dao >>= (@?= afterHash)
          assertBool "deleting the queue changes the state hash" (afterHash /= beforeHash)
          noBlocksLeft dao rcqKey
          readRetrocausalQueueMetadata dao rcqKey >>= \r ->
            assertBool "the metadata is gone" (either (const True) (const False) r)
    ]
