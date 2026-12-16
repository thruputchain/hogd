-- | Tests of @hog_db_test.cc@ on auth data in blocks, on items that change
-- type within one transaction, and on a transaction's cached lock handles
-- across savepoints.
module Test.HogDb.AuthAndTypeChange (tests) where

import Control.Monad
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.ChangeSet (emptyDbHash)
import Hogdb.Dao qualified as Dao
import Hogdb.InvokeTx qualified as InvokeTx
import Hogdb.Status
import Hogdb.Types
import Test.HogDb.Support2
import Test.Tasty
import Test.Tasty.HUnit

tests :: TestTree
tests =
  testGroup
    "HogDbTest auth data and type changes"
    [ testCase "AuthDataCreateThenDeleteMatchesEmptyDb" authDataCreateThenDeleteMatchesEmptyDb
    , testCase "AuthDataCreateThenModifyHashCorrectness" authDataCreateThenModifyHashCorrectness
    , testCase "TypeChangeByteToNNIntSameInvokeTX" typeChangeByteToNNIntSameInvokeTx
    , testCase "TypeChangeBytesToRCQSameInvokeTX" typeChangeBytesToRcqSameInvokeTx
    , testCase "TwoInvokeTXsSameNNInt128Key" twoInvokeTxsSameNNInt128Key
    , testCase "CachedItemLocksSurviveSavepointsAndReuse" cachedItemLocksSurviveSavepointsAndReuse
    , testCase "AuthDataNarrowReturnsStaleBlockOnBaseMismatch" authDataNarrowReturnsStaleBlockOnBaseMismatch
    ]

-- Creating and then deleting auth data leaves no residual state.
authDataCreateThenDeleteMatchesEmptyDb :: Assertion
authDataCreateThenDeleteMatchesEmptyDb = withDb $ \dao -> withDb $ \dao2 -> do
  let addr = addressOf (kAddress + 23)
  ok (Dao.writeAddressBalance dao addr 10000000)
  ok (Dao.writeAddressBalance dao2 addr 10000000)

  do
    block <- newBlock dao 1
    tx <- InvokeTx.newInvokeTx block
    ok (InvokeTx.requestAuthData tx addr (requiredWeightArgs 0) noFlags)
    syncOk tx
    ok (InvokeTx.commit tx)
    _ <- ok (BlockTx.close block emptyDbHash)
    ok (BlockTx.commit block)

  do
    block <- newBlock dao 2
    tx <- InvokeTx.newInvokeTx block
    ok (InvokeTx.requestDeletion tx (makeAddressAuthDataItemKey addr) noFlags)
    syncOk tx
    ok (InvokeTx.commit tx)
    _ <- ok (BlockTx.close block emptyDbHash)
    ok (BlockTx.commit block)

  createdThenDeleted <- Dao.computeFullDbHash dao
  empty <- Dao.computeFullDbHash dao2
  assertBool "Auth data create-then-delete should leave no residual state" (createdThenDeleted == empty)

-- The incremental hash matches a rehash after a create and after a modify.
authDataCreateThenModifyHashCorrectness :: Assertion
authDataCreateThenModifyHashCorrectness = withDb $ \dao -> do
  let addr = addressOf (kAddress + 24)
  ok (Dao.writeAddressBalance dao addr 10000000)
  commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
    ok (InvokeTx.requestAuthData tx addr (requiredWeightArgs 0) noFlags)
  commitBlockExpectDbHashMatchesFull dao 2 $ \tx ->
    ok (InvokeTx.requestAuthData tx addr (signerArgs 0 0x42) noFlags)

-- Delete a bytestring and create a nonnegative integer at the same key in
-- one transaction.
typeChangeByteToNNIntSameInvokeTx :: Assertion
typeChangeByteToNNIntSameInvokeTx = withDb $ \dao -> do
  let addr = addressOf (kAddress + 30)
      dataKey = makeKey (kAddress + 30) 1
  setupContractAddress dao addr
  commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
    ok (InvokeTx.requestBytes tx dataKey "some bytestring data" noFlags)
  commitBlockExpectDbHashMatchesFull dao 2 $ \tx -> do
    ok (InvokeTx.requestDeletion tx dataKey noFlags)
    ok (InvokeTx.requestNNInt128SetAdd tx dataKey 0 42 noFlags)

-- Delete a bytestring and create a queue at the same key in one
-- transaction.
typeChangeBytesToRcqSameInvokeTx :: Assertion
typeChangeBytesToRcqSameInvokeTx = withDb $ \dao -> do
  let addr = addressOf (kAddress + 32)
      dataKey = makeKey (kAddress + 32) 1
  setupContractAddress dao addr
  commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
    ok (InvokeTx.requestBytes tx dataKey "bytestring to replace with RCQ" noFlags)
  commitBlockExpectDbHashMatchesFull dao 2 $ \tx -> do
    ok (InvokeTx.requestDeletion tx dataKey noFlags)
    ok (InvokeTx.requestRetrocausalQueue tx dataKey (insertDelta [0x01]) noFlags)

-- Two transactions of one block each add to the same integer.
twoInvokeTxsSameNNInt128Key :: Assertion
twoInvokeTxsSameNNInt128Key = withDb $ \dao -> do
  let addr = addressOf (kAddress + 33)
      dataKey = makeKey (kAddress + 33) 1
  setupContractAddress dao addr

  baseHash <- Dao.computeFullDbHash dao
  block <- newBlock dao 1
  do
    tx <- InvokeTx.newInvokeTx block
    ok (InvokeTx.requestNNInt128SetAdd tx dataKey 0 100 noFlags)
    syncOk tx
    ok (InvokeTx.commit tx)
  do
    tx <- InvokeTx.newInvokeTx block
    ok (InvokeTx.requestNNInt128Add tx dataKey 200 noFlags)
    syncOk tx
    ok (InvokeTx.commit tx)

  incremental <- ok (BlockTx.close block baseHash)
  ok (BlockTx.commit block)
  full <- Dao.computeFullDbHash dao
  assertBool "Two InvokeTXs modifying same NNInt128 should produce matching hash" (incremental == full)

cachedItemLocksSurviveSavepointsAndReuse :: Assertion
cachedItemLocksSurviveSavepointsAndReuse = withDb $ \dao -> do
  let addr = addressOf kAddress
      key = makeItemKeyFromInt addr 0
      depths = [1 .. 8]
      missingIn readItem =
        forM_ depths $ \depth -> expectCode ENotFound (readItem (makeItemKeyFromInt addr depth))
  setupContractAddress dao addr
  baseHash <- Dao.computeFullDbHash dao

  block <- newBlock dao 1
  tx <- InvokeTx.newInvokeTx block
  ok (InvokeTx.requestNNInt128SetAdd tx key 0 10 noFlags)
  syncOk tx

  -- Grow the version stacks of the item and of the balance; each child
  -- frame also introduces a new item lock.
  forM_ depths $ \depth -> do
    _ <- InvokeTx.createSavepoint tx
    ok (InvokeTx.requestNNInt128SetAdd tx key 0 (10 + fromIntegral depth) noFlags)
    ok (InvokeTx.requestNNInt128SetAdd tx (makeItemKeyFromInt addr depth) 0 (fromIntegral depth) noFlags)
    syncOk tx

  -- Restore the root item's reservation and release every child item.
  InvokeTx.rollbackToSavepoint tx 0
  ok (InvokeTx.readNNInt128 tx key) >>= (@?= 10)
  InvokeTx.changeEntryCountForTesting tx >>= (@?= 2) -- item and balance
  missingIn (InvokeTx.readNNInt128 tx)

  -- Modify at the same depth, then abort through the retained handles.
  ok (InvokeTx.requestNNInt128SetAdd tx key 0 20 noFlags)
  syncOk tx
  InvokeTx.abort tx
  InvokeTx.changeEntryCountForTesting tx >>= (@?= 0)

  -- Reacquire the same locks after the abort reset them, and commit.
  ok (InvokeTx.requestNNInt128SetAdd tx key 0 30 noFlags)
  syncOk tx
  ok (InvokeTx.commit tx)

  h <- ok (BlockTx.close block baseHash)
  ok (BlockTx.commit block)
  full <- Dao.computeFullDbHash dao
  h @?= full
  ok (Dao.readNNInt128 dao key) >>= (@?= 30)
  missingIn (Dao.readNNInt128 dao)

-- A sibling block commits a different auth row for the address; narrowing
-- this block's second auth change against the new base is a stale block.
authDataNarrowReturnsStaleBlockOnBaseMismatch :: Assertion
authDataNarrowReturnsStaleBlockOnBaseMismatch = withDb $ \dao -> do
  let addr = addressOf (kAddress + 300)
  ok (Dao.writeAddressBalance dao addr 10000000)

  blockA <- newBlock dao 1
  txA <- InvokeTx.newInvokeTx blockA
  ok (InvokeTx.requestAuthData txA addr (requiredWeightArgs 0) noFlags)
  syncOk txA

  do
    blockB <- newBlock dao 1
    txB <- InvokeTx.newInvokeTx blockB
    ok (InvokeTx.requestAuthData txB addr (signerArgs 0 0xBB) noFlags)
    syncOk txB
    ok (InvokeTx.commit txB)
    _ <- ok (BlockTx.close blockB emptyDbHash)
    ok (BlockTx.commit blockB)

  expectCode EStaleBlock (InvokeTx.requestAuthData txA addr (requiredWeightArgs 1) noFlags)

  InvokeTx.abort txA
