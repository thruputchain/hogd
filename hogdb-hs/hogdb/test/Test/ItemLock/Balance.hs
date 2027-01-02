-- | The balance lock: a port of @hog_db/item_lock/balance_lock_test.cc@.
module Test.ItemLock.Balance (tests) where

import Control.Monad
import Data.IORef
import Hogd.Base.Int128
import Hogd.Protocol
import Hogdb.ItemChange
import Hogdb.ItemLock.Balance qualified as Balance
import Hogdb.ItemLock.Context
import Hogdb.Status
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Test.LockSupport
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao

withCtx :: (LockContext -> IO ()) -> IO ()
withCtx act = withDao $ \dao -> act (contextFor dao (makeAddressBalanceItemKey (makeAddressFromInt 0)))

try' :: Balance.BalanceLock -> LockContext -> Maybe Balance -> Maybe Balance -> IO (HogDbStatus Int128)
try' lock ctx before next = Balance.tryAtomicChangeLock lock before next ctx

admitted, refused :: IO (HogDbStatus Int128) -> IO ()
admitted act = act >>= assertBool "admitted" . isRight'
refused act = act >>= assertBool "refused" . not . isRight'

capacity :: Int128 -> Word128
capacity = int128ToWord128

rowCost, balanceRowCost :: Int128
rowCost = Cost.nnintCost kTestCostModel
balanceRowCost = Cost.balanceCost kTestCostModel

tests :: TestTree
tests =
  testGroup
    "BalanceLock"
    [ testCase "BasicUsage" $ withCtx $ \ctx -> do
        lock <- Balance.newBalanceLock (Just 100)
        try' lock ctx Nothing (Just (mkBalance 10)) >>= (@?= Right 0)
    , testCase "AddOverflow" $ withCtx $ \ctx -> do
        lock <- Balance.newBalanceLock (Just 1)
        refused (try' lock ctx Nothing (Just (mkBalance int128Max)))
        try' lock ctx Nothing (Just (mkBalance (int128Max - 1))) >>= (@?= Right 0)
    , testCase "SubOverflow" $ withCtx $ \ctx -> do
        lock <- Balance.newBalanceLock (Just 10)
        let next = mkBalance (-10)
            anotherSub = mkBalance (-5)
        admitted (try' lock ctx Nothing (Just next))
        refused (try' lock ctx Nothing (Just anotherSub))
        admitted (try' lock ctx (Just next) Nothing)
        admitted (try' lock ctx Nothing (Just anotherSub))
    , testCase "AddAndSubNarrowing" $ withCtx $ \ctx -> do
        lock <- Balance.newBalanceLock (Just 100)
        let first = mkBalance (int128Max - 100)
            second = narrowBalance (mkBalance (-100)) first
            third = narrowBalance (mkBalance 100) second
            fourth = mkBalance (-101)
            other1 = mkBalance 100
            other2 = mkBalance (-100)
        admitted (try' lock ctx Nothing (Just first))
        admitted (try' lock ctx (Just first) (Just second))
        admitted (try' lock ctx (Just second) (Just third))
        refused (try' lock ctx (Just third) (Just fourth))
        -- The transaction's reservation still covers the whole range.
        refused (try' lock ctx Nothing (Just other1))
        refused (try' lock ctx Nothing (Just other2))
        admitted (try' lock ctx (Just third) Nothing)
        admitted (try' lock ctx Nothing (Just other1))
        admitted (try' lock ctx Nothing (Just other2))
        Balance.addCapacity lock >>= (@?= capacity (int128Max - 200))
        Balance.subCapacity lock >>= (@?= 0)
    , testCase "AddAndSubAcquireAndRelease" $ withCtx $ \ctx -> do
        lock <- Balance.newBalanceLock (Just 100)
        let add = mkBalance 100
            sub = narrowBalance (mkBalance (-100)) add
        admitted (try' lock ctx Nothing (Just add))
        admitted (try' lock ctx (Just add) (Just sub))
        admitted (try' lock ctx (Just sub) Nothing)
        Balance.addCapacity lock >>= (@?= capacity (int128Max - 100))
        Balance.subCapacity lock >>= (@?= 100)
    , testCase "HalfAcquireLock" $ withCtx $ \ctx -> do
        lock <- Balance.newBalanceLock (Just 100)
        let tooMuchAdd = mkBalance (int128Max - 99 - 50)
            tooMuchSub = mkBalance (-51)
        admitted (try' lock ctx Nothing (Just (mkBalance (-50))))
        admitted (try' lock ctx Nothing (Just (mkBalance 50)))
        refused (try' lock ctx Nothing (Just tooMuchAdd))
        refused (try' lock ctx Nothing (Just tooMuchSub))
        -- A reservation that fails on one bound must not keep the other.
        refused (try' lock ctx Nothing (Just (narrowBalance (mkBalance (-50)) tooMuchAdd)))
        refused (try' lock ctx Nothing (Just (narrowBalance (mkBalance 100) tooMuchSub)))
        Balance.addCapacity lock >>= (@?= capacity (int128Max - 100 - 50))
        Balance.subCapacity lock >>= (@?= 50)
    , testCase "MultipleAddsOnValue" $ withCtx $ \ctx -> do
        lock <- Balance.newBalanceLock (Just 100)
        let add = mkBalance 100
            add2 = narrowBalance (mkBalance 50) add
        admitted (try' lock ctx Nothing (Just add))
        admitted (try' lock ctx (Just add) (Just add2))
        Balance.addCapacity lock >>= (@?= capacity (int128Max - 200))
        Balance.subCapacity lock >>= (@?= 100)
        Balance.commitChange @?= 0
    , testCase "NewBalanceStorageCost" $ withCtx $ \ctx -> do
        lock <- Balance.newBalanceLock Nothing
        assertBool "the row has a cost" (balanceRowCost > 0)
        -- The first credit to a new balance pays for the balance's own row.
        refused (try' lock ctx Nothing (Just (mkBalance (balanceRowCost - 1))))
        admitted (try' lock ctx Nothing (Just (mkBalance balanceRowCost)))
        Balance.buildResult lock ctx >>= (@?= 0)
        admitted (try' lock ctx Nothing (Just (mkBalance 10000)))
        Balance.buildResult lock ctx >>= (@?= 10000)
    , testCase "OppositeSignDeltaOverflowReturnsConflict" $ withDao $ \dao -> do
        -- Narrowing a balance checks nothing against a base, so a narrowed
        -- change of the opposite sign can carry a delta that takes the
        -- committed value out of range.  The lock must refuse it rather
        -- than overflow.
        let ctx = contextFor dao (makeAddressBalanceItemKey (makeAddressFromInt 2957))
        do
          lock <- Balance.newBalanceLock (Just 1)
          let first = mkBalance (-1)
              second = narrowBalance (mkBalance int128Max) first
          admitted (try' lock ctx Nothing (Just first))
          expectConflict DbConflictCode'Overflow (\c -> try' lock c (Just first) (Just second)) ctx
        do
          lock <- Balance.newBalanceLock (Just 100)
          let first = mkBalance 1
              second = narrowBalance (mkBalance int128Min) first
          admitted (try' lock ctx Nothing (Just first))
          expectConflict DbConflictCode'InsufficientFunds (\c -> try' lock c (Just first) (Just second)) ctx
    , testCase "FreshBalanceCapacityIsInt128Max" $ withCtx $ \ctx -> do
        lock <- Balance.newBalanceLock Nothing
        Balance.addCapacity lock >>= (@?= capacity int128Max)
        admitted (try' lock ctx Nothing (Just (mkBalance int128Max)))
        refused (try' lock ctx Nothing (Just (mkBalance balanceRowCost)))
    , testCase "RefundDoesNotConsumeCapacity" $ withCtx $ \ctx -> do
        lock <- Balance.newBalanceLock (Just 100)
        Balance.addCapacity lock >>= (@?= capacity (int128Max - 100))
        Balance.subCapacity lock >>= (@?= 100)
        admitted (try' lock ctx Nothing (Just (mkBalance (-50))))
        Balance.rawDelta lock >>= (@?= -50)
        Balance.addCapacity lock >>= (@?= capacity (int128Max - 100))
        Balance.subCapacity lock >>= (@?= 50)
        Balance.addCommittedCredit lock 50
        Balance.rawDelta lock >>= (@?= 0)
        Balance.buildResult lock ctx >>= (@?= 100)
        -- A refund neither consumes add capacity nor hands back sub
        -- capacity.
        Balance.addCapacity lock >>= (@?= capacity (int128Max - 100))
        Balance.subCapacity lock >>= (@?= 50)
    , testCase "RefundCommitsWhenAddCapacityIsSmallerThanRefund" $ withCtx $ \ctx -> do
        let base = int128Max - (rowCost - 1)
        lock <- Balance.newBalanceLock (Just base)
        Balance.addCapacity lock >>= assertBool "less room than the refund" . (< capacity rowCost)
        admitted (try' lock ctx Nothing (Just (mkBalance (negate rowCost))))
        Balance.addCommittedCredit lock rowCost
        Balance.rawDelta lock >>= (@?= 0)
        Balance.buildResult lock ctx >>= (@?= base)
        Balance.addCapacity lock >>= (@?= capacity (rowCost - 1))
    , testCase "RefundAgainstZeroAddCapacityCommits" $ withCtx $ \ctx -> do
        lock <- Balance.newBalanceLock (Just int128Max)
        Balance.addCapacity lock >>= (@?= 0)
        admitted (try' lock ctx Nothing (Just (mkBalance (negate rowCost))))
        Balance.buildResult lock ctx >>= (@?= int128Max - rowCost)
        Balance.addCommittedCredit lock rowCost
        Balance.rawDelta lock >>= (@?= 0)
        Balance.buildResult lock ctx >>= (@?= int128Max)
        Balance.addCapacity lock >>= (@?= 0)
    , testCase "RefundedCapacityStaysAvailableToALaterReservation" $ withCtx $ \ctx -> do
        lock <- Balance.newBalanceLock (Just (int128Max - 3 * rowCost))
        Balance.addCapacity lock >>= (@?= capacity (3 * rowCost))
        admitted (try' lock ctx Nothing (Just (mkBalance (negate rowCost))))
        Balance.addCommittedCredit lock rowCost
        Balance.rawDelta lock >>= (@?= 0)
        -- The refund must not strand capacity the rest of the block needs.
        (ctx', sink) <- withReason ctx
        admitted (try' lock ctx' Nothing (Just (mkBalance (3 * rowCost))))
        readIORef sink >>= (@?= Nothing)
        Balance.addCapacity lock >>= (@?= 0)
        Balance.buildResult lock ctx >>= (@?= int128Max)
    , testCase "MultipleRefundsAccumulate" $ withCtx $ \ctx -> do
        let base = int128Max - (rowCost - 1)
        lock <- Balance.newBalanceLock (Just base)
        replicateM_ 3 (admitted (try' lock ctx Nothing (Just (mkBalance (negate rowCost)))))
        Balance.rawDelta lock >>= (@?= -3 * rowCost)
        Balance.addCommittedCredit lock rowCost
        Balance.addCommittedCredit lock rowCost
        Balance.rawDelta lock >>= (@?= negate rowCost)
        Balance.buildResult lock ctx >>= (@?= base - rowCost)
        Balance.committedDelta lock ctx >>= (@?= negate rowCost)
        Balance.addCapacity lock >>= (@?= capacity (rowCost - 1))
    , testCase "RefundOnFreshBalanceChargesRowCostOnce" $ withCtx $ \ctx -> do
        lock <- Balance.newBalanceLock Nothing
        Balance.subCapacity lock >>= (@?= 0)
        let netCredit = balanceRowCost + 4 * rowCost - 2 * rowCost
            expected = netCredit + rowCost - balanceRowCost
        admitted (try' lock ctx Nothing (Just (mkBalance netCredit)))
        Balance.addCommittedCredit lock rowCost
        Balance.buildResult lock ctx >>= (@?= expected)
        Balance.committedDelta lock ctx >>= (@?= expected)
        Balance.addCapacity lock >>= (@?= capacity (int128Max - netCredit))
    ]
