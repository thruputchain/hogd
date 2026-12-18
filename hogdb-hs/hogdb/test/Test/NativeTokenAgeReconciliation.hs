-- | Startup reconciliation of native-token age rows (the
-- @StartupNativeTokenAgeReconciliation*@ cases of @hog_db_test.cc@) and the
-- weighted average age it relies on (@average_age.h@; expected values taken
-- from the C++ @AverageAge::compute@).
module Test.NativeTokenAgeReconciliation (tests) where

import Control.Exception (evaluate, try)
import Data.Bits (shiftL)
import Data.Vector qualified as V
import Hogd.Base.Int128
import Hogd.Base.Panic (PanicException)
import Hogd.Protocol
import Hogdb.ChangeSet (emptyDbHash)
import Hogdb.Dao
import Hogdb.NativeTokenAgeReconciliation
import Hogdb.Status
import Hogdb.Store
import Hogdb.Types
import Hogdb.XdrUtil
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao

ok :: IO (HogDbStatus a) -> IO a
ok act = act >>= either (\e -> assertFailure ("unexpected error: " ++ hogDbMessage e)) pure

account :: Address
account = makeAddressFromInt 0xdeadbeef

-- The height of the committed tip a test recovers at.  Every age the tests
-- persist is at or before it, as on a real chain.
recoveredHeight :: BlockHeight
recoveredHeight = 51

-- Counts and average ages, in group order: to schedule, already scheduled,
-- received.
makeAge :: (Word128, Word128, Word128) -> (BlockHeight, BlockHeight, BlockHeight) -> NativeTokenAge
makeAge (toSchedule, alreadyScheduled, received) (toScheduleAge, alreadyScheduledAge, receivedAge) =
  NativeTokenAge
    { address = addressBytes account
    , num_native_tokens = V.fromList (map word128ToXdr [toSchedule, alreadyScheduled, received])
    , average_ages = V.fromList [toScheduleAge, alreadyScheduledAge, receivedAge]
    }

counts :: NativeTokenAge -> [Word128]
counts age = map word128FromXdr (V.toList age.num_native_tokens)

-- Seed a balance and an age row, reconcile, and return the row.
reconciled :: Int128 -> NativeTokenAge -> BlockHeight -> IO NativeTokenAge
reconciled balance age height = withDao $ \dao -> do
  ok (writeAddressBalance dao account balance)
  ok (writeAddressAverageNativeTokenAge dao age)
  ok (reconcileStartupNativeTokenAges dao height)
  ok (readAddressAverageNativeTokenAge dao account)

-- Seed rows and return why reconciliation refuses them.
refusal :: Maybe Int128 -> Maybe NativeTokenAge -> BlockHeight -> IO (HogDbStatus ())
refusal balance age height = withDao $ \dao -> do
  mapM_ (ok . writeAddressBalance dao account) balance
  mapM_ (ok . writeAddressAverageNativeTokenAge dao) age
  reconcileStartupNativeTokenAges dao height

tests :: TestTree
tests =
  testGroup
    "NativeTokenAgeReconciliation"
    [ testGroup
        "average age"
        [ testCase "weights by token count and rounds up" $ do
            averageAge 10 100 30 200 @?= 175
            averageAge 30 200 10 100 @?= 175
            averageAge 1 0 2 1 @?= 1
            averageAge 3 10 3 10 @?= 10
            averageAge 1 (-1) 1 4 @?= 2
        , testCase "an empty group does not move the average" $ do
            averageAge 0 5 7 9 @?= 9
            averageAge 7 9 0 5 @?= 9
        , testCase "products beyond 128 bits stay exact" $ do
            averageAge (1 `shiftLW` 100) 3 (1 `shiftLW` 126) 1000000000000 @?= 999999985099
            averageAge (word128Max - 5) 0 5 maxBound @?= 1
            averageAge 5 maxBound (word128Max - 5) 0 @?= 1
        , testCase "no tokens at all is a bug" $
            try (evaluate (averageAge 0 1 0 2)) >>= \case
              Left (_ :: PanicException) -> pure ()
              Right v -> assertFailure ("returned " ++ show v)
        ]
    , -- The 6 missing tokens join the received group as if they arrived at
      -- the recovered height: (2 * 30 + 6 * 51) / 8 = 45.75, rounded up as the
      -- scheduler rounds.  The other groups are untouched.
      testCase "credits a deficit as received at the tip" $ do
        age <- reconciled 15 (makeAge (4, 3, 2) (10, 20, 30)) recoveredHeight
        counts age @?= [4, 3, 8]
        V.toList age.average_ages @?= [10, 20, 46]
    , -- A newly funded account recovering an all-zero row must not inherit
      -- the genesis to-schedule age.
      testCase "gives a newly funded account the tip age" $ do
        age <- reconciled 100 (makeAge (0, 0, 0) (0, 0, 0)) recoveredHeight
        counts age @?= [0, 0, 100]
        age.average_ages V.! kNativeTokenAgeGroupReceived @?= recoveredHeight
    , -- 2^125 received tokens at age 1024 weigh 2^135, past 128 bits, yet the
      -- blend with 2^125 missing tokens at the recovered height stays exact:
      -- equal halves at 1024 and 2051 average to 1537.5, rounded up.
      testCase "blends a huge received group exactly" $ do
        let received = 1 `shiftLW` 125
        age <- reconciled (word128ToInt128 (2 * received)) (makeAge (0, 0, received) (0, 0, 1024)) (recoveredHeight + 2000)
        counts age @?= [0, 0, 2 * received]
        age.average_ages V.! kNativeTokenAgeGroupReceived @?= 1538
    , testCase "drains the received group before the others" $ do
        age <- reconciled 6 (makeAge (4, 3, 5) (10, 20, 30)) recoveredHeight
        counts age @?= [4, 2, 0]
        V.toList age.average_ages @?= [10, 20, 30]
    , testCase "drains all groups in turn" $ do
        age <- reconciled 1 (makeAge (4, 3, 2) (10, 20, 30)) recoveredHeight
        counts age @?= [1, 0, 0]
        V.toList age.average_ages @?= [10, 20, 30]
    , testCase "leaves a row that already matches alone" $ do
        let before = makeAge (4, 3, 2) (10, 20, 30)
        age <- reconciled 9 before recoveredHeight
        age @?= before
    , testCase "fails when a balance row lacks an age row" $
        refusal (Just 10) Nothing recoveredHeight >>= (@?= Left ENotFound)
    , testCase "fails when an age row lacks a balance" $
        refusal Nothing (Just (makeAge (4, 3, 2) (10, 20, 30))) recoveredHeight >>= (@?= Left ENotFound)
    , testCase "rejects an age row in a fresh database" $
        withDao $ \dao -> do
          ok (writeAddressAverageNativeTokenAge dao (makeAge (4, 3, 2) (10, 20, 30)))
          -- Age rows are outside the state hash, so the database still looks
          -- empty.
          computeFullDbHash dao >>= (@?= emptyDbHash)
          reconcileStartupNativeTokenAges dao (-1) >>= (@?= Left ENotFound)
    , testCase "accepts an empty fresh database" $
        withDao $ \dao -> reconcileStartupNativeTokenAges dao (-1) >>= (@?= Right ())
    , testCase "fails when a balance is negative" $
        refusal (Just (-1)) (Just (makeAge (0, 0, 0) (10, 20, 30))) recoveredHeight >>= (@?= Left EInternal)
    , -- max + 10 + 1 wraps to exactly 10, the persisted balance.  An unchecked
      -- sum would report this row as already reconciled and leave it in
      -- place.
      testCase "fails when the group counts overflow" $
        refusal (Just 10) (Just (makeAge (word128Max, 10, 1) (10, 20, 30))) recoveredHeight >>= (@?= Left EInternal)
    , -- The counts sum to the balance, so a reconciliation that ignored the
      -- ages would leave the negative average in place.
      testCase "fails when an average age is negative" $
        refusal (Just 10) (Just (makeAge (5, 3, 2) (-1, 20, 30))) recoveredHeight >>= (@?= Left EInternal)
    , testCase "reconciles every address" $
        withDao $ \dao -> do
          let addresses = map makeAddressFromInt [1 .. 200]
          mapM_
            ( \a -> do
                ok (writeAddressBalance dao a 7)
                ok (writeAddressAverageNativeTokenAge dao (set @"address" (addressBytes a) (makeAge (0, 0, 0) (0, 0, 0))))
            )
            addresses
          ok (reconcileStartupNativeTokenAges dao recoveredHeight)
          ages <- mapM (ok . readAddressAverageNativeTokenAge dao) addresses
          assertBool "all credited" (all (\a -> counts a == [0, 0, 7]) ages)
    , testCase "ignores rows that only share a prefix byte" $
        withDao $ \dao -> do
          -- A replay cache data row is keyed by an address and a height; its
          -- key is longer than a balance key, whatever its first byte.
          ok (storePut (daoStore dao) (makeAddressKey account PrefixBalance <> "trailing") 0 "x")
          reconcileStartupNativeTokenAges dao recoveredHeight >>= (@?= Right ())
    ]
  where
    shiftLW :: Word128 -> Int -> Word128
    shiftLW v n = fromInteger (toInteger v `shiftL` n)
