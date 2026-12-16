-- | The background publisher's balance-delta runs
-- (@hog_db/background_commit_worker_test.cc@): a block's deltas reach the
-- scheduler as an indexed run of bounded chunks.
module Test.BackgroundCommit (tests) where

import Control.Concurrent
import Control.Exception (bracket)
import Control.Monad
import Data.ByteString qualified as BS
import Data.IORef
import Data.List (sortOn)
import Data.Vector qualified as V
import Hogd.Base.Bytes (putLE64)
import Hogd.Protocol
import Hogdb.AuthSubscriptions (kMaxKeyChangesPerChunk, newAuthSubscriptions)
import Hogdb.BackgroundCommit
import Hogdb.BlockTx (CommitJob (..))
import Hogdb.XdrUtil
import Test.RpcSupport
import Test.Tasty
import Test.Tasty.HUnit
import X23.Rpc

makeDelta :: Word64 -> Delta
makeDelta i =
  Delta
    { address = putLE64 i <> BS.replicate 24 0
    , native_token_delta = int128ToXdr (fromIntegral i + 1)
    }

-- Runs a block of deltas through a worker that chunks at a bound and
-- returns what the scheduler side received, in arrival order.  Both ends of
-- the link cap a record at the given size.
runBlock :: HasCallStack => Int -> Int -> Int -> Int -> IO [NativeTokensTransferredChunk]
runBlock numDeltas maxDeltasPerChunk expectedChunks maxMessageSize = do
  received <- newIORef []
  let scheduler =
        schedDb1Service
          SchedDb1
            { scheddb_intro_shard = \_ -> pure (Now ())
            , scheddb_native_tokens_transferred_chunk = \chunk ->
                Now <$> atomicModifyIORef' received (\chunks -> (chunk : chunks, ()))
            }
  withLoopback maxMessageSize [scheduler] $ \client -> do
    subs <- newAuthSubscriptions kMaxKeyChangesPerChunk
    bracket (newBackgroundCommitWorker subs (Just client) maxDeltasPerChunk) stopBackgroundCommitWorker $ \worker -> do
      submitJob
        worker
        CommitJob
          { jobHeight = 9
          , jobKeyChanges = []
          , jobBalanceDeltas = [V.fromList (map (makeDelta . fromIntegral) [0 .. numDeltas - 1])]
          }
      eventually "the run to reach the scheduler side" $ do
        n <- length <$> readIORef received
        pure (if n >= expectedChunks then Just () else Nothing)
      -- Give a stray extra chunk a moment to show up before counting.
      threadDelay 50000
      reverse <$> readIORef received

-- Checks the chunks are the whole run, split at the bound, in whatever
-- order they were sent.
expectRun :: HasCallStack => [NativeTokensTransferredChunk] -> Int -> Int -> Assertion
expectRun arrived numDeltas maxDeltasPerChunk = do
  assertBool "something arrived" (not (null arrived))
  let chunks = sortOn (\chunk -> chunk.chunk_index) arrived
      chunkCount = length chunks
  forM_ (zip [0 ..] chunks) $ \(index, chunk) -> do
    chunk.block @?= 9
    chunk.chunk_index @?= fromIntegral index
    chunk.chunk_count @?= fromIntegral chunkCount
    assertBool "within the bound" (V.length chunk.deltas <= maxDeltasPerChunk)
    -- Every chunk but the last is full.
    when (index + 1 < chunkCount) (V.length chunk.deltas @?= maxDeltasPerChunk)
  concatMap (\chunk -> V.toList chunk.deltas) chunks @?= map (makeDelta . fromIntegral) [0 .. numDeltas - 1]

tests :: TestTree
tests =
  testGroup
    "background_commit_worker"
    [ testGroup
        "BackgroundCommitWorker"
        [ testCase "SplitsABlockIntoAnIndexedRunOfChunks" $ do
            chunks <- runBlock 7 3 3 defaultMaxMessageSize
            length chunks @?= 3
            expectRun chunks 7 3
        , testCase "FullChunksCarryNoTrailingEmptyChunk" $ do
            chunks <- runBlock 6 3 2 defaultMaxMessageSize
            length chunks @?= 2
            expectRun chunks 6 3
        , testCase "ABlockOverTheRecordCapGoesThroughAsChunks" overTheRecordCap
        , testCase "EmptyBlockStillSendsOneLastChunk" $ do
            chunks <- runBlock 0 3 1 defaultMaxMessageSize
            chunks @?= [NativeTokensTransferredChunk {block = 9, chunk_index = 0, chunk_count = 1, deltas = V.empty}]
        ]
    ]

-- As one record this block would be over the link's cap, so it would be
-- refused at framing; split at the chunk bound, each record is under the
-- cap and the whole block arrives.
overTheRecordCap :: Assertion
overTheRecordCap = do
  let maxMessageSize = 1024 * 1024
      numDeltas = 40000
      maxDeltasPerChunk = 10000
      asOneRecord =
        NativeTokensTransferredChunk
          { block = 9
          , chunk_index = 0
          , chunk_count = 1
          , deltas = V.fromList (map makeDelta [0 .. fromIntegral numDeltas - 1])
          }
  assertBool "one record would be over the cap" (BS.length (encode asOneRecord) > maxMessageSize)

  chunks <- runBlock numDeltas maxDeltasPerChunk 4 maxMessageSize
  length chunks @?= 4
  forM_ chunks $ \chunk -> assertBool "each chunk is under the cap" (BS.length (encode chunk) < maxMessageSize)
  expectRun chunks numDeltas maxDeltasPerChunk
