-- | Publishing a committed block's side effects off the commit path
-- (@hog_db/background_commit_worker.h@): its auth changes to the auth
-- subscribers and its native-token balance deltas to the scheduler.
module Hogdb.BackgroundCommit
  ( BackgroundCommitWorker
  , newBackgroundCommitWorker
  , kMaxDeltasPerChunk
  , submitJob
  , stopBackgroundCommitWorker
  ) where

import Control.Concurrent
import Control.Concurrent.STM hiding (check)
import Control.Exception
import Control.Monad
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.AuthSubscriptions
import Hogdb.BlockTx (CommitJob (..))
import Hogdb.ChunkRun
import X23.Rpc

-- | Deltas per chunk.  A delta encodes to 48 bytes, so a full chunk is
-- 12 MiB, far below the link's record cap.
kMaxDeltasPerChunk :: Int
kMaxDeltasPerChunk = 262144

data BackgroundCommitWorker = BackgroundCommitWorker
  { jobs :: !(TQueue CommitJob)
  , thread :: !ThreadId
  }

-- | Start the worker.  The scheduler connection is absent when the database
-- runs without a coordinator; the chunk size is a parameter for tests.
newBackgroundCommitWorker :: AuthSubscriptions -> Maybe Stream -> Int -> IO BackgroundCommitWorker
newBackgroundCommitWorker subs sched maxDeltasPerChunk = do
  check (maxDeltasPerChunk > 0) "max_deltas_per_chunk_ > 0"
  queue <- newTQueueIO
  tid <- forkIO (forever (atomically (readTQueue queue) >>= commitJob subs sched maxDeltasPerChunk))
  pure (BackgroundCommitWorker queue tid)

submitJob :: BackgroundCommitWorker -> CommitJob -> IO ()
submitJob w job = atomically (writeTQueue (jobs w) job)

stopBackgroundCommitWorker :: BackgroundCommitWorker -> IO ()
stopBackgroundCommitWorker = killThread . thread

-- The scheduler gates the next block on this block's balance deltas, so
-- once sending them fails the chain stalls either way: stop the process,
-- with the height and the cause, rather than stall silently.
commitJob :: AuthSubscriptions -> Maybe Stream -> Int -> CommitJob -> IO ()
commitJob subs sched maxDeltasPerChunk job = do
  r <- try $ do
    detachedPublishAuthChanges subs (jobHeight job) (jobKeyChanges job)
    forM_ sched $ \client -> dispatchBalanceDeltas client maxDeltasPerChunk job
  case r of
    Right () -> pure ()
    Left (e :: SomeException) -> case fromException e of
      Just (ae :: SomeAsyncException) -> throwIO ae
      Nothing ->
        panicIO
          ( "background commit of block "
              ++ show (jobHeight job)
              ++ " failed; its scheduler callback is lost: "
              ++ displayException e
          )

-- Send the block's balance deltas to the scheduler as a run of chunks.
-- This returns only once every chunk is acknowledged, so the next block's
-- run cannot start before then.
dispatchBalanceDeltas :: Stream -> Int -> CommitJob -> IO ()
dispatchBalanceDeltas client maxDeltasPerChunk job = do
  inFlight <- getNumCapabilities
  sendRun inFlight (chunkRun maxDeltasPerChunk (jobBalanceDeltas job)) $ \index count deltas ->
    call client schedDb1'scheddb_native_tokens_transferred_chunk $
      NativeTokensTransferredChunk {block = jobHeight job, chunk_index = index, chunk_count = count, deltas = deltas}
