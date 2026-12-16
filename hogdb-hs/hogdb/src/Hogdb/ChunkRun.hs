-- | Sending a block's worth of items as a run of bounded chunks
-- (@hogd/base/chunk_run_sender.h@).
--
-- The items of a run are the concatenation of its parts.  Chunk @i@ carries
-- items @[i * max, (i + 1) * max)@, and a run always has at least one chunk,
-- so a block with nothing to say still says so.  Several chunks are in
-- flight at once; the run is done when every chunk is acknowledged, and
-- fails if any chunk fails.
module Hogdb.ChunkRun
  ( chunkCount
  , chunkRun
  , sendRun
  ) where

import Control.Concurrent
import Control.Exception (SomeException, throwIO, try)
import Control.Monad
import Data.IORef
import Data.Vector (Vector)
import Data.Vector qualified as V
import Data.Word (Word32)
import Hogd.Base.Panic

-- | How many chunks a run of this many items has.
chunkCount :: Int -> Int -> Int
chunkCount maxPerChunk total
  | maxPerChunk <= 0 = panic "CHECK failed: max_items_per_chunk > 0"
  | otherwise = max 1 ((total + maxPerChunk - 1) `div` maxPerChunk)

-- | The chunks of a run, in order.
chunkRun :: Int -> [Vector a] -> [Vector a]
chunkRun maxPerChunk parts =
  [V.slice (i * maxPerChunk) (min maxPerChunk (total - i * maxPerChunk)) items | i <- [0 .. count - 1]]
  where
    items = V.concat parts
    total = V.length items
    count = chunkCount maxPerChunk total

-- | Send every chunk, at most @maxInFlight@ at a time; each call receives
-- the chunk's index, the run's chunk count, and the chunk.  Returns when all
-- have completed.  After a failure no further chunk is started, and the
-- first failure is rethrown once the chunks in flight have finished.
sendRun :: Int -> [Vector a] -> (Word32 -> Word32 -> Vector a -> IO ()) -> IO ()
sendRun maxInFlight chunks send = do
  when (maxInFlight <= 0) $ panicIO "CHECK failed: max_in_flight > 0"
  let count = length chunks
      indexed = V.fromList chunks
  next <- newIORef 0
  failed <- newIORef False
  let worker = do
        i <- atomicModifyIORef' next (\n -> (n + 1, n))
        stop <- readIORef failed
        when (i < count && not stop) $ do
          r <- try (send (fromIntegral i) (fromIntegral count) (indexed V.! i))
          case r of
            Left (e :: SomeException) -> writeIORef failed True >> throwIO e
            Right () -> worker
  dones <- replicateM (min count maxInFlight) $ do
    done <- newEmptyMVar
    _ <- forkIO (try worker >>= putMVar done)
    pure done
  outcomes <- mapM takeMVar dones
  case [e | Left e <- outcomes] of
    (e : _) -> throwIO (e :: SomeException)
    [] -> pure ()
