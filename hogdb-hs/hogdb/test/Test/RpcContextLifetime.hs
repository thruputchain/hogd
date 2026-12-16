-- | How long a context keeps a block alive
-- (@hog_db/rpc_context_lifetime_test.cc@): an abandoned block goes exactly
-- when its last transaction closes.
module Test.RpcContextLifetime (tests) where

import Control.Concurrent
import Control.Monad
import Data.IORef
import Data.Maybe (isJust)
import Hogd.Protocol
import Hogdb.InvokeTx (InvokeTx)
import Hogdb.RpcContext
import Hogdb.Types
import Test.LockSupport (expectRight)
import Test.RpcSupport
import Test.TempDao
import Test.Tasty
import Test.Tasty.HUnit

withStockContext :: (RpcContext -> IO a) -> IO a
withStockContext act = withContext (const (pure ())) (\ctx -> stockContext ctx >> act ctx)

openProposal :: HasCallStack => RpcContext -> BlockTXID -> IO ()
openProposal ctx bid = void (expectRight (openBlockTx ctx bid BlockExecutionMode'kBlockExecutionModeProposal))

openTx :: HasCallStack => RpcContext -> BlockTXID -> InvokeTXID -> IO InvokeTx
openTx ctx bid iid = getInvokeTx ctx bid iid >>= maybe (assertFailure "the transaction does not exist") pure

-- | Abandon a block that still has transactions: it shuts down but cannot
-- be removed yet.
abandonBusy :: HasCallStack => RpcContext -> BlockTXID -> IO ()
abandonBusy ctx bid = do
  arc <- getBlockTx ctx bid False >>= maybe (assertFailure "the block does not exist") pure
  removable <- initiateShutdown arc
  removable @?= False

blockExists :: RpcContext -> BlockTXID -> IO Bool
blockExists ctx bid = isJust <$> getBlockTx ctx bid False

tests :: TestTree
tests =
  testGroup
    "rpc_context_lifetime"
    [ testGroup
        "RPCContextLifetimeTest"
        [ testCase "AbandonedBlockFreedAfterLastInvokeTxClose" abandonedBlockFreedAfterLastClose
        , testCase "ConcurrentClosesOfAbandonedBlockAreClean" concurrentClosesAreClean
        , testCase "TeardownWithOutstandingInvokeTxOnAbandonedBlock" teardownWithOutstandingTx
        ]
    ]

-- An abandoned block with outstanding invocations must be collected exactly
-- when the last invocation is closed.
abandonedBlockFreedAfterLastClose :: Assertion
abandonedBlockFreedAfterLastClose = withStockContext $ \ctx -> do
  openProposal ctx 1
  first <- openTx ctx 1 1
  second <- openTx ctx 1 2
  abandonBusy ctx 1

  closeInvokeTx ctx 1 1 first
  blockExists ctx 1 >>= (@?= True)

  closeInvokeTx ctx 1 2 second
  blockExists ctx 1 >>= (@?= False)

-- Concurrent closes of distinct invocations on an abandoned block must
-- leave the block removed, whichever close comes last.
concurrentClosesAreClean :: Assertion
concurrentClosesAreClean = withStockContext $ \ctx ->
  forM_ [1 .. 128] $ \bid -> do
    openProposal ctx bid
    first <- openTx ctx bid 1
    second <- openTx ctx bid 2
    abandonBusy ctx bid

    ready <- newIORef (0 :: Int)
    let racingClose iid itx = defer $ do
          atomicModifyIORef' ready (\n -> (n + 1, ()))
          let spin = readIORef ready >>= \n -> when (n < 2) (yield >> spin)
          spin
          closeInvokeTx ctx bid iid itx
    a <- racingClose 1 first
    b <- racingClose 2 second
    collect a
    collect b

    blockExists ctx bid >>= (@?= False)

-- Tearing the context down while an abandoned block still has an
-- outstanding invocation must be clean.
teardownWithOutstandingTx :: Assertion
teardownWithOutstandingTx = withDao $ \dao -> do
  ctx <- newRpcContext dao Nothing
  stockContext ctx
  openProposal ctx 1
  void (openTx ctx 1 1)
  abandonBusy ctx 1
  blockExists ctx 1 >>= (@?= True)
  closeRpcContext ctx
