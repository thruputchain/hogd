-- | Tests of @hog_db_test.cc@ on the identity of a transaction
-- (@InvokeTxKeyTest@) and on the block reference a transaction holds.
--
-- In the C++ an @InvokeTX@ object owns a counted reference to its block and
-- gives it back in its destructor.  Here the reference belongs to the
-- transaction's entry in the RPC context: 'getInvokeTx' takes it when it
-- creates the transaction and 'closeInvokeTx' gives it back.
module Test.HogDb.InvokeTxLifetime (tests) where

import Control.Exception (bracket)
import Data.HashMap.Strict qualified as HM
import Data.Hashable (hash)
import Data.IORef
import Hogdb.Dao (Dao)
import Hogdb.RpcContext
import Hogdb.Types
import Test.HogDb.Support2
import Test.Tasty
import Test.Tasty.HUnit

tests :: TestTree
tests =
  testGroup
    "InvokeTxKeyTest and transaction lifetime"
    [ testCase "InvokeTxKeyTest.HashAndEquality" hashAndEquality
    , testCase "InvokeTxKeyTest.SynchronizedMapRoundTrip" mapRoundTrip
    , testCase "InvokeTxDestructorReleasesBlockTxReference" closingReleasesBlockReference
    , testCase "InvokeTxMoveTransfersBlockTxReference" oneReferencePerTransaction
    ]

-- Equal keys are equal and hash alike.  (The C++ test also pins its hash to
-- the XOR of the two ids' @std::hash@; that formula is the C++ container's
-- business and has no counterpart here.)
hashAndEquality :: Assertion
hashAndEquality = do
  let k1 = InvokeTxKey {blockTxId = 17, invokeTxId = 29}
      k2 = InvokeTxKey {blockTxId = 17, invokeTxId = 29}
      k3 = InvokeTxKey {blockTxId = 17, invokeTxId = 30}
  k1 @?= k2
  assertBool "keys of different transactions compare equal" (k1 /= k3)
  hash k1 @?= hash k2

-- The key in the kind of map the RPC context keeps its transactions in:
-- store, find, remove, and find nothing.
mapRoundTrip :: Assertion
mapRoundTrip = do
  table <- newIORef (HM.empty :: HM.HashMap InvokeTxKey Int)
  let key = InvokeTxKey {blockTxId = 42, invokeTxId = 99}
  modifyIORef' table (HM.insert key 1234)
  HM.lookup key <$> readIORef table >>= (@?= Just 1234)
  removed <- atomicModifyIORef' table (\m -> (HM.delete key m, HM.size m - HM.size (HM.delete key m)))
  removed @?= 1
  HM.lookup key <$> readIORef table >>= (@?= Nothing)

withContext :: Dao -> (RpcContext -> IO a) -> IO a
withContext dao = bracket open closeRpcContext
  where
    open = do
      ctx <- newRpcContext dao Nothing
      initializeCostModel ctx costModel
      pure ctx

-- A transaction holds the only reference to its block; once it is closed,
-- shutting the block down finds none outstanding.
closingReleasesBlockReference :: Assertion
closingReleasesBlockReference = withDb $ \dao -> withContext dao $ \ctx -> do
  arc <- ok (openBlockTx ctx 1 proposal)
  tx <- getInvokeTx ctx 1 7 >>= maybe (assertFailure "the block is open, but no transaction was created") pure
  closeInvokeTx ctx 1 7 tx
  initiateShutdown arc >>= assertBool "a reference to the block is still outstanding"

-- Fetching a transaction again hands back the one in the table without
-- taking a second reference, so closing it once releases the block
-- completely.  (The C++ test moves the @InvokeTX@ object, as inserting it
-- into the table does, and checks the reference is released exactly once.)
oneReferencePerTransaction :: Assertion
oneReferencePerTransaction = withDb $ \dao -> withContext dao $ \ctx -> do
  arc <- ok (openBlockTx ctx 1 proposal)
  _ <- getInvokeTx ctx 1 7 >>= maybe (assertFailure "no transaction was created") pure
  again <- getInvokeTx ctx 1 7 >>= maybe (assertFailure "the transaction was not found again") pure
  closeInvokeTx ctx 1 7 again
  initiateShutdown arc >>= assertBool "a reference to the block is still outstanding"
