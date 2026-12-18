-- | Serving the committed tip to executors
-- (@hog_db/db_tip_serving_test.cc@): decided off the committed tip alone,
-- keyed on the height the caller opened its block with, and never served
-- from inside a commit's publication window.
module Test.DbTipServing (tests) where

import Control.Concurrent
import Control.Monad
import Hogd.Protocol
import Hogdb.Rpc.Exec
import Hogdb.RpcContext
import Test.RpcSupport
import Test.Tasty
import Test.Tasty.HUnit

-- | A context over an empty database, and @get_db_tip@ on it.
withServing :: (RpcContext -> (BlockID -> BlockHeight -> IO ExpectedDBTip) -> IO a) -> IO a
withServing act = withContext (const (pure ())) $ \ctx ->
  act ctx (curry (invoke (executorService ctx) databaseToExecutorInterfaceV1'get_db_tip))

errorOf :: ExpectedDBTip -> RPCError
errorOf = disc_ExpectedDBTip

-- | The tip served: its id and height.
served :: HasCallStack => ExpectedDBTip -> IO (BlockID, BlockHeight)
served = \case
  ExpectedDBTip'kRPCNone tip -> pure (tip.id, tip.value.proposal_header.block_height)
  other -> assertFailure ("the tip was refused: " ++ show (errorOf other))

tests :: TestTree
tests =
  testGroup
    "db_tip_serving"
    [ testGroup
        "DbTipServingTest"
        [ testCase "ServedWithoutAnyBlockSnapshot" servedWithoutAnyBlockSnapshot
        , testCase "RefusedOnceChainMovesPast" refusedOnceChainMovesPast
        , testCase "FutureHeightRefusedNotWaited" futureHeightRefusedNotWaited
        , testCase "SelfTipRefused" selfTipRefused
        , testCase "WaitsOutCommitPublication" waitsOutCommitPublication
        , testCase "NoWakeIsMissedUnderPublicationChurn" noWakeIsMissedUnderPublicationChurn
        , testCase "WokenReaderRefusesWhenItsSlotWasTaken" wokenReaderRefusesWhenItsSlotWasTaken
        ]
    ]

-- The core of height-keyed serving: no snapshot has been created for the
-- requesting block (as when the executor's block open outruns the
-- scheduler's create) and the tip still serves.
servedWithoutAnyBlockSnapshot :: Assertion
servedWithoutAnyBlockSnapshot = withServing $ \ctx getDbTip -> do
  commitTip ctx 700 5
  getDbTip 12345 6 >>= served >>= (@?= (700, 5))

-- A block whose slot the chain has already filled (a sibling committed at
-- its height), or that sits even further back, is dead: refused, never
-- waited for.
refusedOnceChainMovesPast :: Assertion
refusedOnceChainMovesPast = withServing $ \ctx getDbTip -> do
  commitTip ctx 700 5
  getDbTip 12345 5 >>= \r -> errorOf r @?= RPCError'kRPCBadBlockID
  getDbTip 12345 3 >>= \r -> errorOf r @?= RPCError'kRPCBadBlockID

-- A height whose parent never committed is refused promptly rather than
-- waited on: with no commit in flight there is nothing to wait for.
futureHeightRefusedNotWaited :: Assertion
futureHeightRefusedNotWaited = withServing $ \ctx getDbTip -> do
  commitTip ctx 700 5
  getDbTip 12345 9 >>= \r -> errorOf r @?= RPCError'kRPCBadBlockID

-- Loading a tip for the committed block itself is a caller bug (a view
-- opened on the tip's own id).
selfTipRefused :: Assertion
selfTipRefused = withServing $ \ctx getDbTip -> do
  commitTip ctx 700 5
  getDbTip 700 6 >>= \r -> errorOf r @?= RPCError'kRPCBadBlockID

-- A reader asking for the tip an in-flight commit is about to install waits
-- through the publication window and is served the post-commit tip: neither
-- the pre-commit tip nor a refusal.
waitsOutCommitPublication :: Assertion
waitsOutCommitPublication = withServing $ \ctx getDbTip -> do
  commitTip ctx 700 5
  publication <- holdPublication ctx 701
  releaser <- defer $ do
    threadDelay 50000
    -- Production's ordering: the tip advances inside the publication
    -- window, then the window closes.
    commitTip ctx 701 6
    releasePublication publication
  res <- getDbTip 999 7
  collect releaser
  served res >>= (@?= (701, 6))

-- Hammer the window between a reader's check for a publication and its
-- wait, with no sleeps: a missed wake is a reader left waiting with no one
-- to wake it, which shows up here as a hang.
noWakeIsMissedUnderPublicationChurn :: Assertion
noWakeIsMissedUnderPublicationChurn = withServing $ \ctx getDbTip -> do
  commitTip ctx 1 0
  forM_ [0 .. 299] $ \height -> do
    let committer = fromIntegral height + 2
    publication <- holdPublication ctx committer
    releaser <- defer (commitTip ctx committer (height + 1) >> releasePublication publication)
    -- Asks for the tip the in-flight commit installs; every interleaving of
    -- the two threads must end in a served tip.
    res <- getDbTip 99999 (height + 2)
    collect releaser
    served res >>= (@?= (committer, height + 1))

-- The other side of the wake: the commit that finishes publication fills
-- the waiter's own slot, so the woken reader must refuse rather than serve.
wokenReaderRefusesWhenItsSlotWasTaken :: Assertion
wokenReaderRefusesWhenItsSlotWasTaken = withServing $ \ctx getDbTip -> do
  commitTip ctx 700 5
  publication <- holdPublication ctx 701
  releaser <- defer $ do
    threadDelay 50000
    commitTip ctx 701 6
    releasePublication publication
  -- Asks for height 6: the very height the in-flight commit takes.
  res <- getDbTip 999 6
  collect releaser
  errorOf res @?= RPCError'kRPCBadBlockID
