-- | Narrowing of item changes: a port of
-- @hog_db/item_change_exclusive_test.cc@ and
-- @hog_db/item_change_auth_test.cc@ (less the cases that file comments
-- out).
module Test.ItemChange (tests) where

import Data.Maybe (isJust, isNothing)
import Data.Vector qualified as V
import Hogd.Protocol
import Hogdb.ItemChange
import Hogdb.ItemLock qualified as L
import Hogdb.ItemLock.Context
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel (..))
import Hogdb.StorageCost qualified as Cost
import Test.LockSupport
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao

tests :: TestTree
tests = testGroup "ItemChange" [exclusiveTests, authTests]

exclusiveTests :: TestTree
exclusiveTests =
  testGroup
    "exclusive"
    [ testCase "TestNarrow" $ do
        let change1 = bytesChange "hello"
            change2 = bytesChange "hello world"
            change3 = bytesChange "hello"
        assertBool "starts shared" (not (isExclusive change1))
        -- Different bytes cannot share a reservation.
        narrowed1 <- narrowed change1 change2
        assertBool "exclusive" (isExclusive narrowed1)
        -- And exclusivity sticks, even against equal bytes.
        assertBool "starts shared" (not (isExclusive change3))
        narrowed2 <- narrowed narrowed1 change3
        assertBool "still exclusive" (isExclusive narrowed2)
        narrowed3 <- narrowed narrowed2 change3
        assertBool "still exclusive" (isExclusive narrowed3)
    ]

-- A row with signers in slots 3, 9 and 11.
baseData :: AddressAuthData
baseData = makeBaseAuthData [(3, makeTestPkConfig 31 1), (9, makeTestPkConfig 32 2), (11, makeTestPkConfig 33 3)]

-- The model of the C++ fixture: only the base and per-byte costs are set.
model :: StorageCostModel
model =
  Cost.fromXdr
    StorageCostModelXdr
      { ext = ExtensionPoint'0
      , base_data_item_cost = 1000
      , bytestring_cost_per_byte = 10
      , base_contract_deployment_cost = 1000
      , contract_deployment_cost_per_byte = 10
      , auth_per_key_cost = 0
      , rcq_cost_per_entry = 0
      , replay_cache_cost_per_entry = 0
      , balance_cost = 0
      }

withCtx :: (LockContext -> IO ()) -> IO ()
withCtx act = withDao $ \dao -> act (mkLockContext dao 0 dummyKey model Params.defaultParams)

-- Reserve and commit a change on a fresh lock, and return the row the lock
-- would write.  The key counts are the ones the C++ test prices; this
-- model charges nothing per key, so they all come to the base cost.
commitAlone :: LockContext -> AuthDataItem -> Int -> Int -> IO AddressAuthData
commitAlone ctx item reservedKeys committedKeys = do
  lock <- L.newItemLockWithCost 0
  let change = authDataChange item
  lockNew lock ctx change >>= (@?= Right (Cost.authDataCost model reservedKeys))
  commit lock ctx change >>= (@?= Right (Cost.authDataCost model committedKeys))
  L.finalView lock ctx >>= \case
    L.FinalAuth (Just row) -> pure row
    other -> assertFailure ("expected an auth row, got " ++ show other)

authTests :: TestTree
authTests =
  testGroup
    "auth"
    [ testCase "Narrow" $ withCtx $ \ctx -> do
        let item = authDataItem baseData
            item2 = setNewPk 0 (makeTestPkConfig 1 10) (authDataItem baseData)
            item3 = setNewPk 0 Nothing (authDataItem baseData)
        -- Changes made against the same row narrow, whatever they change.
        narrowAuthDataItem item item2 @?= Right True
        narrowAuthDataItem item item2 @?= Right True
        narrowAuthDataItem item item3 @?= Right True
        row <- commitAlone ctx item 3 3
        mapM_ (\slot -> assertBool "empty slot" (isNothing (row.public_keys V.! slot))) [0, 1, 2]
    , testCase "a change made against another row is stale" $ do
        let other = set @"required_weight" 9 baseData
        narrowAuthDataItem (authDataItem baseData) (authDataItem other) @?= Left EStaleBlock
        narrowAuthDataItem authDataItemForMissingRow (authDataItem (authBase authDataItemForMissingRow)) @?= Left EStaleBlock
    , testCase "NarrowUncommitted" $ withCtx $ \ctx -> do
        let item = setNewPk 0 (makeTestPkConfig 1 10) (authDataItem baseData)
            item2 = setNewPk 3 (makeTestPkConfig 3 10) (setNewPk 1 (makeTestPkConfig 2 10) (authDataItem baseData))
        -- Narrowing only checks the two were made against the same row; it
        -- does not merge the other change's keys into this one.
        narrowAuthDataItem item item2 @?= Right True
        row <- commitAlone ctx item 3 3
        assertBool "slot 0 registered" (isJust (row.public_keys V.! 0))
        assertBool "slot 1 untouched" (isNothing (row.public_keys V.! 1))
        assertBool "slot 3 kept" (isJust (row.public_keys V.! 3))
    , testCase "CommitAndBuild" $ withCtx $ \ctx -> do
        let pk1 = makeTestPkConfig 1 10
            item = setNewPk 1 Nothing (setNewPk 0 pk1 (authDataItem baseData))
        row <- commitAlone ctx item 3 3
        row.public_keys V.! 0 @?= pk1
        row.public_keys V.! 1 @?= Nothing
    , testCase "DeleteKey" $ withCtx $ \ctx -> do
        let item = setNewPk 3 Nothing (authDataItem baseData)
        row <- commitAlone ctx item 3 2
        row.public_keys V.! 3 @?= Nothing
    ]
