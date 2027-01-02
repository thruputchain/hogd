-- | The auth data lock: a port of @hog_db/item_lock/auth_lock_test.cc@.
--
-- Not ported: the cases the C++ disables.  They describe several
-- transactions changing one address's signers in a block, which the lock
-- does not support.
module Test.ItemLock.Auth (tests) where

import Control.Monad
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Base.Int128
import Hogd.Protocol
import Hogdb.ItemChange
import Hogdb.ItemLock.Auth qualified as Auth
import Hogdb.ItemLock.Context
import Hogdb.ItemLock.Exclusive qualified as Exclusive
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel (..))
import Hogdb.StorageCost qualified as Cost
import Test.LockSupport
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao

-- A row whose listed slots each hold the key numbered like the slot.
baseWith :: [Word8] -> AddressAuthData
baseWith ids = makeBaseAuthData [(fromIntegral i, makeTestPkConfig i 100) | i <- ids]

item :: AddressAuthData -> [(Word32, PublicKeyConfigOpt)] -> AuthDataItem
item b = foldl (\acc (slot, config) -> setNewPk slot config acc) (authDataItem b)

pk :: Word8 -> PublicKeyConfigOpt
pk v = makeTestPkConfig v 100

cost :: Int -> Int128
cost = Cost.authDataCost kTestCostModel

withCtx :: (LockContext -> IO ()) -> IO ()
withCtx act = withDao $ \dao -> act (contextFor dao dummyKey)

try' :: Auth.AuthLock -> LockContext -> Maybe AuthDataItem -> Maybe AuthDataItem -> IO (HogDbStatus Int128)
try' lock ctx before next = Auth.tryAtomicChangeLock lock before next ctx

tests :: TestTree
tests =
  testGroup
    "AuthLock"
    [ testCase "BasicAcquireAndRelease" $ withCtx $ \ctx -> do
        lock <- Auth.newAuthLock (baseWith []) True
        let item1 = item (baseWith []) [(0, pk 1)]
        try' lock ctx Nothing (Just item1) >>= (@?= Right (cost 1))
        try' lock ctx (Just item1) Nothing >>= assertBool "released" . isRight'
    , testCase "MultipleKeysSameTransaction" $ withCtx $ \ctx -> do
        lock <- Auth.newAuthLock (baseWith []) True
        let item1 = item (baseWith []) [(0, pk 1), (1, pk 2), (2, pk 3)]
        try' lock ctx Nothing (Just item1) >>= (@?= Right (cost 3))
        try' lock ctx (Just item1) Nothing >>= assertBool "released" . isRight'
    , testCase "CommitSingleKey" $ withCtx $ \ctx -> do
        lock <- Auth.newAuthLock (baseWith []) True
        let change = item (baseWith []) [(0, pk 1)]
        void (expectRight (try' lock ctx Nothing (Just change)))
        Auth.commitChange lock True 0 change ctx >>= (@?= cost 1)
    , testCase "CommitMultipleKeys" $ withCtx $ \ctx -> do
        lock <- Auth.newAuthLock (baseWith []) True
        let change = item (baseWith []) [(0, pk 1), (1, pk 2), (5, pk 3)]
        void (expectRight (try' lock ctx Nothing (Just change)))
        Auth.commitChange lock True 0 change ctx >>= (@?= cost 3)
    , testCase "CommitWithBaseKeys" $ withCtx $ \ctx -> do
        let b = baseWith [0, 1]
        lock <- Auth.newAuthLock b True
        let change = item b [(2, pk 3)]
        void (expectRight (try' lock ctx Nothing (Just change)))
        committed <- Auth.commitChange lock True (cost 2) change ctx
        committed @?= cost 3 - cost 2
        committed @?= fromIntegral kTestCostModel.authPerKeyCost
    , testCase "StorageCostWithDeletedKey" $ withCtx $ \ctx -> do
        let b = baseWith [0, 1, 2]
        lock <- Auth.newAuthLock b True
        let change = item b [(1, Nothing)]
        -- The reservation is an upper bound: the cleared slot still counts.
        try' lock ctx Nothing (Just change) >>= (@?= Right (cost 3))
        committed <- Auth.commitChange lock True (cost 3) change ctx
        committed @?= cost 2 - cost 3
        committed @?= negate (fromIntegral kTestCostModel.authPerKeyCost)
    , testCase "AcquireCosts1" $ withCtx $ \ctx -> do
        let b = baseWith [0, 1, 2]
        lock <- Auth.newAuthLock b True
        let item1 = item b [(0, pk 1), (1, Nothing), (4, Nothing)]
        try' lock ctx Nothing (Just item1) >>= (@?= Right (cost 3))
        Auth.commitChange lock True 0 item1 ctx >>= (@?= cost 2)
    , testCase "SetRequiredWeight" $ withCtx $ \ctx -> do
        let b = baseWith [0, 1]
        lock <- Auth.newAuthLock b True
        let change = setNewRequiredWeight 2 (authDataItem b)
        try' lock ctx Nothing (Just change) >>= (@?= Right (cost 2))
        -- No change in the number of keys, so none in cost.
        Auth.commitChange lock True (cost 2) change ctx >>= (@?= 0)
        result <- Auth.buildResult lock 0
        result.required_weight @?= 2
    , testCase "RequiredWeightRollback" $ withCtx $ \ctx -> do
        let b = baseWith [0, 1]
            weight w = setNewRequiredWeight w (authDataItem b)
        lock <- Auth.newAuthLock b True
        void (expectRight (try' lock ctx Nothing (Just (weight 1))))
        void (expectRight (try' lock ctx (Just (weight 1)) (Just (weight 2))))
        void (expectRight (try' lock ctx (Just (weight 2)) (Just (weight 3))))
        void (expectRight (try' lock ctx (Just (weight 3)) (Just (weight 2))))
        void (Auth.commitChange lock False (cost 2) (weight 2) ctx)
        result <- Auth.buildResult lock 0
        result.required_weight @?= 2
    , testCase "AllKeysUsed" $ withCtx $ \ctx -> do
        lock <- Auth.newAuthLock (baseWith []) True
        let change = item (baseWith []) [(fromIntegral i, pk i) | i <- [0 .. kMaxSigners - 1]]
        try' lock ctx Nothing (Just change) >>= (@?= Right (cost kMaxSigners))
        Auth.commitChange lock True 0 change ctx >>= (@?= cost kMaxSigners)
    , testCase "RefusesAKeyAnotherSlotHolds" $ withCtx $ \ctx -> do
        let b = baseWith [0]
        lock <- Auth.newAuthLock b True
        -- The same key under another weight is still the same signer.
        expectConflict
          DbConflictCode'DuplicateSigner
          (\c -> try' lock c Nothing (Just (item b [(1, makeTestPkConfig 0 7)])))
          ctx
        -- The refusal left the lock free for the next transaction.
        try' lock ctx Nothing (Just (item b [(1, pk 1)])) >>= assertBool "distinct key admitted" . isRight'
    , testCase "RefusesOneKeyInTwoSlotsOfOneChange" $ withCtx $ \ctx ->
        forM_ [False, True] $ \rowExists -> do
          let start = if rowExists then authDataItem (baseWith []) else authDataItemForMissingRow
              duplicate = setNewPk 1 (makeTestPkConfig 5 9) (setNewPk 0 (pk 5) start)
          lock <- Auth.newAuthLock (authBase duplicate) rowExists
          expectConflict DbConflictCode'DuplicateSigner (\c -> try' lock c Nothing (Just duplicate)) ctx
    , testCase "AllowsReweightingAndMovingAKey" $ withCtx $ \ctx -> do
        let b = baseWith [0]
        lock <- Auth.newAuthLock b True
        let reweight = item b [(0, makeTestPkConfig 0 250)]
        void (expectRight (try' lock ctx Nothing (Just reweight)))
        void (expectRight (try' lock ctx (Just reweight) Nothing))
        let move = item b [(0, Nothing), (1, pk 0)]
        try' lock ctx Nothing (Just move) >>= assertBool "a move is not a duplicate" . isRight'
    , testCase "CommittedDuplicateBlocksOnlyFurtherCopies" $ withCtx $ \ctx -> do
        let b = set @"public_keys" ((baseWith []).public_keys V.// [(0, pk 3), (1, pk 3)]) (baseWith [])
        lock <- Auth.newAuthLock b True
        let unrelated = item b [(2, pk 4)]
        void (expectRight (try' lock ctx Nothing (Just unrelated)))
        void (expectRight (try' lock ctx (Just unrelated) Nothing))
        expectConflict DbConflictCode'DuplicateSigner (\c -> try' lock c Nothing (Just (item b [(2, pk 3)]))) ctx
    , testCase "ExclusiveReservationRefusesADuplicateSigner" $ withCtx $ \ctx -> do
        let b = baseWith [0]
            duplicate = setPermanentExclusive (authDataChange (item b [(1, makeTestPkConfig 0 7)]))
            distinct = setPermanentExclusive (authDataChange (item b [(1, pk 1)]))
        expectConflict DbConflictCode'DuplicateSigner (Exclusive.tryAtomicChangeLock duplicate) ctx
        Exclusive.tryAtomicChangeLock distinct ctx >>= (@?= Right (cost 2))
    ]
