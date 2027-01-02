-- | Balance synchronisation tests of @hog_db_test.cc@: reporting every
-- balance conflict, and the guard on funding a fresh address, which is
-- judged per lock attempt and not against what peers have committed.
module Test.HogDb.BalanceSync (tests) where

import Control.Monad
import Data.Set qualified as Set
import Hogd.Base.Int128
import Hogd.Protocol
import Hogdb.BlockTx (BlockTx)
import Hogdb.InvokeTx (BalanceConflict (..), InvokeTx, SyncFailure (..))
import Hogdb.InvokeTx qualified as InvokeTx
import Hogdb.Status
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Test.HogDb.Support2
import Test.Tasty
import Test.Tasty.HUnit

tests :: TestTree
tests =
  testGroup
    "HogDbTest balance locks"
    [ testCase "SyncBalanceLocksReportsAllBalanceConflicts" syncBalanceLocksReportsAllBalanceConflicts
    , testCase "FreshBalanceGuardRejectsUnderfundedTxRegardlessOfPeerState" guardRejectsUnderfundedTx
    , testCase "FreshBalanceGuardAbortDoesNotInvalidatePeerLock" guardAbortDoesNotInvalidatePeerLock
    , testCase "FreshBalanceGuardDeterministicAcrossCommitOrder" guardDeterministicAcrossCommitOrder
    ]

-- Neither address has a balance, so the storage cost of consuming a
-- uniquifier drives each balance delta negative; the collector keeps going
-- after the first failure and reports both.
syncBalanceLocksReportsAllBalanceConflicts :: Assertion
syncBalanceLocksReportsAllBalanceConflicts = withDb $ \dao -> do
  let addrA = addressOf (kAddress + 60)
      addrB = addressOf (kAddress + 61)
  block <- newBlock dao 5
  tx <- InvokeTx.newInvokeTx block
  _ <- InvokeTx.createSavepoint tx

  ok (InvokeTx.requestConsumeUniquifier tx addrA (uniquifier 7 100) noFlags)
  ok (InvokeTx.requestConsumeUniquifier tx addrB (uniquifier 7 200) noFlags)

  InvokeTx.syncBalanceLocks tx True >>= \case
    Right () -> assertFailure "sync_balance_locks succeeded"
    Left failure -> do
      syncError failure @?= EConflict
      let conflicts = syncConflicts failure
      length conflicts @?= 2
      forM_ conflicts $ \c -> conflictCode c @?= DbConflictCode'InsufficientFunds
      Set.fromList (map conflictAddress conflicts) @?= Set.fromList [addressBytes addrA, addressBytes addrB]

  InvokeTx.rollbackToSavepoint tx 0

balanceCost :: Int128
balanceCost = Cost.balanceCost costModelWithBalanceCost

fund :: HasCallStack => InvokeTx -> Address -> Int128 -> IO ()
fund tx addr amount = ok (InvokeTx.requestNNInt128Add tx (makeAddressBalanceItemKey addr) amount noFlags)

-- A transaction that funds the fresh address with one token, below the cost
-- of its balance row: it must fail to sync.  A savepoint lets it roll back
-- and stay consistent.
underfundedFails :: HasCallStack => String -> BlockTx -> Address -> IO ()
underfundedFails message block addr = do
  tx <- InvokeTx.newInvokeTx block
  underfundedFailsIn message tx addr

underfundedFailsIn :: HasCallStack => String -> InvokeTx -> Address -> IO ()
underfundedFailsIn message tx addr = do
  depth <- InvokeTx.getSavepointHead tx
  _ <- InvokeTx.createSavepoint tx
  fund tx addr 1
  InvokeTx.syncBalanceLocks tx False >>= \case
    Left _ -> pure ()
    Right () -> assertFailure message
  InvokeTx.rollbackToSavepoint tx depth

guardRejectsUnderfundedTx :: Assertion
guardRejectsUnderfundedTx = withDb $ \dao -> do
  let addr = addressOf (kAddress + 200)
  block <- newBlockWith dao costModelWithBalanceCost 1 proposal

  -- Enough to cover the balance row.
  do
    tx <- InvokeTx.newInvokeTx block
    fund tx addr balanceCost
    syncOk tx
    ok (InvokeTx.commit tx)

  underfundedFails "an underfunded transaction synced after a peer funded the address" block addr

guardAbortDoesNotInvalidatePeerLock :: Assertion
guardAbortDoesNotInvalidatePeerLock = withDb $ \dao -> do
  let addr = addressOf (kAddress + 201)
  block <- newBlockWith dao costModelWithBalanceCost 1 proposal

  tx1 <- InvokeTx.newInvokeTx block
  fund tx1 addr balanceCost
  syncOk tx1

  -- Underfunded: fails even though the first transaction holds a lock.
  underfundedFails "an underfunded transaction synced beside a pending lock" block addr

  -- Had a cumulative guard let it through, this abort would leave the row
  -- without the funds for its own cost.
  InvokeTx.abort tx1

-- The same scenario under both commit orders: the underfunded transaction
-- fails in each.
guardDeterministicAcrossCommitOrder :: Assertion
guardDeterministicAcrossCommitOrder = withDb $ \dao -> do
  let addr = addressOf (kAddress + 202)
  forM_ [0, 1 :: Int] $ \ordering -> do
    block <- newBlockWith dao costModelWithBalanceCost (fromIntegral ordering + 1) proposal

    tx1 <- InvokeTx.newInvokeTx block
    fund tx1 addr balanceCost
    syncOk tx1

    tx2 <- InvokeTx.newInvokeTx block

    if ordering == 0
      then do
        ok (InvokeTx.commit tx1)
        underfundedFailsIn "underfunded T2 must fail even after T1 committed" tx2 addr
      else do
        underfundedFailsIn "underfunded T2 must fail even before T1 committed" tx2 addr
        ok (InvokeTx.commit tx1)
