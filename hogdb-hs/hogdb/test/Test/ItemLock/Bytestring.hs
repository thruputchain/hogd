-- | The bytestring lock: a port of
-- @hog_db/item_lock/bytestring_lock_test.cc@.
module Test.ItemLock.Bytestring (tests) where

import Data.ByteString qualified as BS
import Hogdb.ItemLock.Bytestring qualified as Bytestring
import Hogdb.ItemLock.Context
import Hogdb.StorageCost qualified as Cost
import Test.LockSupport
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao

withCtx :: (LockContext -> IO ()) -> IO ()
withCtx act = withDao $ \dao -> act (contextFor dao dummyKey)

tests :: TestTree
tests =
  testGroup
    "BytestringLock"
    [ testCase "BasicUsage" $ withCtx $ \ctx -> do
        let lock = Bytestring.newBytestringLock (BS.pack [0, 1, 2, 3])
            match = BS.pack [0, 1, 2, 3]
            nomatch = BS.pack [4, 5, 6, 7]
            try' before next = Bytestring.tryAtomicChangeLock lock before next ctx
        try' Nothing (Just match) >>= assertBool "same bytes" . isRight'
        try' (Just match) (Just match) >>= assertBool "same bytes again" . isRight'
        try' (Just match) Nothing >>= assertBool "release" . isRight'
        try' Nothing (Just nomatch) >>= assertBool "other bytes" . not . isRight'
        try' (Just match) (Just nomatch) >>= assertBool "change to other bytes" . not . isRight'
    , testCase "CommitCost" $ withCtx $ \ctx -> do
        let lock = Bytestring.newBytestringLock (BS.pack [0, 1, 2, 3])
        -- Only the commit that finalizes the lock pays for the item.
        Bytestring.commitChange lock True 0 ctx @?= Cost.bytestringCost kTestCostModel 4
        Bytestring.commitChange lock False 0 ctx @?= 0
    ]
