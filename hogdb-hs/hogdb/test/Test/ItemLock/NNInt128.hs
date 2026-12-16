-- | The nonnegative-integer lock: a port of
-- @hog_db/item_lock/nnint128_lock_test.cc@.
module Test.ItemLock.NNInt128 (tests) where

import Data.Maybe (fromJust)
import Hogd.Base.Int128
import Hogdb.ItemChange
import Hogdb.ItemLock.Context
import Hogdb.ItemLock.NNInt128 qualified as NNInt
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel (..))
import Test.LockSupport
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao

withCtx :: (LockContext -> IO ()) -> IO ()
withCtx act = withDao $ \dao -> act (contextFor dao dummyKey)

try' :: NNInt.NNInt128Lock -> LockContext -> Maybe NNInt128 -> Maybe NNInt128 -> IO (HogDbStatus Int128)
try' lock ctx before next = NNInt.tryAtomicChangeLock lock before next ctx

admitted, refused :: IO (HogDbStatus Int128) -> IO ()
admitted act = act >>= assertBool "admitted" . isRight'
refused act = act >>= assertBool "refused" . not . isRight'

base :: Int128
base = fromIntegral kTestCostModel.baseItemCost

-- Narrowing that the test expects to succeed.
narrowOk :: NNInt128 -> NNInt128 -> NNInt128
narrowOk new old = fromJust (narrowNNInt128 new old)

capacity :: Int128 -> Word128
capacity = int128ToWord128

inBounds :: Int128 -> Int128 -> Bool
inBounds = NNInt.isCommittedValueInBounds

tests :: TestTree
tests =
  testGroup
    "NNInt128Lock"
    [ testCase "BasicUsage" $ withCtx $ \ctx -> do
        lock <- NNInt.newNNInt128Lock 100
        try' lock ctx Nothing (Just (mkNNInt128 100 10)) >>= (@?= Right base)
    , testCase "AddOverflow" $ withCtx $ \ctx -> do
        lock <- NNInt.newNNInt128Lock 1
        refused (try' lock ctx Nothing (Just (mkNNInt128 1 int128Max)))
        try' lock ctx Nothing (Just (mkNNInt128 1 (int128Max - 1))) >>= (@?= Right base)
    , testCase "SubOverflow" $ withCtx $ \ctx -> do
        lock <- NNInt.newNNInt128Lock 10
        let next = mkNNInt128 10 (-10)
            anotherSub = mkNNInt128 10 (-5)
        admitted (try' lock ctx Nothing (Just next))
        refused (try' lock ctx Nothing (Just anotherSub))
        admitted (try' lock ctx (Just next) Nothing)
        admitted (try' lock ctx Nothing (Just anotherSub))
    , testCase "AddAndSubNarrowing" $ withCtx $ \ctx -> do
        lock <- NNInt.newNNInt128Lock 100
        let first = mkNNInt128 100 (int128Max - 100)
            second = narrowOk (mkNNInt128 100 (-100)) first
            third = narrowOk (mkNNInt128 100 100) second
            fourth = mkNNInt128 100 (-101)
            other1 = mkNNInt128 100 100
            other2 = mkNNInt128 100 (-100)
        admitted (try' lock ctx Nothing (Just first))
        admitted (try' lock ctx (Just first) (Just second))
        admitted (try' lock ctx (Just second) (Just third))
        refused (try' lock ctx (Just third) (Just fourth))
        refused (try' lock ctx Nothing (Just other1))
        refused (try' lock ctx Nothing (Just other2))
        admitted (try' lock ctx (Just third) Nothing)
        admitted (try' lock ctx Nothing (Just other1))
        admitted (try' lock ctx Nothing (Just other2))
        NNInt.addCapacity lock >>= (@?= capacity (int128Max - 200))
        NNInt.subCapacity lock >>= (@?= 0)
    , testCase "AddAndSubAcquireAndRelease" $ withCtx $ \ctx -> do
        lock <- NNInt.newNNInt128Lock 100
        let add = mkNNInt128 100 100
            sub = narrowOk (mkNNInt128 100 (-100)) add
        admitted (try' lock ctx Nothing (Just add))
        admitted (try' lock ctx (Just add) (Just sub))
        admitted (try' lock ctx (Just sub) Nothing)
        NNInt.addCapacity lock >>= (@?= capacity (int128Max - 100))
        NNInt.subCapacity lock >>= (@?= 100)
    , testCase "HalfAcquireLock" $ withCtx $ \ctx -> do
        lock <- NNInt.newNNInt128Lock 100
        let tooMuchAdd = mkNNInt128 100 (int128Max - 99 - 50)
            tooMuchSub = mkNNInt128 100 (-51)
        admitted (try' lock ctx Nothing (Just (mkNNInt128 100 (-50))))
        admitted (try' lock ctx Nothing (Just (mkNNInt128 100 50)))
        refused (try' lock ctx Nothing (Just tooMuchAdd))
        refused (try' lock ctx Nothing (Just tooMuchSub))
        -- A reservation that fails on one bound must not keep the other.
        refused (try' lock ctx Nothing (Just (narrowOk (mkNNInt128 100 (-50)) tooMuchAdd)))
        refused (try' lock ctx Nothing (Just (narrowOk (mkNNInt128 100 100) tooMuchSub)))
        NNInt.addCapacity lock >>= (@?= capacity (int128Max - 100 - 50))
        NNInt.subCapacity lock >>= (@?= 50)
    , testCase "MultipleAddsOnValue" $ withCtx $ \ctx -> do
        lock <- NNInt.newNNInt128Lock 100
        let add = mkNNInt128 100 100
            add2 = narrowOk (mkNNInt128 100 50) add
        admitted (try' lock ctx Nothing (Just add))
        admitted (try' lock ctx (Just add) (Just add2))
        NNInt.addCapacity lock >>= (@?= capacity (int128Max - 200))
        NNInt.subCapacity lock >>= (@?= 100)
        NNInt.commitChange True 0 ctx @?= base
        NNInt.baseAndDelta lock >>= (@?= (100, 50))
    , testCase "NegativeBase" $ withCtx $ \ctx -> do
        -- A negative base leaves more than INT128_MAX of room to add, and
        -- none to subtract.
        lock <- NNInt.newNNInt128Lock (-100)
        NNInt.addCapacity lock >>= (@?= capacity int128Max + 100)
        NNInt.subCapacity lock >>= (@?= 0)
        let add = mkNNInt128 (-100) 100
            bigAdd = mkNNInt128 (-100) int128Max
        admitted (try' lock ctx Nothing (Just add))
        NNInt.addCapacity lock >>= (@?= capacity int128Max)
        NNInt.subCapacity lock >>= (@?= 0)
        refused (try' lock ctx Nothing (Just (mkNNInt128 (-100) (-100))))
        admitted (try' lock ctx Nothing (Just bigAdd))
        NNInt.commitChange True 0 ctx @?= base
        NNInt.commitChange False 0 ctx @?= 0
        -- The delta is INT128_MAX + 100, which only fits as a wrapped value.
        NNInt.baseAndDelta lock >>= (@?= (-100, word128ToInt128 (capacity int128Max + 100)))
        NNInt.addCapacity lock >>= (@?= 0)
        NNInt.subCapacity lock >>= (@?= 0)
    , testCase "NegativeBaseRejectsAddPastCapacity" $ withCtx $ \ctx -> do
        lock <- NNInt.newNNInt128Lock (-100)
        admitted (try' lock ctx Nothing (Just (mkNNInt128 (-100) 100)))
        admitted (try' lock ctx Nothing (Just (mkNNInt128 (-100) int128Max)))
        refused (try' lock ctx Nothing (Just (mkNNInt128 (-100) 1)))
    , testCase "IsCommittedValueInBoundsRejectsWrappedOutOfBoundsValue" $
        inBounds (-100) (int128Min + 100) @?= False
    , testCase "CommittedValueInBoundsPositiveBase" $ do
        inBounds 100 0 @?= True
        inBounds 100 (-100) @?= True
        inBounds 100 50 @?= True
        inBounds 100 (-101) @?= False
    , testCase "CommittedValueInBoundsNegativeBase" $ do
        inBounds (-100) 0 @?= True
        inBounds (-100) 100 @?= True
        inBounds (-100) (int128Min + 100) @?= False
    , testCase "CommittedValueInBoundsZeroBase" $ do
        inBounds 0 0 @?= True
        inBounds 0 1 @?= True
        inBounds 0 (-1) @?= False
        inBounds 0 int128Max @?= True
    , testCase "CommittedValueInBoundsExtremeBase" $ do
        inBounds int128Max 0 @?= True
        inBounds int128Max (negate int128Max) @?= True
        inBounds int128Max 1 @?= False
        inBounds int128Min 0 @?= True
        inBounds int128Min int128Max @?= True
    , testCase "ZeroBase" $ withCtx $ \ctx -> do
        lock <- NNInt.newNNInt128Lock 0
        NNInt.addCapacity lock >>= (@?= capacity int128Max)
        NNInt.subCapacity lock >>= (@?= 0)
        refused (try' lock ctx Nothing (Just (mkNNInt128 0 (-1))))
        admitted (try' lock ctx Nothing (Just (mkNNInt128 0 100)))
    , testCase "MaxBase" $ withCtx $ \ctx -> do
        lock <- NNInt.newNNInt128Lock int128Max
        NNInt.addCapacity lock >>= (@?= 0)
        NNInt.subCapacity lock >>= (@?= int128Max)
        refused (try' lock ctx Nothing (Just (mkNNInt128 int128Max 1)))
        admitted (try' lock ctx Nothing (Just (mkNNInt128 int128Max (-1))))
    , testCase "MinBase" $ withCtx $ \ctx -> do
        lock <- NNInt.newNNInt128Lock int128Min
        NNInt.addCapacity lock >>= (@?= word128Max)
        NNInt.subCapacity lock >>= (@?= 0)
        refused (try' lock ctx Nothing (Just (mkNNInt128 int128Min (-1))))
        admitted (try' lock ctx Nothing (Just (mkNNInt128 int128Min 1)))
    , testCase "BaseMismatchRejectsConflict" $ withCtx $ \ctx -> do
        lock <- NNInt.newNNInt128Lock 100
        refused (try' lock ctx Nothing (Just (mkNNInt128 200 10)))
    ]
