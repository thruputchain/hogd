-- | The balance cases of @hog_db_test.cc@: transfers, the storage cost a
-- balance pays, refunds of that cost, and the native-token age row that
-- accompanies a balance.
module Test.HogDb.Balance1 (tests) where

import Control.Concurrent
import Control.Exception (SomeException, try)
import Control.Monad
import Data.ByteString qualified as BS
import Data.IORef
import Data.Vector qualified as V
import Hogd.Base.Int128
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.ChangeSet (emptyDbHash)
import Hogdb.Dao
import Hogdb.InvokeTx (BalanceConflict (..), SyncFailure (..))
import Hogdb.InvokeTx qualified as InvokeTx
import Hogdb.ItemLock.Context (mkLockContext)
import Hogdb.ItemLock.NewDeployment qualified as NewDeployment
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Status
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Hogdb.XdrUtil
import Test.HogDb.Support1
import Test.Tasty
import Test.Tasty.HUnit

-- A native contract with the given id.
nativeContract :: Int32 -> Contract
nativeContract = Contract'kNative . HogexecPrecompiledNativeContracts

tests :: TestTree
tests =
  testGroup
    "Balances"
    [ testCase "NativeTokenAgeWrittenOnDeployment" $
        withDb $ \dao -> do
          let addr = addressOf kAddress
              addr2 = addressOf (kAddress + 1)
              addr3 = addressOf (kAddress + 2)
              deployed = deployedHash (sha256 (encode (nativeContract 1))) 10
          ok (writeAddressMetadata dao addr deployed)
          ok (writeAddressBalance dao addr 1000000)

          block <- newBlock dao 1
          tx <- InvokeTx.newInvokeTx block
          ok (InvokeTx.requestDeployContract tx addr2 deployed noFlags)
          requestBalance tx addr (-100000)
          requestBalance tx addr2 100000

          ok (InvokeTx.requestDeployContract tx addr3 deployed noFlags)
          let cost = Cost.deploymentCost costModel deployed + Cost.balanceCost costModel
          assertBool "the transfer above covers the cost" (cost < 100000)
          requestBalance tx addr3 (negate cost)
          requestBalance tx addr3 cost

          sync tx
          ok (InvokeTx.commit tx)
          _ <- ok (BlockTx.close block emptyDbHash)
          ok (BlockTx.commit block)

          ok (readAddressBalance dao addr3) >>= (@?= 0)
          -- Creating the contract's balance creates the address's
          -- native-token age row.
          _ <- ok (readAddressAverageNativeTokenAge dao addr2)
          void (ok (readAddressAverageNativeTokenAge dao addr3))
    , testCase "BalanceTransferReducesByCost" $
        withDb $ \dao -> do
          let sender = addressOf kAddress
              recipient = addressOf (kAddress + 1)
              initialBalance = 100000
              transferAmount = 50000
          ok (writeAddressBalance dao sender initialBalance)

          block <- newBlock dao 1
          tx <- InvokeTx.newInvokeTx block
          requestBalance tx sender (negate transferAmount)
          requestBalance tx recipient transferAmount
          sync tx
          ok (InvokeTx.commit tx)
          _ <- ok (BlockTx.close block emptyDbHash)
          ok (BlockTx.commit block)

          -- The sender's own balance row already existed, so the sender pays
          -- only what it sent.
          ok (readAddressBalance dao sender) >>= (@?= initialBalance - transferAmount)
          ok (readAddressBalance dao recipient) >>= (@?= transferAmount - Cost.balanceCost costModel)
    , -- A redundant refund must not abort when the balance is near the
      -- maximum and the room left to add is smaller than one refund.
      testCase "DuplicateBytestringRefundNearMaxBalanceCommits" $
        withDb $ \dao -> do
          let value = BS.singleton 0x42
              addr = addressOf (kAddress + 77382)
              key = makeItemKeyFromInt addr 1
              itemCost = Cost.bytestringCost costModel (BS.length value)
              -- Less room to add (itemCost - 1) than one redundant refund.
              initialBalance = int128Max - (itemCost - 1)
          ok (writeAddressBalance dao addr initialBalance)

          block <- newBlock dao 1
          first <- InvokeTx.newInvokeTx block
          ok (InvokeTx.requestBytes first key value noFlags)
          sync first

          duplicate <- InvokeTx.newInvokeTx block
          ok (InvokeTx.requestBytes duplicate key value noFlags)
          sync duplicate

          ok (InvokeTx.commit first)
          -- The second commit's refund is redundant; the net charge is one
          -- stored bytestring.
          ok (InvokeTx.commit duplicate)

          _ <- ok (BlockTx.close block emptyDbHash)
          ok (BlockTx.commit block)

          ok (readAddressBalance dao addr) >>= (@?= initialBalance - itemCost)
          ok (readBytes dao key) >>= (@?= value)
    , -- A redundant refund must leave the room to add for later
      -- transactions.
      testCase "DuplicateBytestringRefundLeavesAddCapacityForLaterTransfer" $
        withDb $ \dao -> do
          let value = BS.singleton 0x42
              addr = addressOf (kAddress + 77383)
              funder = addressOf (kAddress + 77384)
              key = makeItemKeyFromInt addr 1
              itemCost = Cost.bytestringCost costModel (BS.length value)
              -- The address's room to add equals the transfer exactly, so
              -- one bytestring cost taken by the refund would break it.
              transfer = 8 * itemCost
              initialBalance = int128Max - transfer
          ok (writeAddressBalance dao addr initialBalance)
          ok (writeAddressBalance dao funder transfer)

          block <- newBlock dao 1
          -- Two writers of the same value to an absent row: each reserves
          -- the full cost, the first pays it, the second is refunded.
          first <- InvokeTx.newInvokeTx block
          ok (InvokeTx.requestBytes first key value noFlags)
          sync first

          duplicate <- InvokeTx.newInvokeTx block
          ok (InvokeTx.requestBytes duplicate key value noFlags)
          sync duplicate

          ok (InvokeTx.commit first)
          ok (InvokeTx.commit duplicate)

          -- A later transaction credits the address with all its remaining
          -- room, on the balance lock the refund above finalized.
          transferTx <- InvokeTx.newInvokeTx block
          requestBalance transferTx funder (negate transfer)
          requestBalance transferTx addr transfer
          sync transferTx
          ok (InvokeTx.commit transferTx)

          _ <- ok (BlockTx.close block emptyDbHash)
          ok (BlockTx.commit block)

          -- Charged for one stored row, and credited the whole transfer.
          ok (readAddressBalance dao addr) >>= (@?= initialBalance - itemCost + transfer)
          ok (readAddressBalance dao funder) >>= (@?= 0)
          ok (readBytes dao key) >>= (@?= value)
    , -- A storage refund is not a reservation, also when it is the first
      -- change to commit on the owner's balance lock.  Such a lock can
      -- already carry what other transactions reserved, and a push that is
      -- granted its credit and refused its debit holds the credit until the
      -- push is rolled back.
      --
      -- The owner holds all of the maximum supply except the price of the
      -- item it stores and what the payer holds.  Two transactions each send
      -- the owner everything the payer has.  The first is granted both legs.
      -- The second is granted the credit and refused the debit, and here it
      -- has not rolled back yet.  Their credits leave no room on the owner's
      -- balance lock for the price of the item, which a third transaction
      -- deletes and commits.
      testCase "StorageRefundIgnoresCreditsReservedOnAnUncommittedBalanceLock" $
        withDb $ \dao -> do
          let value = BS.replicate 40 0
              supply = int128Max
              owner = addressOf (kAddress + 3014001)
              payer = addressOf (kAddress + 3014002)
              key = makeItemKeyFromInt owner 1
              itemCost = Cost.bytestringCost costModel (BS.length value)
              -- No more than the item's price, so both credits fit.
              payerBalance = itemCost
              ownerBalance = supply - itemCost - payerBalance

          -- Block 1: the owner stores the item and pays for it.
          ok (writeAddressBalance dao owner itemCost)
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx -> ok (InvokeTx.requestBytes tx key value noFlags)
          ok (writeAddressBalance dao owner ownerBalance)
          ok (writeAddressBalance dao payer payerBalance)
          parentHash <- computeFullDbHash dao

          block <- newBlock dao 2
          let sendAllToOwner tx = do
                requestBalance tx payer (negate payerBalance)
                requestBalance tx owner payerBalance

          granted <- InvokeTx.newInvokeTx block
          sendAllToOwner granted
          sync granted

          -- As the executor's push handler does it: every balance is
          -- requested, and the refused push is rolled back before the
          -- handler returns.
          refused <- InvokeTx.newInvokeTx block
          depth <- InvokeTx.createSavepoint refused
          sendAllToOwner refused
          failure <- syncFails refused
          syncConflicts failure @?= [BalanceConflict (addressBytes payer) DbConflictCode'InsufficientFunds]

          -- Between that refusal and the rollback, another transaction
          -- commits the deletion of the owner's item.  It reserved nothing
          -- for the key, so it holds no lock on the owner's balance, and no
          -- transaction has committed on that lock.
          deleting <- InvokeTx.newInvokeTx block
          ok (InvokeTx.requestDeletion deleting key noFlags)
          sync deleting
          ok (InvokeTx.commit deleting)

          InvokeTx.rollbackToSavepoint refused (depth - 1)
          InvokeTx.abort refused
          ok (InvokeTx.commit granted)

          closed <- ok (BlockTx.close block parentHash)
          ok (BlockTx.commit block)
          computeFullDbHash dao >>= (@?= closed)

          -- The owner has the transfer and the price of the item it no
          -- longer stores.
          ok (readAddressBalance dao owner) >>= (@?= supply)
          ok (readAddressBalance dao payer) >>= (@?= 0)
          fails ENotFound (readBytes dao key)
    , -- Refunds to the owner race transfers to it for the first commit on
      -- the owner's balance lock.  A transfer that reserved on the lock
      -- before that commit goes on to commit, or gives its reservation back.
      -- Whatever the order, the owner ends each block with the refunds and
      -- the transfers that committed.
      testCase "StorageRefundsRacingTransfersOnOneBalanceAddUp" $
        withDb $ \dao -> do
          let value = BS.singleton 0x5a
              blocks = 40 :: Int
              refunders = 2 :: Int
              senders = 2 :: Int
              transfersPerSender = 6 :: Int
              -- A sender commits every other transfer and gives the
              -- reservations of the rest back.  The senders differ in which
              -- they start with, so that of the first reservations on the
              -- owner's lock one commits and one is given back.
              committedPerSender = transfersPerSender `div` 2
              amount = 3 :: Int128
              payerStart = 1000000 :: Int128
              owner = addressOf (kAddress + 3014010)
              itemCost = Cost.bytestringCost costModel (BS.length value)
              itemKey block refunder = makeItemKeyFromInt owner (fromIntegral (1 + block * refunders + refunder))
              payer sender = addressOf (kAddress + 3014020 + fromIntegral sender)

          -- Block 1: the owner stores one item for every refund.
          ok (writeAddressBalance dao owner (fromIntegral (2 * blocks * refunders) * itemCost))
          forM_ [0 .. senders - 1] $ \sender -> ok (writeAddressBalance dao (payer sender) payerStart)
          commitBlockExpectDbHashMatchesFull dao 1 $ \tx ->
            forM_ [0 .. blocks - 1] $ \block ->
              forM_ [0 .. refunders - 1] $ \refunder ->
                ok (InvokeTx.requestBytes tx (itemKey block refunder) value noFlags)
          start <- ok (readAddressBalance dao owner)
          expected <- newIORef start

          forM_ [0 .. blocks - 1] $ \b -> do
            parentHash <- computeFullDbHash dao
            block <- newBlock dao (fromIntegral b + 2)
            go <- newEmptyMVar
            failures <- newIORef (0 :: Int)
            committedTransfers <- newIORef (0 :: Int)
            let bump ref = atomicModifyIORef' ref (\n -> (n + 1, ()))
                isOk = either (const False) (const True)
                synced tx = either (const False) (const True) <$> InvokeTx.syncBalanceLocks tx False
                refunderThread refunder = do
                  readMVar go
                  tx <- InvokeTx.newInvokeTx block
                  deleted <- isOk <$> InvokeTx.requestDeletion tx (itemKey b refunder) noFlags
                  done <-
                    if not deleted
                      then pure False
                      else do
                        s <- synced tx
                        if s then isOk <$> InvokeTx.commit tx else pure False
                  unless done (bump failures)
                senderThread sender = do
                  let payerKey = makeAddressBalanceItemKey (payer sender)
                      ownerKey = makeAddressBalanceItemKey owner
                  readMVar go
                  forM_ [0 .. transfersPerSender - 1] $ \i -> do
                    tx <- InvokeTx.newInvokeTx block
                    debit <- isOk <$> InvokeTx.requestNNInt128Add tx payerKey (negate amount) noFlags
                    credit <- if debit then isOk <$> InvokeTx.requestNNInt128Add tx ownerKey amount noFlags else pure False
                    reserved <- if credit then synced tx else pure False
                    if
                      | not reserved -> bump failures >> InvokeTx.abort tx
                      | (i + sender) `mod` 2 == 0 -> InvokeTx.abort tx
                      | otherwise ->
                          InvokeTx.commit tx >>= \case
                            Right () -> bump committedTransfers
                            Left _ -> bump failures
            dones <- forM (map refunderThread [0 .. refunders - 1] ++ map senderThread [0 .. senders - 1]) $ \act -> do
              done <- newEmptyMVar
              _ <- forkIO (try act >>= putMVar done)
              pure done
            putMVar go ()
            forM_ dones $ \done ->
              takeMVar done >>= \case
                Left (e :: SomeException) -> assertFailure ("block " ++ show b ++ ": " ++ show e)
                Right () -> pure ()
            readIORef failures >>= \n -> assertEqual ("failures in block " ++ show b) 0 n
            committed <- readIORef committedTransfers
            committed @?= senders * committedPerSender

            closed <- ok (BlockTx.close block parentHash)
            ok (BlockTx.commit block)
            computeFullDbHash dao >>= \full -> assertBool ("state hash of block " ++ show b) (full == closed)

            modifyIORef' expected (+ (fromIntegral refunders * itemCost + fromIntegral committed * amount))
            want <- readIORef expected
            ok (readAddressBalance dao owner) >>= \have -> assertEqual ("owner balance after block " ++ show b) want have

          forM_ [0 .. senders - 1] $ \sender -> do
            let sent = fromIntegral (blocks * committedPerSender) * amount
            ok (readAddressBalance dao (payer sender)) >>= (@?= payerStart - sent)
    , testCase "NewBalanceNativeTokenAgeIsAllZeroes" $
        withDb $ \dao -> do
          let sender = addressOf kAddress
              recipient = addressOf (kAddress + 1)
              transferAmount = 50000
          ok (writeAddressBalance dao sender 100000)

          block <- newBlock dao 42
          tx <- InvokeTx.newInvokeTx block
          requestBalance tx sender (negate transferAmount)
          requestBalance tx recipient transferAmount
          sync tx
          ok (InvokeTx.commit tx)
          _ <- ok (BlockTx.close block emptyDbHash)
          ok (BlockTx.commit block)

          age <- ok (readAddressAverageNativeTokenAge dao recipient)
          map word128FromXdr (V.toList age.num_native_tokens) @?= [0, 0, 0]
          V.toList age.average_ages @?= [0, 0, 0]
    , -- The native-token age row belongs to the balance lock, which creates
      -- it with the address's first balance.  A deployment lock that wrote
      -- it too would stage a second put to the same key.
      testCase "NewDeploymentLockStagesNoNativeTokenAge" $
        withDb $ \dao -> do
          let addr = addressOf kAddress
              ctx = mkLockContext dao 1 (makeAddressMetadataItemKey addr) costModel Params.defaultParams
              lock = NewDeployment.newNewDeploymentLock (deployedHash (sha256 (encode (nativeContract 0))) 10)
          stageAndApply dao (NewDeployment.stageCommittedChanges lock ctx)
          _ <- ok (readAddressMetadata dao addr)
          fails ENotFound (readAddressAverageNativeTokenAge dao addr)
    , testCase "TwoTransfersToSameAddressCostOnce" $
        withDb $ \dao -> do
          let sender = addressOf kAddress
              recipient = addressOf (kAddress + 1)
              initialBalance = 200000
              firstTransfer = 50000
              secondTransfer = 30000
          ok (writeAddressBalance dao sender initialBalance)

          block <- newBlock dao 1
          -- The first transfer creates the recipient's balance and pays for
          -- it; the second finds it there.
          forM_ [firstTransfer, secondTransfer] $ \amount -> do
            tx <- InvokeTx.newInvokeTx block
            requestBalance tx sender (negate amount)
            requestBalance tx recipient amount
            sync tx
            ok (InvokeTx.commit tx)

          _ <- ok (BlockTx.close block emptyDbHash)
          ok (BlockTx.commit block)

          ok (readAddressBalance dao sender) >>= (@?= initialBalance - firstTransfer - secondTransfer)
          ok (readAddressBalance dao recipient) >>= (@?= firstTransfer + secondTransfer - Cost.balanceCost costModel)
    ]
