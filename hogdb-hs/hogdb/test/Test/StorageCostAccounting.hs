-- | Storage-cost accounting of whole blocks, driven through 'InvokeTx' and
-- 'BlockTx' the way the RPC layer drives them.  Ported from
-- @storage_cost_accounting_test.cc@.
--
-- Every transaction reaches the database as two steps: its requests, which
-- take its locks and reserve its storage cost, and its commit.  The nodes
-- that execute one block do not take those steps in one order: a validator
-- replaying a proposal can commit a transaction before another transaction
-- that the proposer committed ahead of it.  Whatever the order, the block has
-- to leave every node with the same state, and it must neither create nor
-- destroy native tokens: what the block adds to the price locked in an
-- owner's stored items comes out of that owner's balance, and what it removes
-- goes back in.
--
-- Each test below describes one block: the item its owner holds at block
-- start and the transactions that touch that item.  The block is replayed on
-- a fresh database once per interleaving of the transactions' lock and commit
-- steps, and every replay must
--
--   * leave the owner with the balance and the locked storage price that the
--     test derives by hand,
--   * produce the same state hash as every other replay, and
--   * satisfy the DAO's own native-token conservation invariant.
--
-- Issue #4977 broke all three for a retrocausal queue that replaces a
-- bytestring or an nnint128 within the block: each commit of a queue delta
-- that neither inserts nor consumes refunded the replaced item's price again.
module Test.StorageCostAccounting (tests) where

import Control.Monad (forM, forM_, unless)
import Data.ByteString qualified as BS
import Data.IORef
import Data.List (delete, intercalate, nub)
import Data.Map.Strict qualified as M
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Base.Int128
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.Dao (Dao)
import Hogdb.Dao qualified as Dao
import Hogdb.Invariant (enableDebugInvariants, kSingleShardIdentity)
import Hogdb.InvokeTx (InvokeTx)
import Hogdb.InvokeTx qualified as Tx
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Test.AcctSupport
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao (withDao)

-- Prices under this model, written out so that every expectation below is a
-- literal that can be checked by hand:
--
--   bytestring of n bytes        12000 + 10 * n   (1: 12010, 3: 12030,
--                                                  40: 12400)
--   nnint128                     12000
--   queue of n > 0 entries       12000 + 8 * n    (12008, 12016, 12024)
--   empty queue                  0
--   replay cache of n nonces     12000 + 7 * n    (12007, 12014)
--   deployment of n code bytes   12000 + n        (15: 12015)
kCostModel :: StorageCostModel
kCostModel = Cost.testCostModel 12000 10 8 7 1234

-- The model of the HogDbTest fixture, under which issue #4977 reports its
-- balances: as above, except that queue entries are free.
kIssueCostModel :: StorageCostModel
kIssueCostModel = Cost.testCostModel 12000 10 0 7 0

kHeight :: BlockHeight
kHeight = 2

kBalanceAtStart :: Integer
kBalanceAtStart = 10000000

-- Every item in this file belongs to one address, so that its balance is the
-- only one a block can move.
owner :: Address
owner = makeAddressFromInt 0x4977

-- The contract data key the blocks in this file contend for.
itemKey :: ItemKey
itemKey = makeItemKeyFromInt owner 1

-- Writes the item the owner holds at block start.
type Seed = Dao -> IO (HogDbStatus ())

absentKey :: Seed
absentKey _ = pure (Right ())

bytestring :: Int -> Seed
bytestring len dao = Dao.writeBytes dao itemKey (BS.replicate len 0x42)

nnint :: Int128 -> Seed
nnint value dao = Dao.writeNNInt128 dao itemKey value

-- A queue whose entries all sit in stored block 1, none consumed.
queue :: [Word8] -> Seed
queue tags dao = do
  let stored = RetrocausalQueueBlock {entries = V.fromList (map BS.singleton tags), block_number = 1}
      metadata =
        RetrocausalQueueMetadata
          { consume_state =
              RetrocausalQueuePastBlockConsumeDelta
                { max_fully_consumed_block_number = 0
                , partial_consumed_number = 0
                }
          , max_live_block_num = 1
          , live_entries = fromIntegral (length tags)
          }
  Dao.writeRetrocausalQueueMetadata dao itemKey metadata >>= \case
    Left e -> pure (Left e)
    Right () -> Dao.writeRetrocausalQueueBlock dao itemKey stored

-- A replay cache whose only nonces expired at height 1: the first block above
-- that height to add a nonce also drops them.
replayCacheExpiredAtHeight1 :: [Word64] -> Seed
replayCacheExpiredAtHeight1 nonces dao = do
  let cached = ReplayCacheData {nonces = V.fromList nonces}
      metadata =
        ReplayCacheMetadata
          { size = fromIntegral (length nonces)
          , heights = V.singleton ReplayCacheHeightCount {height = 1, nonce_count = fromIntegral (length nonces)}
          }
  Dao.writeAddressReplayCacheMeta dao owner metadata >>= \case
    Left e -> pure (Left e)
    Right () -> Dao.writeAddressReplayCacheData dao owner 1 cached

-- The requests one transaction makes before it commits.
type Requests = InvokeTx -> IO (HogDbStatus ())

noQueueDelta :: RetrocausalQueueDelta
noQueueDelta =
  RetrocausalQueueDelta
    { consume = RetrocausalQueueConsume'kRcqNoConsume
    , insert = RetrocausalQueueInsertDelta {added_entries = V.empty}
    , observed_concurrent_entries = V.empty
    }

queueDelta :: RetrocausalQueueDelta -> Requests
queueDelta delta tx = Tx.requestRetrocausalQueue tx itemKey delta kNoFlags

entriesOf :: [Word8] -> V.Vector QueueEntry
entriesOf = V.fromList . map BS.singleton

-- Appends one single-byte entry per tag.
insert :: [Word8] -> Requests
insert tags = queueDelta (set @"insert" RetrocausalQueueInsertDelta {added_entries = entriesOf tags} noQueueDelta)

-- Only reads entries that other transactions of the block insert.  A
-- validator submits this shape for a transaction that read concurrent
-- entries of a queue and did not end up modifying the key: what it wrote
-- there was discarded with a failed child frame, or with its whole body when
-- it reverted, faulted or ran out of gas.  A proposer submits no
-- observations at all, so it never commits this shape.
observe :: [Word8] -> Requests
observe tags = queueDelta (set @"observed_concurrent_entries" (entriesOf tags) noQueueDelta)

-- Consumes entries that other transactions of the block insert, after
-- consuming the given number of stored blocks in full: none over a key that
-- holds no queue, and every stored block otherwise, since a consumer reaches
-- the current block's entries only once the stored ones are gone.
consume :: Word64 -> [Word8] -> Requests
consume storedBlocksDrained tags =
  queueDelta $
    set
      @"consume"
      ( RetrocausalQueueConsume'kRcqConsume
          RetrocausalQueueConsumeDelta
            { past_block_consume =
                RetrocausalQueuePastBlockConsumeDelta
                  { max_fully_consumed_block_number = storedBlocksDrained
                  , partial_consumed_number = 0
                  }
            , current_block_consumed = entriesOf tags
            }
      )
      noQueueDelta

-- A queue delta that inserts, consumes and observes nothing.
emptyQueueDelta :: Requests
emptyQueueDelta = queueDelta noQueueDelta

-- The requests of the first followed by those of the second, as one
-- transaction.
andThen :: Requests -> Requests -> Requests
andThen first second tx = first tx >>= either (pure . Left) (const (second tx))

writeBytes :: Int -> Requests
writeBytes len tx = Tx.requestBytes tx itemKey (BS.replicate len 0x17) kNoFlags

addToNNInt :: Int128 -> Requests
addToNNInt delta tx = Tx.requestNNInt128Add tx itemKey delta kNoFlags

erase :: Requests
erase tx = Tx.requestDeletion tx itemKey kNoFlags

consumeUniquifier :: Word64 -> Requests
consumeUniquifier nonce tx =
  Tx.requestConsumeUniquifier tx owner Uniquifier {block_expiry_height = kHeight + 3, nonce = nonce} kNoFlags

deploy15ByteContract :: Requests
deploy15ByteContract tx =
  Tx.requestDeployContract
    tx
    owner
    DeployedContractHash
      { -- The C++ hashes the literal with its terminator.
        hash = sha256 "deploy\0"
      , contract_size = 15
      , contract_type = ContractType'kRv32
      }
    kNoFlags

data Block = Block
  { atStart :: Seed
  , txs :: [Requests]
  , costModel :: StorageCostModel
  }

block :: Seed -> [Requests] -> Block
block seed requests = Block {atStart = seed, txs = requests, costModel = kCostModel}

-- One entry per step: a transaction takes its locks where its index first
-- appears and commits where it appears again.
type Schedule = [Int]

-- Every interleaving of the lock and commit steps of a number of
-- transactions, in lexicographic order.  The first is "lock 0, commit 0,
-- lock 1, commit 1, ...".
everySchedule :: Int -> [Schedule]
everySchedule txCount = permutations (concatMap (\tx -> [tx, tx]) [0 .. txCount - 1])
  where
    permutations [] = [[]]
    permutations steps = [x : rest | x <- nub steps, rest <- permutations (delete x steps)]

describeSchedule :: Schedule -> String
describeSchedule = intercalate ", " . go []
  where
    go _ [] = []
    go locked (tx : rest) = ((if tx `elem` locked then "commit " else "lock ") ++ show tx) : go (tx : locked) rest

data End = End
  { ownerBalance :: Integer
  , -- The price locked in everything the owner has in storage.
    ownerStorage :: Integer
  }
  deriving (Eq, Ord)

describeEnd :: End -> String
describeEnd end = "balance " ++ show (ownerBalance end) ++ ", storage " ++ show (ownerStorage end)

data Replayed = Replayed
  { end :: End
  , -- A digest of the state hash, short enough to print.
    stateHash :: String
  , hashMatchesFullRehash :: Bool
  , conservationInvariantHeld :: Bool
  }

-- The price charged for everything the owner can have in storage in this
-- file: the contract data item, a replay cache and a deployment.
priceOfOwnerStorage :: Dao -> StorageCostModel -> IO (HogDbStatus Int128)
priceOfOwnerStorage dao model = go 0 [itemKey, makeReplayCacheItemKey owner, makeAddressMetadataItemKey owner]
  where
    go total [] = pure (Right total)
    go total (key : rest) =
      Dao.getChargedStorageCostAndCacheData dao key model >>= \case
        Right (charged, _) -> go (total + charged) rest
        Left ENotFound -> go total rest
        Left e -> pure (Left e)

-- Replays a block on a fresh database, taking its transactions' steps in the
-- order the schedule gives.  Also returns the price of the owner's storage
-- at block start.
replay :: Submit -> Block -> Schedule -> IO (Replayed, Integer)
replay submit b schedule = withDao $ \dao -> do
  let model = costModel b
  expectOk "balance at start" (Dao.writeAddressBalance dao owner (fromInteger kBalanceAtStart))
  expectOk "seed" (atStart b dao)
  storageAtStart <- toInteger <$> expectOk "price at start" (priceOfOwnerStorage dao model)
  hashAtStart <- Dao.computeFullDbHash dao

  -- Enabled only now: the writes above would otherwise count as tokens
  -- created from nothing.
  enableDebugInvariants dao model kSingleShardIdentity

  blockTx <- openBlock dao model submit kHeight BlockExecutionMode'kBlockExecutionModeValidation
  started <- newIORef M.empty
  forM_ schedule $ \i ->
    (M.lookup i <$> readIORef started) >>= \case
      Nothing -> do
        tx <- Tx.newInvokeTx blockTx
        modifyIORef' started (M.insert i tx)
        expectOk ("requests of transaction " ++ show i) ((txs b !! i) tx)
        Tx.syncBalanceLocks tx False >>= \case
          Right () -> pure ()
          Left failure ->
            assertFailure ("balance locks of transaction " ++ show i ++ ": " ++ hogDbMessage (Tx.syncError failure))
      Just tx -> expectOk ("commit of transaction " ++ show i) (Tx.commit tx)

  closed <- expectOk "close" (BlockTx.close blockTx hashAtStart)
  expectOk "block commit" (BlockTx.commit blockTx)
  held <- Dao.checkInvariants dao
  rehashed <- Dao.computeFullDbHash dao
  balance <- expectOk "balance at end" (Dao.readAddressBalance dao owner)
  priced <- expectOk "price at end" (priceOfOwnerStorage dao model)
  pure
    ( Replayed
        { end = End {ownerBalance = toInteger balance, ownerStorage = toInteger priced}
        , stateHash = digest closed
        , hashMatchesFullRehash = closed == rehashed
        , conservationInvariantHeld = held
        }
    , storageAtStart
    )

-- Replays a block once per schedule and expects each replay to end as
-- given, all replays to agree on the state hash, and none to break the DAO's
-- conservation invariant.
expectSchedulesEndWith :: Block -> [Schedule] -> End -> Assertion
expectSchedulesEndWith b schedules expected = withCommitWorker $ \submit -> do
  results <- forM schedules $ \schedule -> do
    let label = describeSchedule schedule
    (replayed, storageAtStart) <- replay submit b schedule
    -- A slip in a test's arithmetic must not pass for a finding, nor hide
    -- one: the expected end has to hold exactly the tokens the owner started
    -- with.
    unless (ownerBalance expected + ownerStorage expected == kBalanceAtStart + storageAtStart) $
      assertFailure
        ( label
            ++ ": the expected end does not conserve the owner's tokens; the expectation of this test is wrong"
        )
    pure (label, replayed)

  let total = length schedules
      wrong = [(end r, label) | (label, r) <- results, end r /= expected]
      -- Each end other than the expected one, with how many schedules
      -- produced it and the first of them.
      wrongEnds = M.fromListWith (\(n, _) (m, first) -> (n + m, first)) [(e, (1 :: Int, label)) | (e, label) <- reverse wrong]
      -- Each state hash, with the first schedule that produced it.
      stateHashes = M.fromListWith (\_ first -> first) [(stateHash r, label) | (label, r) <- reverse results]
      brokeInvariant = [label | (label, r) <- results, not (conservationInvariantHeld r)]
      hashDiffers = [label | (label, r) <- results, not (hashMatchesFullRehash r)]
      problems =
        [ show (length wrong)
          ++ " of "
          ++ show total
          ++ " schedules did not leave the owner with "
          ++ describeEnd expected
          ++ ". They left:"
          ++ concat
            [ "\n  " ++ describeEnd e ++ " in " ++ show n ++ " schedule(s), first in: " ++ first
            | (e, (n, first)) <- M.toList wrongEnds
            ]
        | not (null wrong)
        ]
          ++ [ "nodes that take the steps of this block in different orders compute different state hashes:"
              ++ concat ["\n  " ++ h ++ "..., first in: " ++ first | (h, first) <- M.toList stateHashes]
             | M.size stateHashes > 1
             ]
          ++ [ show (length brokeInvariant)
              ++ " of "
              ++ show total
              ++ " schedules broke the DAO's native-token conservation invariant, first: "
              ++ first
             | first : _ <- [brokeInvariant]
             ]
          ++ [ "the hash BlockTX::close returned is not the hash of the state the block left, first in: " ++ first
             | first : _ <- [hashDiffers]
             ]
  unless (null problems) (assertFailure (intercalate "\n" problems))

-- The same over every interleaving of the lock and commit steps of the
-- block's transactions: 6 for two transactions, 90 for three.
expectEveryScheduleEndsWith :: Block -> End -> Assertion
expectEveryScheduleEndsWith b expected = do
  let schedules = everySchedule (length (txs b))
  length schedules @?= (if length (txs b) == 2 then 6 else 90)
  expectSchedulesEndWith b schedules expected

endsWith :: Integer -> Integer -> End
endsWith balance storage = End {ownerBalance = balance, ownerStorage = storage}

tests :: TestTree
tests =
  testGroup
    "StorageCostAccountingTest"
    [ --
      -- A retrocausal queue that replaces another item.
      --

      -- Issue #4977.  The 3-byte bytestring (12030) ends the block as a
      -- one-entry queue (12008), so the owner is 22 better off, whichever
      -- transaction commits first.  The observer leaves the queue's contents
      -- alone; when it commits first it is refunded the bytestring, and
      -- refunding the bytestring to the inserter as well leaves the owner
      -- 12052 better off.
      testCase "ObserverAndInserterOverBytestring" $
        expectEveryScheduleEndsWith
          (block (bytestring 3) [observe [0xa1], insert [0xa1]])
          (endsWith 10000022 12008)
    , -- The same block as the issue reports it: a 1-byte bytestring (12010)
      -- under the cost model of the HogDbTest fixture, where a one-entry
      -- queue costs 12000.  Every node must end at the 10,000,010 the issue
      -- gives for the inserter committing first, none at the 10,012,020 it
      -- gives for the observer committing first.
      testCase "ObserverAndInserterWithTheNumbersOfIssue4977" $
        expectEveryScheduleEndsWith
          (block (bytestring 1) [observe [0xa1], insert [0xa1]]) {costModel = kIssueCostModel}
          (endsWith 10000010 12000)
    , -- Everything a validator submits for the two transactions when the
      -- body of the observer was discarded: each consumes its replay nonce,
      -- the observer adds its observation and the inserter its insert.  The
      -- owner also pays for a replay cache of two nonces (12014), so it ends
      -- 22 - 12014 from where it started.
      testCase "DiscardedObserverAndInserterOverBytestring" $
        expectEveryScheduleEndsWith
          ( block
              (bytestring 3)
              [ observe [0xa1] `andThen` consumeUniquifier 1
              , insert [0xa1] `andThen` consumeUniquifier 2
              ]
          )
          (endsWith 9988008 24022)
    , -- Every further observer leaves the queue as it found it and must cost
      -- nothing: with two of them, refunding each commit that neither
      -- inserts nor consumes pays the bytestring out up to three times.
      testCase "TwoObserversAndInserterOverBytestring" $
        expectEveryScheduleEndsWith
          (block (bytestring 3) [observe [0xa1], observe [0xa1], insert [0xa1]])
          (endsWith 10000022 12008)
    , -- An observer next to a consumer and the transaction that inserts for
      -- both: two entries inserted, one consumed, so again a one-entry queue
      -- (12008) replaces the bytestring (12030).
      testCase "ObserverConsumerAndInserterOverBytestring" $
        expectEveryScheduleEndsWith
          (block (bytestring 3) [observe [0xa1], consume 0 [0xb2], insert [0xa1, 0xb2]])
          (endsWith 10000022 12008)
    , -- The other type a contract data key can hold: an nnint128 (12000)
      -- becomes a one-entry queue (12008), which costs the owner 8.
      testCase "ObserverAndInserterOverNNInt" $
        expectEveryScheduleEndsWith
          (block (nnint 7) [observe [0xa1], insert [0xa1]])
          (endsWith 9999992 12008)
    , -- A delta with nothing in it leaves the same lock state behind as an
      -- observation does.
      testCase "EmptyDeltaAndInserterOverBytestring" $
        expectEveryScheduleEndsWith
          (block (bytestring 3) [emptyQueueDelta, insert [0xa1]])
          (endsWith 10000022 12008)
    , -- Two empty deltas and no insert: the bytestring (12030) is replaced by
      -- an empty queue, which is no item at all, and the owner gets its price
      -- back once.
      testCase "TwoEmptyDeltasOverBytestring" $
        expectEveryScheduleEndsWith
          (block (bytestring 3) [emptyQueueDelta, emptyQueueDelta])
          (endsWith 10012030 0)
    , -- A transaction that deletes the bytestring and then leaves an empty
      -- queue at its key.  Its second request changes the type its first one
      -- left, so it holds the item exclusively and has committed before any
      -- other transaction can take the lock: this block has one schedule.
      -- The insert that follows meets the lock in the state an observation
      -- leaves it in.
      testCase "ExclusiveEmptyQueueThenInserterOverBytestring" $
        expectSchedulesEndWith
          (block (bytestring 3) [erase `andThen` emptyQueueDelta, insert [0xa1]])
          [[0, 0, 1, 1]]
          (endsWith 10000022 12008)
    , -- The blocks above with one condition of the defect removed each.
      --
      -- The first committer changes the queue's contents: a consumer that
      -- commits before the transaction whose entry it consumes.  The queue
      -- ends empty, so the owner gets the bytestring (12030) back.
      testCase "ConsumerAndInserterOverBytestring" $
        expectEveryScheduleEndsWith
          (block (bytestring 3) [consume 0 [0xa1], insert [0xa1]])
          (endsWith 10012030 0)
    , -- The first committer carries a consume, though one that consumed
      -- nothing.  The executor submits that, and no insert, for a
      -- transaction that inserted an entry and consumed it again: the only
      -- delta without contents it sends on its own.  The queue ends with the
      -- other transaction's entry (12008).
      testCase "SelfConsumingInserterAndInserterOverBytestring" $
        expectEveryScheduleEndsWith
          (block (bytestring 3) [consume 0 [], insert [0xa1]])
          (endsWith 10000022 12008)
    , -- The same transaction with the block to itself: the bytestring (12030)
      -- is replaced by an empty queue and the owner gets its price back once.
      -- Two such transactions cannot share a block, since a queue admits one
      -- consumer.
      testCase "SelfConsumingInserterAloneOverBytestring" $
        expectSchedulesEndWith
          (block (bytestring 3) [consume 0 []])
          [[0, 0]]
          (endsWith 10012030 0)
    , -- The key already holds a queue: two entries (12016) become three
      -- (12024).
      testCase "ObserverAndInserterOverQueue" $
        expectEveryScheduleEndsWith
          (block (queue [0x01, 0x02]) [observe [0xa1], insert [0xa1]])
          (endsWith 9999992 12024)
    , -- The key holds nothing: the owner pays for a one-entry queue (12008).
      testCase "ObserverAndInserterOverAbsentKey" $
        expectEveryScheduleEndsWith
          (block absentKey [observe [0xa1], insert [0xa1]])
          (endsWith 9987992 12008)
    , -- A consumer that drains a stored two-entry queue (12016) while two
      -- other transactions insert one entry each: two entries again, nothing
      -- to pay.  When the consumer commits first the queue is empty until the
      -- inserts land.
      testCase "ConsumerAndTwoInsertersOverQueue" $
        expectEveryScheduleEndsWith
          (block (queue [0x01, 0x02]) [consume 1 [], insert [0xa1], insert [0xb2]])
          (endsWith 10000000 12016)
    , --
      -- The other item types that several transactions of one block can
      -- commit to.  Each settles the price of the item it replaces on its
      -- first commit and on no later one.
      --
      testCase "TwoBytestringWritersOverAbsentKey" $
        expectEveryScheduleEndsWith
          (block absentKey [writeBytes 3, writeBytes 3])
          (endsWith 9987970 12030)
    , -- A two-entry queue (12016) becomes a 3-byte bytestring (12030).
      testCase "TwoBytestringWritersOverQueue" $
        expectEveryScheduleEndsWith
          (block (queue [0x01, 0x02]) [writeBytes 3, writeBytes 3])
          (endsWith 9999986 12030)
    , -- A 40-byte bytestring (12400) shrinks to one byte (12010).  As in
      -- issue #4977 the item gets cheaper and no writer reserves anything, so
      -- each commit that settled the old price again would pay out another
      -- 390.
      testCase "ThreeBytestringWritersOverLongerBytestring" $
        expectEveryScheduleEndsWith
          (block (bytestring 40) [writeBytes 1, writeBytes 1, writeBytes 1])
          (endsWith 10000390 12010)
    , testCase "TwoNNIntAddersOverAbsentKey" $
        expectEveryScheduleEndsWith
          (block absentKey [addToNNInt 5, addToNNInt 6])
          (endsWith 9988000 12000)
    , -- A 3-byte bytestring (12030) becomes an nnint128 (12000).
      testCase "TwoNNIntAddersOverBytestring" $
        expectEveryScheduleEndsWith
          (block (bytestring 3) [addToNNInt 5, addToNNInt 6])
          (endsWith 10000030 12000)
    , -- A two-entry queue (12016) becomes an nnint128 (12000).
      testCase "TwoNNIntAddersOverQueue" $
        expectEveryScheduleEndsWith
          (block (queue [0x01, 0x02]) [addToNNInt 5, addToNNInt 6])
          (endsWith 10000016 12000)
    , testCase "TwoDeletionsOverBytestring" $
        expectEveryScheduleEndsWith
          (block (bytestring 3) [erase, erase])
          (endsWith 10012030 0)
    , testCase "TwoDeletionsOverNNInt" $
        expectEveryScheduleEndsWith
          (block (nnint 7) [erase, erase])
          (endsWith 10012000 0)
    , testCase "TwoDeletionsOverQueue" $
        expectEveryScheduleEndsWith
          (block (queue [0x01, 0x02]) [erase, erase])
          (endsWith 10012016 0)
    , -- The owner pays for a replay cache of two nonces (12014).
      testCase "TwoUniquifiersOverAbsentReplayCache" $
        expectEveryScheduleEndsWith
          (block absentKey [consumeUniquifier 1, consumeUniquifier 2])
          (endsWith 9987986 12014)
    , -- A replay cache of two expired nonces (12014): the block drops them and
      -- adds two, so the price stays where it was.  The first commit takes
      -- the cache from two nonces to one and is refunded 7; the second pays 7
      -- for the second nonce.
      testCase "TwoUniquifiersOverExpiredReplayCache" $
        expectEveryScheduleEndsWith
          (block (replayCacheExpiredAtHeight1 [100, 200]) [consumeUniquifier 1, consumeUniquifier 2])
          (endsWith 10000000 12014)
    , -- Two transactions that deploy the same 15-byte contract to the owner's
      -- address (12015).
      testCase "TwoIdenticalDeployments" $
        expectEveryScheduleEndsWith
          (block absentKey [deploy15ByteContract, deploy15ByteContract])
          (endsWith 9987985 12015)
    ]
