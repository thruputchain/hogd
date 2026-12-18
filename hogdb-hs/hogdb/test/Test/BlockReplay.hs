-- | Blocks executed the way an honest proposer executes them and then
-- replayed the way validators replay them.  Ported from
-- @block_replay_test.cc@.
--
-- A proposer runs each transaction as a series of subtransaction pushes: one
-- per contract frame that finishes, each carrying the cumulative deltas of
-- the keys that frame touched, and a last one for the root frame that carries
-- every delta of the transaction again and its replay nonce.  A push that
-- conflicts is rolled back, frames that fail pop the pushes of their
-- children, and a transaction ends by committing, by committing with its body
-- discarded, or by aborting.  The steps of different transactions interleave.
--
-- A validator runs each transaction the proposer committed as one push of its
-- final deltas, with the queue entries the proposer's execution observed
-- attached, followed by its commit.  It takes the lock and commit steps of
-- different transactions in whatever order its threads reach them.
--
-- The database therefore sees the same transaction in two shapes, and it
-- keeps state per push: a later push of a key is narrowed against the earlier
-- one, which can make its lock exclusive and so changes what it reserves and
-- whom it admits.  Everything below checks that the two shapes still agree,
-- where "agree" means that
--
--   * nothing an honest executor sends is refused as executor misbehaviour or
--     trips a CHECK;
--   * the proposer's block and each validator's replay satisfy the DAO's
--     native-token conservation invariant, and return from closing the block
--     the hash that a full rehash gives;
--   * every address ends the block holding exactly what it started with plus
--     what the committed transactions transferred to it, counting its balance
--     and the price locked in everything it stores;
--   * every validator accepts every transaction the proposer committed, in
--     whatever order it takes their steps; and
--   * every validator reaches the proposer's state hash.  The proposer's run
--     contains rolled-back pushes, popped frames and aborted transactions and
--     the validators' replays contain none, so this also requires that those
--     leave nothing behind.
--
-- The scripted tests build single blocks by hand.  The random ones generate
-- them: each case runs a few blocks in sequence on the same databases, so
-- that later blocks start from whatever the earlier ones left.  The generator
-- is the C++ one call for call, on the same pseudo-random sequence, so a seed
-- produces the same case here as there, and the totals of each batch are
-- compared with those the C++ test prints.
module Test.BlockReplay (tests) where

import Control.Monad (foldM, forM, forM_, replicateM, unless, when)
import Data.ByteString qualified as BS
import Data.IORef
import Data.List (intercalate, isPrefixOf)
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as M
import Data.Maybe (catMaybes, fromMaybe, isJust)
import Data.Set (Set)
import Data.Set qualified as S
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Base.Bytes (encodeHex)
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.BlockTx (BlockTx)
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
import Numeric (showHex)
import System.Environment (lookupEnv)
import Test.AcctSupport
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao (withDao)

-- Distinct per-item, per-byte, per-entry and per-nonce prices, so that an
-- error in any count reaches a balance.
kCostModel :: StorageCostModel
kCostModel = Cost.testCostModel 12000 10 8 7 1234

kFirstHeight :: BlockHeight
kFirstHeight = 2

kBalanceAtStart :: Integer
kBalanceAtStart = 10000000

-- Transactions mostly work on the first kBusyAddresses addresses.
kAddresses, kBusyAddresses, kDataKeys :: Int
kAddresses = 3
kBusyAddresses = 2
kDataKeys = 2

addressAt :: Int -> Address
addressAt index = makeAddressFromInt (0x497700 + fromIntegral index)

dataKey :: Int -> Int -> ItemKey
dataKey addressIndex keyIndex = makeItemKeyFromInt (addressAt addressIndex) (fromIntegral keyIndex + 1)

describeEntries :: [QueueEntry] -> String
describeEntries entries = "[" ++ unwords (map encodeHex entries) ++ "]"

hex :: Word8 -> String
hex v = "0x" ++ showHex v ""

--------------------------------------------------------------------------------
-- What a transaction sends: one delta per key per push.

data Kind
  = KBytes
  | KNNIntAdd
  | KNNIntSetAdd
  | KDelete
  | KQueue
  | KBalance
  | KAuth
  | KDeployment
  | KUniquifier
  deriving (Eq, Show)

data KeyDelta = KeyDelta
  { kdKind :: Kind
  , kdAddress :: Int
  , kdKey :: Int
  , kdExclusive :: Bool
  , -- Bytes; a deployment uses length and fill as code size and code tag.
    kdLength :: Int
  , kdFill :: Word8
  , -- Nonnegative integers and balances.
    kdBase :: Integer
  , kdAmount :: Integer
  , kdQueue :: RetrocausalQueueDelta
  , -- Auth: the key registered in each changed slot, or nothing to clear it.
    kdSigners :: Map Word32 (Maybe Word8)
  , kdWeight :: Maybe Word32
  , -- Uniquifiers.
    kdExpiry :: Word64
  , kdNonce :: Word64
  }

noQueueDelta :: RetrocausalQueueDelta
noQueueDelta =
  RetrocausalQueueDelta
    { consume = RetrocausalQueueConsume'kRcqNoConsume
    , insert = RetrocausalQueueInsertDelta {added_entries = V.empty}
    , observed_concurrent_entries = V.empty
    }

keyDelta :: Kind -> Int -> Int -> KeyDelta
keyDelta kind addressIndex keyIndex =
  KeyDelta
    { kdKind = kind
    , kdAddress = addressIndex
    , kdKey = keyIndex
    , kdExclusive = False
    , kdLength = 0
    , kdFill = 0
    , kdBase = 0
    , kdAmount = 0
    , kdQueue = noQueueDelta
    , kdSigners = M.empty
    , kdWeight = Nothing
    , kdExpiry = 0
    , kdNonce = 0
    }

describeDelta :: KeyDelta -> String
describeDelta d = case kdKind d of
  KBytes -> "data " ++ place ++ " = bytes(" ++ show (kdLength d) ++ ", " ++ hex (kdFill d) ++ ")"
  KNNIntAdd -> "data " ++ place ++ " nnint += " ++ show (kdAmount d)
  KNNIntSetAdd -> "data " ++ place ++ " nnint = " ++ show (kdBase d) ++ " + " ++ show (kdAmount d)
  KDelete -> "data " ++ place ++ " delete"
  KQueue ->
    let q = kdQueue d
        consumed = case q.consume of
          RetrocausalQueueConsume'kRcqNoConsume -> ""
          RetrocausalQueueConsume'kRcqConsume c ->
            " consume(past "
              ++ show c.past_block_consume.max_fully_consumed_block_number
              ++ "+"
              ++ show c.past_block_consume.partial_consumed_number
              ++ ", current "
              ++ describeEntries (V.toList c.current_block_consumed)
              ++ ")"
          RetrocausalQueueConsume'kRcqReplace -> " replace"
          RetrocausalQueueConsume'kRcqReplaceConsume current ->
            " replace consume(current " ++ describeEntries (V.toList current) ++ ")"
        inserted
          | V.null q.insert.added_entries = ""
          | otherwise = " insert" ++ describeEntries (V.toList q.insert.added_entries)
        observed
          | V.null q.observed_concurrent_entries = ""
          | otherwise = " observe" ++ describeEntries (V.toList q.observed_concurrent_entries)
     in "data " ++ place ++ " queue" ++ consumed ++ inserted ++ observed
  KBalance -> "balance " ++ show (kdAddress d) ++ " += " ++ show (kdAmount d)
  KAuth ->
    "auth "
      ++ show (kdAddress d)
      ++ concat
        [ maybe (" slot" ++ show slot ++ "=clear") (\fill -> " slot" ++ show slot ++ "=" ++ hex fill) signer
        | (slot, signer) <- M.toList (kdSigners d)
        ]
      ++ maybe "" (\w -> " weight=" ++ show w) (kdWeight d)
  KDeployment -> "deploy " ++ show (kdAddress d) ++ " code(" ++ show (kdLength d) ++ ", " ++ hex (kdFill d) ++ ")"
  KUniquifier -> "nonce " ++ show (kdAddress d) ++ " " ++ show (kdExpiry d) ++ "." ++ show (kdNonce d)
  where
    place = show (kdAddress d) ++ "." ++ show (kdKey d) ++ (if kdExclusive d then " exclusive" else "")

-- Makes the request the RPC layer makes for a delta.
request :: InvokeTx -> KeyDelta -> IO (HogDbStatus ())
request tx d = case kdKind d of
  KBytes -> Tx.requestBytes tx key (BS.replicate (kdLength d) (kdFill d)) flags
  KNNIntAdd -> Tx.requestNNInt128Add tx key (fromInteger (kdAmount d)) flags
  KNNIntSetAdd -> Tx.requestNNInt128SetAdd tx key (fromInteger (kdBase d)) (fromInteger (kdAmount d)) flags
  KDelete -> Tx.requestDeletion tx key flags
  KQueue -> Tx.requestRetrocausalQueue tx key (kdQueue d) flags
  KBalance -> Tx.requestNNInt128Add tx (makeAddressBalanceItemKey addr) (fromInteger (kdAmount d)) flags
  KAuth ->
    Tx.requestAuthData
      tx
      addr
      AuthDataChangeArgs
        { auth_data_change_signers =
            V.fromList
              [ AuthDataChangeSigner
                  { public_key_id = slot
                  , public_key =
                      fmap
                        (\fill -> PublicKeyConfig {key = PublicKey'Ed25519 (BS.replicate 32 fill), max_weight = 100})
                        signer
                  }
              | (slot, signer) <- M.toList (kdSigners d)
              ]
        , new_required_weight = kdWeight d
        }
      flags
  KDeployment ->
    Tx.requestDeployContract
      tx
      addr
      DeployedContractHash
        { hash = sha256 (BS.pack [kdFill d, fromIntegral (kdLength d)])
        , contract_size = fromIntegral (kdLength d)
        , contract_type = ContractType'kRv32
        }
      flags
  KUniquifier ->
    Tx.requestConsumeUniquifier
      tx
      addr
      Uniquifier {block_expiry_height = fromIntegral (kdExpiry d), nonce = kdNonce d}
      flags
  where
    flags = if kdExclusive d then kExclusiveFlags else kNoFlags
    addr = addressAt (kdAddress d)
    key = dataKey (kdAddress d) (kdKey d)

--------------------------------------------------------------------------------
-- A model of what the executor keeps for each key a transaction touches,
-- enough to produce the deltas an honest executor sends and no others.

-- What a queue key holds at block start.
data QueueBase = QueueBase
  { qbIsQueue :: Bool
  , qbFullyConsumed :: Word64
  , qbPartiallyConsumed :: Word64
  , -- Its live blocks, by block number.
    qbBlocks :: Map Word64 [QueueEntry]
  }

loadQueueBase :: Dao -> ItemKey -> IO QueueBase
loadQueueBase dao key =
  Dao.readRetrocausalQueueMetadata dao key >>= \case
    Left e -> do
      assertBool ("queue metadata: " ++ hogDbMessage e) (e == ENotFound || e == ETypeMismatch)
      pure QueueBase {qbIsQueue = False, qbFullyConsumed = 0, qbPartiallyConsumed = 0, qbBlocks = M.empty}
    Right meta -> do
      let fully = meta.consume_state.max_fully_consumed_block_number
      blocks <- forM [fully + 1 .. meta.max_live_block_num] $ \number -> do
        stored <- expectOk "live queue block" (Dao.readRetrocausalQueueBlock dao key number)
        pure (number, V.toList stored.entries)
      pure
        QueueBase
          { qbIsQueue = True
          , qbFullyConsumed = fully
          , qbPartiallyConsumed = meta.consume_state.partial_consumed_number
          , qbBlocks = M.fromList blocks
          }

-- The executor's view of a queue.
data QueueView = QueueView
  { -- A queue for a key the transaction deleted or overwrote: it has no
    -- stored blocks of its own, and the database places the consume of the
    -- committed queue.
    qvReplace :: Bool
  , qvConsumes :: Bool
  , qvFullyConsumedBlock :: Word64
  , qvPartiallyConsumed :: Word64
  , -- Entries of other transactions of this block, in the order consumed.
    qvConcurrentConsumed :: [QueueEntry]
  , qvInserted :: [QueueEntry]
  , qvSelfConsumed :: Int
  }

freshQueue :: QueueView
freshQueue =
  QueueView
    { qvReplace = False
    , qvConsumes = False
    , qvFullyConsumedBlock = 0
    , qvPartiallyConsumed = 0
    , qvConcurrentConsumed = []
    , qvInserted = []
    , qvSelfConsumed = 0
    }

-- Reads the concurrent entry at an index of a queue, if another transaction
-- has committed one there.
type ConcurrentRead = Int -> IO (Maybe QueueEntry)

startConsuming :: QueueBase -> QueueView -> QueueView
startConsuming base q
  | qvConsumes q = q
  | not (qvReplace q) && qbIsQueue base =
      q {qvConsumes = True, qvFullyConsumedBlock = qbFullyConsumed base, qvPartiallyConsumed = qbPartiallyConsumed base}
  | otherwise = q {qvConsumes = True}

-- The executor's "next item": entries of stored blocks first (none for a
-- replacement), then the transaction's own inserts, then those of other
-- transactions.  Returns whether there was an entry, and the queue with it
-- consumed if asked to advance.
readNext :: QueueBase -> Bool -> ConcurrentRead -> QueueView -> IO (Bool, QueueView)
readNext base advance concurrent q = case stored of
  Just (number, entries) -> do
    assertBool "the stored position is inside its block" (fromIntegral offset < length entries)
    let consuming = startConsuming base q
        stepped = consuming {qvPartiallyConsumed = qvPartiallyConsumed consuming + 1}
        advanced
          | fromIntegral (qvPartiallyConsumed stepped) == length entries =
              stepped {qvFullyConsumedBlock = number, qvPartiallyConsumed = 0}
          | otherwise = stepped
    pure (True, if advance then advanced else q)
  Nothing
    | qvSelfConsumed q < length (qvInserted q) ->
        pure (True, if advance then startConsuming base q {qvSelfConsumed = qvSelfConsumed q + 1} else q)
    | otherwise ->
        concurrent (length (qvConcurrentConsumed q)) >>= \case
          Just entry ->
            pure
              ( True
              , if advance
                  then (startConsuming base q) {qvConcurrentConsumed = qvConcurrentConsumed q ++ [entry]}
                  else q
              )
          Nothing -> pure (False, q)
  where
    (blockNumber, offset)
      | qvConsumes q = (qvFullyConsumedBlock q + 1, qvPartiallyConsumed q)
      | qbIsQueue base = (qbFullyConsumed base + 1, qbPartiallyConsumed base)
      | otherwise = (1, 0)
    stored
      | not (qvReplace q) && qbIsQueue base = M.lookupGE blockNumber (qbBlocks base)
      | otherwise = Nothing

-- The delta the executor sends for a queue.  The observations are the
-- concurrent entries the transaction read and did not consume, which only a
-- validator sends.
queueDeltaOf :: QueueView -> [QueueEntry] -> RetrocausalQueueDelta
queueDeltaOf q observations =
  RetrocausalQueueDelta
    { consume = consumed
    , insert = RetrocausalQueueInsertDelta {added_entries = V.fromList (drop (qvSelfConsumed q) (qvInserted q))}
    , observed_concurrent_entries = V.fromList observations
    }
  where
    consumed
      | qvReplace q && qvConsumes q = RetrocausalQueueConsume'kRcqReplaceConsume (V.fromList (qvConcurrentConsumed q))
      | qvReplace q = RetrocausalQueueConsume'kRcqReplace
      | qvConsumes q =
          RetrocausalQueueConsume'kRcqConsume
            RetrocausalQueueConsumeDelta
              { past_block_consume =
                  RetrocausalQueuePastBlockConsumeDelta
                    { max_fully_consumed_block_number = qvFullyConsumedBlock q
                    , partial_consumed_number = qvPartiallyConsumed q
                    }
              , current_block_consumed = V.fromList (qvConcurrentConsumed q)
              }
      | otherwise = RetrocausalQueueConsume'kRcqNoConsume

data DataType = Untouched | DBytes | DNNInt | DDeleted | DQueue
  deriving (Eq)

-- The executor's view of a contract data key.
data DataView = DataView
  { dvType :: DataType
  , -- The ExclusiveLock storage flag.
    dvExclusive :: Bool
  , dvLength :: Int
  , dvFill :: Word8
  , -- An nnint relative to the snapshot's value when it has no base.
    dvBase :: Maybe Integer
  , dvAdd :: Integer
  , dvQueue :: QueueView
  , -- The concurrent entries consumed before the key stopped being a queue.
    dvConsumedBeforeReplacement :: [QueueEntry]
  }

freshData :: DataView
freshData =
  DataView
    { dvType = Untouched
    , dvExclusive = False
    , dvLength = 0
    , dvFill = 0
    , dvBase = Nothing
    , dvAdd = 0
    , dvQueue = freshQueue
    , dvConsumedBeforeReplacement = []
    }

leaveQueue :: DataView -> DataView
leaveQueue view
  | dvType view == DQueue =
      view {dvConsumedBeforeReplacement = qvConcurrentConsumed (dvQueue view), dvQueue = freshQueue}
  | otherwise = view

-- The queue a key the transaction deleted or wrote another type to starts
-- as.  It keeps the concurrent entries consumed before the key was replaced,
-- and consumes from then on.
replacementQueue :: DataView -> QueueView
replacementQueue view =
  freshQueue
    { qvReplace = True
    , qvConcurrentConsumed = dvConsumedBeforeReplacement view
    , qvConsumes = not (null (dvConsumedBeforeReplacement view))
    }

-- A key the transaction has not touched continues the snapshot's queue; one
-- it deleted or wrote another type to starts a replacement queue.
asQueue :: DataView -> DataView
asQueue view = case dvType view of
  DQueue -> view
  Untouched -> view {dvType = DQueue, dvQueue = freshQueue}
  _ -> view {dvType = DQueue, dvQueue = replacementQueue view}

data AuthView = AuthView
  { avSigners :: Map Word32 (Maybe Word8)
  , avWeight :: Maybe Word32
  , avTouched :: Bool
  }

-- Everything one transaction has changed, as of one of its frames.
data View = View
  { vData :: Map (Int, Int) DataView
  , -- The cumulative amount the transaction moved into each balance.
    vTransfer :: Map Int Integer
  , vAuth :: Map Int AuthView
  , -- Code size and tag.
    vDeployment :: Map Int (Int, Word8)
  }

freshView :: View
freshView =
  View
    { vData = M.fromList [((a, k), freshData) | a <- [0 .. kAddresses - 1], k <- [0 .. kDataKeys - 1]]
    , vTransfer = M.empty
    , vAuth = M.fromList [(a, AuthView M.empty Nothing False) | a <- [0 .. kAddresses - 1]]
    , vDeployment = M.empty
    }

-- Ordered as the C++ orders them: by kind, then address, then key.
data SlotKind = SData | SBalance | SAuth | SDeployment
  deriving (Eq, Ord)

data Slot = Slot SlotKind Int Int
  deriving (Eq, Ord)

-- The delta a view yields for a slot, if any.  The uncovered entries are the
-- concurrent queue entries the transaction observed at a data key beyond
-- those its view consumed; a proposer passes none.
deltaFor :: View -> Slot -> [QueueEntry] -> Maybe KeyDelta
deltaFor view (Slot kind a k) uncovered = case kind of
  SData ->
    let dat = vData view M.! (a, k)
        d = (keyDelta KBytes a k) {kdExclusive = dvExclusive dat}
     in case dvType dat of
          Untouched
            | null uncovered -> Nothing
            | otherwise -> Just d {kdExclusive = False, kdKind = KQueue, kdQueue = queueDeltaOf freshQueue uncovered}
          DBytes -> Just d {kdKind = KBytes, kdLength = dvLength dat, kdFill = dvFill dat}
          DNNInt ->
            Just
              d
                { kdKind = if isJust (dvBase dat) then KNNIntSetAdd else KNNIntAdd
                , kdBase = fromMaybe 0 (dvBase dat)
                , kdAmount = dvAdd dat
                }
          DDeleted -> Just d {kdKind = KDelete}
          DQueue -> Just d {kdKind = KQueue, kdQueue = queueDeltaOf (dvQueue dat) uncovered}
  SBalance -> (\moved -> (keyDelta KBalance a k) {kdAmount = moved}) <$> M.lookup a (vTransfer view)
  SAuth ->
    let auth = vAuth view M.! a
     in if avTouched auth
          then Just (keyDelta KAuth a k) {kdSigners = avSigners auth, kdWeight = avWeight auth}
          else Nothing
  SDeployment -> (\(size, tag) -> (keyDelta KDeployment a k) {kdLength = size, kdFill = tag}) <$> M.lookup a (vDeployment view)

allSlots :: [Slot]
allSlots =
  concat
    [ [Slot SData a k | k <- [0 .. kDataKeys - 1]] ++ [Slot SBalance a 0, Slot SAuth a 0, Slot SDeployment a 0]
    | a <- [0 .. kAddresses - 1]
    ]

--------------------------------------------------------------------------------
-- Databases and blocks.

-- An item a chain holds before its first block.
data StoredItem = StoredBytes Int | StoredNNInt Integer

-- What a chain holds before its first block.
data Genesis = Genesis
  { -- No amount: the address has no balance row.  By default the busy
    -- addresses can pay for anything and the last one has no row.
    gBalance :: Map Int Integer
  , gItems :: Map (Int, Int) StoredItem
  }

defaultGenesis :: Genesis
defaultGenesis = Genesis {gBalance = M.fromList [(0, kBalanceAtStart), (1, kBalanceAtStart)], gItems = M.empty}

describeGenesis :: Genesis -> String
describeGenesis genesis =
  "at start:"
    ++ concat
      [ maybe
          (" address " ++ show a ++ " has no balance row")
          (\b -> " address " ++ show a ++ " holds " ++ show b)
          (M.lookup a (gBalance genesis))
          ++ concat
            [ case M.lookup (a, k) (gItems genesis) of
                Just (StoredBytes len) -> ", data " ++ show a ++ "." ++ show k ++ " = bytes(" ++ show len ++ ")"
                Just (StoredNNInt v) -> ", data " ++ show a ++ "." ++ show k ++ " = nnint " ++ show v
                Nothing -> ""
            | k <- [0 .. kDataKeys - 1]
            ]
          ++ ";"
      | a <- [0 .. kAddresses - 1]
      ]

-- A fresh database.
data Chain = Chain
  { chainDao :: Dao
  , chainTip :: IORef StorageLongHash
  }

withChain :: Genesis -> (Chain -> IO a) -> IO a
withChain genesis act = withDao $ \dao -> do
  forM_ [0 .. kAddresses - 1] $ \a -> do
    let balance = M.lookup a (gBalance genesis)
    forM_ balance $ \b -> expectOk "genesis balance" (Dao.writeAddressBalance dao (addressAt a) (fromInteger b))
    forM_ [0 .. kDataKeys - 1] $ \k -> forM_ (M.lookup (a, k) (gItems genesis)) $ \item -> do
      -- Only an address with a balance row can have paid for an item.
      assertBool "an address that stores an item has a balance row" (isJust balance)
      case item of
        StoredBytes len -> expectOk "genesis bytes" (Dao.writeBytes dao (dataKey a k) (BS.replicate len 0x42))
        StoredNNInt v -> expectOk "genesis nnint" (Dao.writeNNInt128 dao (dataKey a k) (fromInteger v))
  tip <- Dao.computeFullDbHash dao >>= newIORef
  act Chain {chainDao = dao, chainTip = tip}

-- What an address holds: its balance, and the price locked in its balance
-- row and in everything stored under it.
wealth :: Chain -> Int -> IO Integer
wealth chain index = do
  let dao = chainDao chain
      addr = addressAt index
  held <-
    Dao.readAddressBalance dao addr >>= \case
      Right balance -> pure (toInteger balance + toInteger (Cost.balanceCost kCostModel))
      Left ENotFound -> pure 0
      Left e -> assertFailure ("balance of address " ++ show index ++ ": " ++ hogDbMessage e)
  let keys =
        [makeReplayCacheItemKey addr, makeAddressAuthDataItemKey addr, makeAddressMetadataItemKey addr]
          ++ [dataKey index k | k <- [0 .. kDataKeys - 1]]
  locked <- forM keys $ \key ->
    Dao.getChargedStorageCostAndCacheData dao key kCostModel >>= \case
      Right (charged, _) -> pure (toInteger charged)
      Left ENotFound -> pure 0
      Left e -> assertFailure ("storage of address " ++ show index ++ ": " ++ hogDbMessage e)
  pure (held + sum locked)

-- One block open on one chain.
data OpenBlock = OpenBlock
  { obChain :: Chain
  , obTx :: BlockTx
  , obWealthAtStart :: [Integer]
  }

openOn :: Submit -> Chain -> BlockHeight -> BlockExecutionMode -> IO OpenBlock
openOn submit chain height mode = do
  blockTx <- openBlock (chainDao chain) kCostModel submit height mode
  atStart <- mapM (wealth chain) [0 .. kAddresses - 1]
  enableDebugInvariants (chainDao chain) kCostModel kSingleShardIdentity
  pure OpenBlock {obChain = chain, obTx = blockTx, obWealthAtStart = atStart}

-- Closes the block: stages what the block's locks hold and returns the hash
-- of the state that leaves.
closeBlock :: OpenBlock -> IO (HogDbStatus StorageLongHash)
closeBlock b = readIORef (chainTip (obChain b)) >>= BlockTx.close (obTx b)

-- Commits the block the hash came from.  The transferred amounts are what
-- the committed transactions moved into each balance.  Returns what went
-- wrong.
commitBlock :: OpenBlock -> StorageLongHash -> [Integer] -> IO [String]
commitBlock b closed transferred = do
  let chain = obChain b
      dao = chainDao chain
  BlockTx.commit (obTx b) >>= \case
    Left e -> do
      Dao.clearInvariants dao
      pure ["block commit failed: " ++ hogDbMessage e]
    Right () -> do
      held <- Dao.checkInvariants dao
      rehashed <- Dao.computeFullDbHash dao
      atEnd <- mapM (wealth chain) [0 .. kAddresses - 1]
      writeIORef (chainTip chain) closed
      pure $
        ["the DAO's conservation invariant does not hold" | not held]
          ++ ["BlockTX::close did not return the hash of the state the block left" | closed /= rehashed]
          ++ [ "address "
              ++ show a
              ++ " ends the block holding "
              ++ show actual
              ++ ", but started with "
              ++ show start
              ++ " and was transferred "
              ++ show moved
              ++ ": "
              ++ show (actual - start - moved)
              ++ " appeared from nowhere"
             | (a, start, moved, actual) <- zip4' [0 :: Int ..] (obWealthAtStart b) transferred atEnd
             , actual /= start + moved
             ]
  where
    zip4' (a : as) (x : xs) (y : ys) (z : zs) = (a, x, y, z) : zip4' as xs ys zs
    zip4' _ _ _ _ = []

-- Closes and commits the block.  Returns what went wrong.
finish :: OpenBlock -> [Integer] -> IO [String]
finish b transferred =
  closeBlock b >>= \case
    Left e -> do
      Dao.clearInvariants (chainDao (obChain b))
      pure ["close failed: " ++ hogDbMessage e]
    Right closed -> commitBlock b closed transferred

nothingTransferred :: [Integer]
nothingTransferred = replicate kAddresses 0

-- How a push ended.
data Pushed
  = Accepted
  | -- A conflict with another transaction, or with the state; the push was
    -- rolled back.
    Conflict
  | -- Any other failure, which an honest executor must never see.
    Refused
  deriving (Eq, Show)

-- The executor RPC's "push a new subtransaction".  Evaluating all is the
-- debug proposer's behaviour of evaluating every delta of a conflicting
-- batch before rolling it back.  Also returns why the push was not accepted,
-- if it was not.
push :: InvokeTx -> [KeyDelta] -> Bool -> IO (Pushed, String)
push tx batch evaluateAll = do
  depth <- Tx.createSavepoint tx
  let rollback = Tx.rollbackToSavepoint tx (depth - 1)
      isConflict code = code == EConflict || code == EOverflow
      requests [] conflicted why = pure (Right (conflicted, why))
      requests (d : rest) conflicted why =
        request tx d >>= \case
          Right () -> requests rest conflicted why
          Left code
            | not (isConflict code) -> rollback >> pure (Left (Refused, text))
            | not evaluateAll -> rollback >> pure (Left (Conflict, text))
            | otherwise -> requests rest True text
            where
              text = describeDelta d ++ ": " ++ hogDbMessage code
  requests batch False "" >>= \case
    Left ended -> pure ended
    Right (conflicted, why) ->
      Tx.syncBalanceLocks tx evaluateAll >>= \case
        Left failure -> do
          let code = Tx.syncError failure
          rollback
          pure
            ( if isConflict code then Conflict else Refused
            , if conflicted then why else "balance locks: " ++ hogDbMessage code
            )
        Right ()
          | conflicted -> rollback >> pure (Conflict, why)
          | otherwise -> Tx.assertIsValid tx >> pure (Accepted, why)

--------------------------------------------------------------------------------
-- The proposer.

-- A transaction the proposer committed, as a validator replays it.
data CommittedTx = CommittedTx
  { ctId :: Int
  , ctBatch :: [KeyDelta]
  , ctTransferred :: [Integer]
  }

data ProposedBlock = ProposedBlock
  { -- In the order the proposer committed them.
    pbCommitted :: [CommittedTx]
  , pbHash :: StorageLongHash
  , pbTransactions :: Int
  , pbPushes :: Int
  , pbConflicts :: Int
  , -- Those of the conflicts that were a balance too small.
    pbUnaffordable :: Int
  }

data Shape = Shape
  { shBlocks :: Int
  , shValidators :: Int
  , shMaxTransactions :: Int
  , -- The most frames a transaction pushes before its root frame.
    shMaxChildFrames :: Int
  , -- Whether addresses start out unable to pay for much, with items they
    -- already hold.
    shPoorOwners :: Bool
  }

defaultShape :: Shape
defaultShape = Shape {shBlocks = 3, shValidators = 2, shMaxTransactions = 5, shMaxChildFrames = 3, shPoorOwners = False}

-- The state a case starts from.
randomGenesis :: Rng -> Shape -> IO Genesis
randomGenesis rng shape
  | not (shPoorOwners shape) = pure defaultGenesis
  | otherwise = foldM address defaultGenesis [1 .. kAddresses - 1]
  where
    -- Balances below the price of one item, of one item, and of two.
    address genesis a = do
      skipped <- if a == kAddresses - 1 then chance rng 50 else pure False
      if skipped
        then pure genesis
        else do
          balance <- pick rng [0, 300, 5000, 12100, 13000, 25000, 40000]
          items <- foldM (item a) (gItems genesis) [0 .. kDataKeys - 1]
          pure genesis {gBalance = M.insert a balance (gBalance genesis), gItems = items}
    item a items k = do
      roll <- below rng 100
      if
        | roll < 40 -> (\len -> M.insert (a, k) (StoredBytes len) items) <$> pick rng [3, 40]
        | roll < 60 -> (\v -> M.insert (a, k) (StoredNNInt v) items) <$> pick rng [0, 7]
        | otherwise -> pure items

-- A nonce that some transaction of the case used, for the transactions that
-- replay one.
data UsedNonce = UsedNonce
  { unAddress :: Int
  , unExpiry :: Word64
  , unNonce :: Word64
  }

nonceDelta :: UsedNonce -> KeyDelta
nonceDelta n = (keyDelta KUniquifier (unAddress n) 0) {kdExpiry = unExpiry n, kdNonce = unNonce n}

data TxState = Running | RootPushed | Committed | Aborted
  deriving (Eq)

data Proposing = Proposing
  { pgId :: Int
  , pgTx :: InvokeTx
  , -- The transaction's view after each push that holds, latest first; the
    -- last is its view before any.
    pgViews :: IORef [View]
  , -- The concurrent entries the transaction read from each queue, by index.
    pgObserved :: IORef (Map (Int, Int) [QueueEntry])
  , pgNonce :: UsedNonce
  , pgChildFramesLeft :: IORef Int
  , pgState :: IORef TxState
  }

-- What a case carries from block to block.
data Case = Case
  { caseRng :: Rng
  , caseShape :: Shape
  , caseUsedNonces :: IORef [UsedNonce]
  , caseNextNonce :: IORef Word64
  , caseLog :: IORef [String]
  }

logLine :: Case -> String -> IO ()
logLine c line = modifyIORef' (caseLog c) (line :)

data Proposer = Proposer
  { prCase :: Case
  , prChain :: Chain
  , prHeight :: BlockHeight
  , prBlock :: OpenBlock
  , prQueueBases :: IORef (Map (Int, Int) QueueBase)
  , prEntrySequence :: IORef Int
  , prProblems :: IORef [String]
  , prCommitted :: IORef [CommittedTx]
  , prPushes :: IORef Int
  , prConflicts :: IORef Int
  , prUnaffordable :: IORef Int
  }

-- Runs one block.  Returns the block, and what went wrong.
propose :: Submit -> Case -> Chain -> BlockHeight -> IO (ProposedBlock, [String])
propose submit c chain height = do
  opened <- openOn submit chain height BlockExecutionMode'kBlockExecutionModeProposal
  pr <-
    Proposer c chain height opened
      <$> newIORef M.empty
      <*> newIORef 0
      <*> newIORef []
      <*> newIORef []
      <*> newIORef 0
      <*> newIORef 0
      <*> newIORef 0
  let rng = caseRng c
      shape = caseShape c
  count <- (2 +) <$> below rng (shMaxTransactions shape - 1)
  txs <- forM [0 .. count - 1] $ \i -> do
    tx <- Tx.newInvokeTx (obTx opened)
    childFrames <- below rng (shMaxChildFrames shape + 1)
    nonce <- pickNonce pr
    Proposing i tx <$> newIORef [freshView] <*> newIORef M.empty <*> pure nonce <*> newIORef childFrames <*> newIORef Running

  let proposed problems = do
        committed <- reverse <$> readIORef (prCommitted pr)
        tip <- readIORef (chainTip chain)
        block <-
          ProposedBlock committed tip count
            <$> readIORef (prPushes pr)
            <*> readIORef (prConflicts pr)
            <*> readIORef (prUnaffordable pr)
        pure (block, problems)
      run = do
        states <- mapM (readIORef . pgState) txs
        let live = [tx | (tx, state) <- zip txs states, state == Running || state == RootPushed]
        if null live
          then do
            committed <- reverse <$> readIORef (prCommitted pr)
            let transferred = foldl (zipWith (+)) nothingTransferred (map ctTransferred committed)
            problems <- finish opened transferred
            tip <- readIORef (chainTip chain)
            logLine c ("  proposer: " ++ show (length committed) ++ " committed, state " ++ digest tip)
            proposed problems
          else do
            index <- below rng (length live)
            step pr (live !! index)
            problems <- reverse <$> readIORef (prProblems pr)
            if null problems then run else proposed problems
  run

pickNonce :: Proposer -> IO UsedNonce
pickNonce pr = do
  let c = prCase pr
      rng = caseRng c
  used <- readIORef (caseUsedNonces c)
  replayed <- if null used then pure False else chance rng 10
  if replayed
    then (used !!) <$> below rng (length used)
    else do
      first <- below rng kAddresses
      addressIndex <- if first < 2 then below rng 2 else below rng kAddresses
      expiry <- (fromIntegral (prHeight pr) +) . fromIntegral <$> below rng 3
      number <- atomicModifyIORef' (caseNextNonce c) (\n -> (n + 1, n))
      -- Mostly an address that can pay for the nonce, or little would
      -- commit.
      payer <- if shPoorOwners (caseShape c) then chance rng 70 else pure False
      let nonce = UsedNonce {unAddress = if payer then 0 else addressIndex, unExpiry = expiry, unNonce = number}
      modifyIORef' (caseUsedNonces c) (++ [nonce])
      pure nonce

queueBase :: Proposer -> Int -> Int -> IO QueueBase
queueBase pr a k =
  (M.lookup (a, k) <$> readIORef (prQueueBases pr)) >>= \case
    Just base -> pure base
    Nothing -> do
      base <- loadQueueBase (chainDao (prChain pr)) (dataKey a k)
      modifyIORef' (prQueueBases pr) (M.insert (a, k) base)
      pure base

-- Reads through the block the way a proposing executor reads concurrent
-- entries, recording what it saw.
concurrentReader :: Proposer -> Proposing -> Int -> Int -> ConcurrentRead
concurrentReader pr tx a k index =
  expectOk "concurrent queue entry" (BlockTx.getConcurrentRcqEntry (obTx (prBlock pr)) (dataKey a k) (fromIntegral index)) >>= \case
    Nothing -> pure Nothing
    Just entry -> do
      seen <- M.findWithDefault [] (a, k) <$> readIORef (pgObserved tx)
      if index < length seen
        then assertEqual "a concurrent entry reads the same twice" (seen !! index) entry
        else do
          assertEqual "concurrent entries are read in order" (length seen) index
          modifyIORef' (pgObserved tx) (M.insert (a, k) (seen ++ [entry]))
      pure (Just entry)

-- Mostly the busy addresses.
pickAddress :: Rng -> IO Int
pickAddress rng = do
  busy <- chance rng 85
  below rng (if busy then kBusyAddresses else kAddresses)

freshEntry :: Proposer -> Proposing -> IO QueueEntry
freshEntry pr tx = do
  let rng = caseRng (prCase pr)
  common <- chance rng 30
  if common
    then -- From a small alphabet, so that different transactions insert
    -- equal entries.
      BS.singleton <$> pick rng [0xe1, 0xe2]
    else do
      sequenceNumber <- atomicModifyIORef' (prEntrySequence pr) (\n -> (n + 1, n))
      pure (BS.pack [fromIntegral (0x10 + pgId tx), fromIntegral sequenceNumber])

-- One thing a contract does, applied to a view.  Records the slots whose
-- delta it changed.
operate :: Proposer -> Proposing -> IORef View -> IORef (Set Slot) -> IO ()
operate pr tx viewRef touchedRef = do
  let rng = caseRng (prCase pr)
      touch slot = modifyIORef' touchedRef (S.insert slot)
  roll <- below rng 100
  if
    | roll < 80 -> do
        a <- pickAddress rng
        k <- below rng kDataKeys
        let slot = Slot SData a k
            current = (M.! (a, k)) . vData <$> readIORef viewRef
            change f = modifyIORef' viewRef (\v -> v {vData = M.adjust f (a, k) (vData v)})
        dat <- current
        if
          | roll < 20 -> do
              len <- pick rng [1, 3, 3, 40]
              fill <- pick rng [0x17, 0x17, 0x42]
              change (\d -> (leaveQueue d) {dvType = DBytes, dvLength = len, dvFill = fill})
              touch slot
          | roll < 33 -> do
              amount <- pick rng [1, 5, 100, -1, -3]
              case dvType dat of
                DNNInt
                  -- The executor refuses to take a known value below zero.
                  | Just base <- dvBase dat, amount < 0, base + dvAdd dat + amount < 0 -> pure ()
                  | otherwise -> change (\d -> d {dvAdd = dvAdd d + amount}) >> touch slot
                Untouched -> change (\d -> d {dvType = DNNInt, dvBase = Nothing, dvAdd = amount}) >> touch slot
                _
                  | amount < 0 -> pure ()
                  | otherwise -> do
                      change (\d -> (leaveQueue d) {dvType = DNNInt, dvBase = Just 0, dvAdd = amount})
                      touch slot
          | roll < 38 -> do
              base <- pick rng [0, 7]
              change (\d -> (leaveQueue d) {dvType = DNNInt, dvBase = Just base, dvAdd = 0})
              touch slot
          | roll < 47 -> do
              change (\d -> (leaveQueue d) {dvType = DDeleted})
              touch slot
          | roll < 63 -> do
              inserts <- (1 +) <$> below rng 2
              entries <- replicateM inserts (freshEntry pr tx)
              change $ \d ->
                let queued = asQueue d
                 in queued {dvQueue = (dvQueue queued) {qvInserted = qvInserted (dvQueue queued) ++ entries}}
              touch slot
          | roll < 74 ->
              -- A consume that finds nothing, and a peek, leave the view
              -- alone; a deleted key reads through a replacement queue, and
              -- a key of another type refuses.
              when (dvType dat `elem` [Untouched, DQueue, DDeleted]) $ do
                advance <- chance rng 80
                attempts <- (1 +) <$> below rng 3
                base <- queueBase pr a k
                let readSome :: Int -> IO ()
                    readSome 0 = pure ()
                    readSome left = do
                      now <- current
                      let probe = case dvType now of
                            DQueue -> dvQueue now
                            DDeleted -> replacementQueue now
                            _ -> freshQueue
                      (found, advanced) <- readNext base advance (concurrentReader pr tx a k) probe
                      when found $ do
                        when advance $ do
                          change (\d -> d {dvType = DQueue, dvQueue = advanced})
                          touch slot
                        readSome (left - 1)
                readSome attempts
          | otherwise -> do
              -- Setting or clearing the storage flags.
              change (\d -> d {dvExclusive = not (dvExclusive d)})
              when (dvType dat /= Untouched) (touch slot)
    | roll < 90 -> do
        from <- pickAddress rng
        to <- below rng kAddresses
        when (from /= to) $ do
          amount <- pick rng [1, 700, 2000, 30000]
          modifyIORef' viewRef $ \v ->
            v {vTransfer = M.insertWith (+) to amount (M.insertWith (+) from (negate amount) (vTransfer v))}
          touch (Slot SBalance from 0)
          touch (Slot SBalance to 0)
    | roll < 95 -> do
        a <- pickAddress rng
        what <- below rng 100
        -- The C++ assigns into a map element here, and C++17 evaluates the
        -- assigned value before the element's index.
        changed <-
          if
            | what < 70 -> do
                fill <- pick rng [0x11, 0x12, 0x13]
                slot <- below rng 3
                pure (\auth -> auth {avSigners = M.insert (fromIntegral slot) (Just fill) (avSigners auth)})
            | what < 85 -> do
                slot <- below rng 3
                pure (\auth -> auth {avSigners = M.insert (fromIntegral slot) Nothing (avSigners auth)})
            | otherwise -> do
                weight <- below rng 2
                pure (\auth -> auth {avWeight = Just (fromIntegral weight)})
        modifyIORef' viewRef (\v -> v {vAuth = M.adjust (\auth -> (changed auth) {avTouched = True}) a (vAuth v)})
        touch (Slot SAuth a 0)
    | otherwise -> do
        a <- pickAddress rng
        deployed <- M.member a . vDeployment <$> readIORef viewRef
        unless deployed $ do
          size <- pick rng [15, 15, 30]
          tag <- pick rng [1, 2]
          modifyIORef' viewRef (\v -> v {vDeployment = M.insert a (size, tag) (vDeployment v)})
          touch (Slot SDeployment a 0)

batchFor :: Proposer -> View -> Set Slot -> IO [KeyDelta]
batchFor pr view slots =
  shuffle (caseRng (prCase pr)) (catMaybes [deltaFor view slot [] | slot <- S.toAscList slots])

pushLogged :: Proposer -> Proposing -> [KeyDelta] -> String -> IO Pushed
pushLogged pr tx batch what = do
  evaluateAll <- chance (caseRng (prCase pr)) 50
  (result, why) <- push (pgTx tx) batch evaluateAll
  modifyIORef' (prPushes pr) (+ 1)
  let line = "  tx " ++ show (pgId tx) ++ " " ++ what ++ ":" ++ concat [" {" ++ describeDelta d ++ "}" | d <- batch]
  outcome <- case result of
    Accepted -> pure " -> accepted"
    Conflict -> do
      modifyIORef' (prConflicts pr) (+ 1)
      when ("balance" `isPrefixOf` why) (modifyIORef' (prUnaffordable pr) (+ 1))
      pure (" -> conflict (" ++ why ++ ")")
    Refused -> do
      modifyIORef'
        (prProblems pr)
        ( ( "the proposer's push for transaction "
              ++ show (pgId tx)
              ++ " was refused with an error an honest executor must never get: "
              ++ why
          )
            :
        )
      pure (" -> REFUSED (" ++ why ++ ")")
  logLine (prCase pr) (line ++ outcome)
  pure result

-- The batch a validator pushes for a transaction that ends with a view:
-- every delta of the view, the entries the transaction observed and did not
-- consume, and its nonce.
asValidated :: Proposer -> Proposing -> View -> IO CommittedTx
asValidated pr tx view = do
  observed <- readIORef (pgObserved tx)
  deltas <- forM allSlots $ \slot@(Slot kind a k) -> do
    uncovered <- case (kind, M.lookup (a, k) observed) of
      (SData, Just seen@(_ : _)) -> do
        let dat = vData view M.! (a, k)
            consumed = if dvType dat == DQueue then length (qvConcurrentConsumed (dvQueue dat)) else 0
        assertBool "the view consumed no more than was observed" (consumed <= length seen)
        -- The executor fails the transaction in this case, so a proposer
        -- must not have been able to commit it: observing a concurrent entry
        -- means the key's lock is a finalized queue, which refuses every
        -- other type.
        when (dvType dat /= Untouched && dvType dat /= DQueue) $
          modifyIORef'
            (prProblems pr)
            ( ( "the proposer committed transaction "
                  ++ show (pgId tx)
                  ++ " with a non-queue delta on data "
                  ++ show a
                  ++ "."
                  ++ show k
                  ++ ", where it had observed concurrent queue entries"
              )
                :
            )
        pure (drop consumed seen)
      _ -> pure []
    pure (deltaFor view slot uncovered)
  pure
    CommittedTx
      { ctId = pgId tx
      , ctBatch = catMaybes deltas ++ [nonceDelta (pgNonce tx)]
      , ctTransferred = [M.findWithDefault 0 a (vTransfer view) | a <- [0 .. kAddresses - 1]]
      }

step :: Proposer -> Proposing -> IO ()
step pr tx = do
  let c = prCase pr
      rng = caseRng c
      setState = writeIORef (pgState tx)
      abortTx = Tx.abort (pgTx tx) >> setState Aborted
  state <- readIORef (pgState tx)
  if state == RootPushed
    then
      Tx.commit (pgTx tx) >>= \case
        Left e ->
          modifyIORef'
            (prProblems pr)
            (("commit of transaction " ++ show (pgId tx) ++ " failed: " ++ hogDbMessage e) :)
        Right () -> do
          logLine c ("  tx " ++ show (pgId tx) ++ " commits")
          views <- readIORef (pgViews tx)
          committed <- asValidated pr tx (head views)
          modifyIORef' (prCommitted pr) (committed :)
          setState Committed
    else do
      roll <- below rng 100
      views <- readIORef (pgViews tx)
      let depth = length views - 1
      childFramesLeft <- readIORef (pgChildFramesLeft tx)
      if
        | childFramesLeft > 0 && roll < 60 -> do
            -- A child frame finishes and pushes what it changed.
            writeIORef (pgChildFramesLeft tx) (childFramesLeft - 1)
            viewRef <- newIORef (head views)
            touchedRef <- newIORef S.empty
            operations <- (1 +) <$> below rng 3
            forM_ [1 .. operations] $ \_ -> operate pr tx viewRef touchedRef
            view <- readIORef viewRef
            batch <- batchFor pr view =<< readIORef touchedRef
            pushed <- pushLogged pr tx batch "frame"
            when (pushed == Accepted) (writeIORef (pgViews tx) (view : views))
        | depth > 0 && roll < 70 -> do
            -- A frame fails after children of it pushed.
            popped <- (1 +) <$> below rng depth
            Tx.rollbackToSavepoint (pgTx tx) (depth - popped)
            writeIORef (pgViews tx) (drop popped views)
            logLine c ("  tx " ++ show (pgId tx) ++ " pops " ++ show popped)
        | otherwise -> do
            ending <- below rng 100
            let nonce = nonceDelta (pgNonce tx)
            if
              | ending < 12 -> do
                  abortTx
                  logLine c ("  tx " ++ show (pgId tx) ++ " aborts")
              | ending < 24 -> do
                  -- The root frame reverts: the body is discarded and only
                  -- the nonce is committed.
                  Tx.rollbackToSavepoint (pgTx tx) 0
                  writeIORef (pgViews tx) [last views]
                  pushed <- pushLogged pr tx [nonce] "discards its body and pushes"
                  if pushed == Accepted then setState RootPushed else abortTx
              | otherwise -> do
                  -- The root frame finishes: it pushes every delta of the
                  -- transaction again, with whatever it changed itself, and
                  -- the nonce.
                  viewRef <- newIORef (head views)
                  touchedRef <- newIORef S.empty
                  operations <- (+ (if depth == 0 then 1 else 0)) <$> below rng 3
                  forM_ [1 .. operations] $ \_ -> operate pr tx viewRef touchedRef
                  view <- readIORef viewRef
                  batch <- batchFor pr view (S.fromList allSlots)
                  pushed <- pushLogged pr tx (batch ++ [nonce]) "root"
                  if pushed == Accepted
                    then writeIORef (pgViews tx) (view : views) >> setState RootPushed
                    else abortTx

--------------------------------------------------------------------------------
-- A validator.

-- Replays a proposed block on a chain, taking the lock and commit steps of
-- its transactions in a random order.  Returns what went wrong.
validate :: Submit -> Case -> Chain -> BlockHeight -> ProposedBlock -> IO [String]
validate submit c chain height proposed = do
  let rng = caseRng c
      committed = pbCommitted proposed
  opened <- openOn submit chain height BlockExecutionMode'kBlockExecutionModeValidation
  steps <- shuffle rng (concatMap (\i -> [i, i]) [0 .. length committed - 1])
  order <- newIORef ""
  started <- newIORef M.empty
  transferred <- newIORef nothingTransferred
  let go [] = do
        problems <- finish opened =<< readIORef transferred
        tip <- readIORef (chainTip chain)
        taken <- readIORef order
        logLine c ("  validator:" ++ taken ++ ", state " ++ digest tip)
        pure $
          if null problems && tip /= pbHash proposed
            then ["a validator reached a different state than the proposer"]
            else problems
      go (i : rest) = do
        let tx = committed !! i
            stop problem = do
              taken <- readIORef order
              logLine c ("  validator:" ++ taken)
              pure [problem]
        (M.lookup i <$> readIORef started) >>= \case
          Nothing -> do
            modifyIORef' order (++ " lock" ++ show (ctId tx))
            invoke <- Tx.newInvokeTx (obTx opened)
            modifyIORef' started (M.insert i invoke)
            batch <- shuffle rng (ctBatch tx) >>= mapM (shuffleConsumed rng)
            (pushed, why) <- push invoke batch False
            if pushed /= Accepted
              then
                stop
                  ( "a validator could not take the locks of transaction "
                      ++ show (ctId tx)
                      ++ ", which the proposer committed: "
                      ++ why
                  )
              else go rest
          Just invoke -> do
            modifyIORef' order (++ " commit" ++ show (ctId tx))
            Tx.commit invoke >>= \case
              Left e -> stop ("a validator could not commit transaction " ++ show (ctId tx) ++ ": " ++ hogDbMessage e)
              Right () -> do
                modifyIORef' transferred (zipWith (+) (ctTransferred tx))
                go rest
  go steps

-- A validator consumes the current block's entries in its own order.
shuffleConsumed :: Rng -> KeyDelta -> IO KeyDelta
shuffleConsumed rng d
  | kdKind d /= KQueue = pure d
  | otherwise = case (kdQueue d).consume of
      RetrocausalQueueConsume'kRcqConsume consumed -> do
        current <- shuffle rng (V.toList consumed.current_block_consumed)
        pure (withConsume (RetrocausalQueueConsume'kRcqConsume (set @"current_block_consumed" (V.fromList current) consumed)))
      RetrocausalQueueConsume'kRcqReplaceConsume consumed -> do
        current <- shuffle rng (V.toList consumed)
        pure (withConsume (RetrocausalQueueConsume'kRcqReplaceConsume (V.fromList current)))
      _ -> pure d
  where
    withConsume consumed = d {kdQueue = set @"consume" consumed (kdQueue d)}

--------------------------------------------------------------------------------
-- Deltas for the scripted blocks.

bytesAt :: Int -> Int -> Int -> KeyDelta
bytesAt a k len = (keyDelta KBytes a k) {kdLength = len, kdFill = 0x17}

deletionAt :: Int -> Int -> KeyDelta
deletionAt = keyDelta KDelete

queueAt :: Int -> Int -> (RetrocausalQueueDelta -> RetrocausalQueueDelta) -> KeyDelta
queueAt a k change = (keyDelta KQueue a k) {kdQueue = change noQueueDelta}

-- A queue delta that appends one single-byte entry per tag.
insertAt :: Int -> Int -> [Word8] -> KeyDelta
insertAt a k tags =
  queueAt a k (set @"insert" RetrocausalQueueInsertDelta {added_entries = V.fromList (map BS.singleton tags)})

-- A queue delta that only says the transaction consumes, taking the given
-- entries of the current block.
consumeAt :: Int -> Int -> [QueueEntry] -> KeyDelta
consumeAt a k taken =
  queueAt a k $
    set
      @"consume"
      ( RetrocausalQueueConsume'kRcqConsume
          RetrocausalQueueConsumeDelta
            { past_block_consume =
                RetrocausalQueuePastBlockConsumeDelta
                  { max_fully_consumed_block_number = 0
                  , partial_consumed_number = 0
                  }
            , current_block_consumed = V.fromList taken
            }
      )

observationAt :: Int -> Int -> QueueEntry -> KeyDelta
observationAt a k seen = queueAt a k (set @"observed_concurrent_entries" (V.singleton seen))

-- A replay nonce charged to address 0, which can always pay for it.
nonceAt :: Word64 -> KeyDelta
nonceAt nonce = (keyDelta KUniquifier 0 0) {kdExpiry = fromIntegral kFirstHeight + 1, kdNonce = nonce}

-- The entry at the head of the current block's part of a queue, if the
-- database serves one: what a transaction that peeks at the queue is handed,
-- for a queue with nothing stored.
concurrentHead :: OpenBlock -> Int -> Int -> IO (Maybe QueueEntry)
concurrentHead b a k = expectOk "concurrent head" (BlockTx.getConcurrentRcqEntry (obTx b) (dataKey a k) 0)

-- Address 1 holds a balance and, at its first key, a 40-byte bytestring for
-- which it paid 12400.
bytestringWhoseOwnerHolds :: Integer -> Genesis
bytestringWhoseOwnerHolds balance =
  defaultGenesis
    { gBalance = M.insert 1 balance (gBalance defaultGenesis)
    , gItems = M.singleton (1, 0) (StoredBytes 40)
    }

proposal, validation :: BlockExecutionMode
proposal = BlockExecutionMode'kBlockExecutionModeProposal
validation = BlockExecutionMode'kBlockExecutionModeValidation

-- Runs a transaction that pushes a batch once and commits.  It has to be
-- accepted.
commitOne :: HasCallStack => OpenBlock -> [KeyDelta] -> Assertion
commitOne b batch = do
  tx <- Tx.newInvokeTx (obTx b)
  (pushed, why) <- push tx batch False
  assertEqual why Accepted pushed
  expectOk "commit" (Tx.commit tx)

expectSound :: HasCallStack => [String] -> Assertion
expectSound problems = assertBool (intercalate "; " problems) (null problems)

-- Replays batches on a fresh chain the way a validator does: one transaction
-- each, in order, pushed whole and then committed.  Every push has to be
-- accepted, and the block has to end in the proposed state.
expectReplayable :: HasCallStack => Submit -> Genesis -> [[KeyDelta]] -> StorageLongHash -> Assertion
expectReplayable submit genesis batches proposed = withChain genesis $ \chain -> do
  b <- openOn submit chain kFirstHeight validation
  forM_ (zip [0 :: Int ..] batches) $ \(i, batch) -> do
    tx <- Tx.newInvokeTx (obTx b)
    (pushed, why) <- push tx batch False
    assertEqual
      ("a validator cannot take the locks of transaction " ++ show i ++ ", which the proposer committed: " ++ why)
      Accepted
      pushed
    expectOk "commit" (Tx.commit tx)
  expectSound =<< finish b nothingTransferred
  tip <- readIORef (chainTip chain)
  assertEqual "the validator reached a different state than the proposer" (digest proposed) (digest tip)

-- Runs one transaction that a proposer executes as two pushes: one for a
-- frame that finished, and then one for the root frame, which carries the
-- transaction's final deltas.  A validator executes the same transaction as
-- the root push alone.
--
-- Whatever the proposer decides, a validator has to be able to follow:
--
--   * a push refused for anything but a conflict fails the test, because
--     these are the pushes of an honest executor;
--   * if the root push conflicts, the proposer leaves the transaction out of
--     its block, and there is nothing to replay;
--   * otherwise a validator has to accept the root push and reach the
--     proposer's state.
--
-- Returns whether the proposer committed the transaction.
runTwoPushes :: HasCallStack => Submit -> Genesis -> [KeyDelta] -> [KeyDelta] -> IO Bool
runTwoPushes submit genesis child rootDeltas = do
  let root = rootDeltas ++ [nonceAt 1]
  (committed, tip) <- withChain genesis $ \chain -> do
    b <- openOn submit chain kFirstHeight proposal
    tx <- Tx.newInvokeTx (obTx b)
    (first, whyFirst) <- push tx child False
    assertEqual whyFirst Accepted first
    (pushed, why) <- push tx root False
    when (pushed == Refused) $
      assertFailure
        ("the proposer's root push was refused with an error an honest executor must never get: " ++ why)
    if pushed == Accepted then expectOk "commit" (Tx.commit tx) else Tx.abort tx
    expectSound =<< finish b nothingTransferred
    tip <- readIORef (chainTip chain)
    pure (pushed == Accepted, tip)
  when committed (expectReplayable submit genesis [root] tip)
  pure committed

-- One transaction inserts an entry into a queue and commits.  A second then
-- reads the head of that queue without consuming it, changes nothing, and
-- commits its nonce.  A proposer sends the database nothing about the read.
-- A validator lists the entry the proposer's execution was handed in an
-- observation-only queue delta, which takes the queue's lock.
runInsertThenPeek :: HasCallStack => Submit -> Bool -> Assertion
runInsertThenPeek submit exclusive = do
  let genesis = defaultGenesis
      inserted = (insertAt 1 0 [0xd4]) {kdExclusive = exclusive}
  (seen, tip) <- withChain genesis $ \chain -> do
    b <- openOn submit chain kFirstHeight proposal
    commitOne b [inserted, nonceAt 1]
    seen <- concurrentHead b 1 0
    commitOne b [nonceAt 2]
    expectSound =<< finish b nothingTransferred
    tip <- readIORef (chainTip chain)
    pure (seen, tip)
  let reader = [observationAt 1 0 entry | Just entry <- [seen]] ++ [nonceAt 2]
  expectReplayable submit genesis [[inserted, nonceAt 1], reader] tip

scripted :: TestTree
scripted =
  testGroup
    "BlockReplayTest"
    [ --
      -- What a queue change reserves.
      --
      -- A transaction deletes the bytestring at a key in a frame that pushes
      -- (the child of a TryInvoke), and its root frame then inserts into a
      -- queue at that key.  The key's owner holds 5000; the bytestring is
      -- priced 12400 and the queue that replaces it 12008, so the
      -- transaction ends up refunding its owner 392.
      --
      -- In the proposer, the root push finds the transaction's own deletion
      -- at the key.  A change of another type narrows to an exclusive one,
      -- and an exclusive lock reserves a queue's price net of the item it
      -- replaces: max(12008 - 12400, 0) = 0.  A validator pushes the insert
      -- alone, and whatever it reserves it has to admit the transaction too.
      testCase "QueueInsertAfterADeletionAnEarlierFramePushed" $ withCommitWorker $ \submit ->
        void' (runTwoPushes submit (bytestringWhoseOwnerHolds 5000) [deletionAt 1 0] [insertAt 1 0 [0xa1]])
    , -- The same after any other change of type: here the earlier frame
      -- overwrote the bytestring with a shorter one.
      testCase "QueueInsertAfterABytestringAnEarlierFramePushed" $ withCommitWorker $ \submit ->
        void' (runTwoPushes submit (bytestringWhoseOwnerHolds 5000) [bytesAt 1 0 1] [insertAt 1 0 [0xa1]])
    , -- The same without a change of type.  The earlier frame pushed the
      -- insert with the ExclusiveLock storage flag set, and the transaction
      -- cleared the flag before its root frame pushed.  A change that follows
      -- an exclusive one stays exclusive, though not permanently so (#3006),
      -- and the validator, which sees only the unflagged push, takes the
      -- shared lock.
      testCase "QueueInsertPushedWithTheExclusiveFlagAndThenWithout" $ withCommitWorker $ \submit ->
        void'
          ( runTwoPushes
              submit
              (bytestringWhoseOwnerHolds 5000)
              [(insertAt 1 0 [0xa1]) {kdExclusive = True}]
              [insertAt 1 0 [0xa1]]
          )
    , -- Control: an owner that can cover either reservation.  Both sides
      -- commit and charge the same.
      testCase "QueueInsertAfterADeletionAnEarlierFramePushedRichOwner" $ withCommitWorker $ \submit -> do
        committed <- runTwoPushes submit (bytestringWhoseOwnerHolds kBalanceAtStart) [deletionAt 1 0] [insertAt 1 0 [0xa1]]
        assertBool "the proposer committed" committed
    , --
      -- What a later push of a queue may drop.
      --
      -- A frame inserts an entry into a queue and consumes it again.  What
      -- it pushes has no entry left to add and says only that the
      -- transaction consumes.  The transaction then deletes the key and
      -- inserts into it again.  That starts a fresh queue, which has
      -- consumed nothing, so the root push carries an insert and no consume.
      testCase "QueueRecreatedAfterAFrameConsumedItsOwnInsert" $ withCommitWorker $ \submit -> do
        committed <- runTwoPushes submit defaultGenesis [consumeAt 1 0 []] [insertAt 1 0 [0xc3]]
        assertBool "the proposer committed" committed
    , --
      -- Who may read a queue that is locked exclusively.
      --
      -- A transaction that inserts into a queue with the ExclusiveLock
      -- storage flag set leaves the key permanently exclusive, which refuses
      -- every later request for the key.  A proposer's transaction that
      -- reads the entry and writes nothing commits: it never asks for the
      -- key.  A validator has to ask, to have the observation checked.
      testCase "EntryInsertedUnderAnExclusiveLockPeekedAtByAnother" $ withCommitWorker $ \submit ->
        runInsertThenPeek submit True
    , -- Control: without the flag the observation shares the queue's lock.
      testCase "EntryInsertedWithoutAnExclusiveLockPeekedAtByAnother" $ withCommitWorker $ \submit ->
        runInsertThenPeek submit False
    , -- The same read by a transaction that consumes the entry in a TryInvoke
      -- child.  The child's push asks for the queue and conflicts, so the
      -- child fails and the transaction goes on without the consume.  What
      -- it read is recorded for the transaction, not for the frame, so the
      -- validator's push still lists it.
      testCase "EntryInsertedUnderAnExclusiveLockConsumedByAFailedFrame" $ withCommitWorker $ \submit -> do
        let genesis = defaultGenesis
            inserted = (insertAt 1 0 [0xd4]) {kdExclusive = True}
        (seen, tip) <- withChain genesis $ \chain -> do
          b <- openOn submit chain kFirstHeight proposal
          commitOne b [inserted, nonceAt 1]
          seen <- concurrentHead b 1 0
          tx <- Tx.newInvokeTx (obTx b)
          forM_ seen $ \entry -> do
            (pushed, why) <- push tx [consumeAt 1 0 [entry]] False
            assertEqual why Conflict pushed
          (pushed, why) <- push tx [nonceAt 2] False
          assertEqual why Accepted pushed
          expectOk "commit" (Tx.commit tx)
          expectSound =<< finish b nothingTransferred
          tip <- readIORef (chainTip chain)
          pure (seen, tip)
        let reader = [observationAt 1 0 entry | Just entry <- [seen]] ++ [nonceAt 2]
        expectReplayable submit genesis [[inserted, nonceAt 1], reader] tip
    ]
  where
    void' :: IO Bool -> Assertion
    void' act = act >> pure ()

--------------------------------------------------------------------------------
-- Generated blocks.

data Totals = Totals
  { tBlocks :: Int
  , tTransactions :: Int
  , tCommitted :: Int
  , tPushes :: Int
  , tConflicts :: Int
  , tUnaffordable :: Int
  }
  deriving (Eq, Show)

describeTotals :: Totals -> String
describeTotals t =
  show (tBlocks t)
    ++ " blocks, "
    ++ show (tTransactions t)
    ++ " transactions, "
    ++ show (tCommitted t)
    ++ " committed; "
    ++ show (tPushes t)
    ++ " pushes, "
    ++ show (tConflicts t)
    ++ " conflicts, "
    ++ show (tUnaffordable t)
    ++ " of them for a balance too small"

-- Runs the case a seed generates.  Returns its failure report, if it failed.
runCase :: Submit -> Word64 -> Shape -> IORef Totals -> IO (Maybe String)
runCase submit seed shape totals = do
  rng <- newRng seed
  genesis <- randomGenesis rng shape
  c <- Case rng shape <$> newIORef [] <*> newIORef 1 <*> newIORef [describeGenesis genesis]
  let failed problems = do
        steps <- reverse <$> readIORef (caseLog c)
        pure . Just $
          "seed " ++ show seed ++ ":" ++ concatMap ("\n  " ++) problems ++ "\nsteps:" ++ concatMap ("\n" ++) steps
      blocks _ _ [] = pure Nothing
      blocks proposerChain validatorChains (b : rest) = do
        let height = kFirstHeight + fromIntegral b
        logLine c ("block at height " ++ show height)
        (proposed, problems) <- propose submit c proposerChain height
        if not (null problems)
          then failed problems
          else do
            modifyIORef' totals $ \t ->
              t
                { tBlocks = tBlocks t + 1
                , tTransactions = tTransactions t + pbTransactions proposed
                , tCommitted = tCommitted t + length (pbCommitted proposed)
                , tPushes = tPushes t + pbPushes proposed
                , tConflicts = tConflicts t + pbConflicts proposed
                , tUnaffordable = tUnaffordable t + pbUnaffordable proposed
                }
            let validators [] = blocks proposerChain validatorChains rest
                validators (chain : more) =
                  validate submit c chain height proposed >>= \case
                    [] -> validators more
                    found -> failed found
            validators validatorChains
      withChains :: Int -> ([Chain] -> IO a) -> IO a
      withChains 0 act = act []
      withChains n act = withChain genesis $ \chain -> withChains (n - 1) (act . (chain :))
  withChain genesis $ \proposerChain ->
    withChains (shValidators shape) $ \validatorChains ->
      blocks proposerChain validatorChains [0 .. shBlocks shape - 1]

kCasesPerBatch :: Int
kCasesPerBatch = 20

-- Runs a batch of cases: by default kCasesPerBatch of them, with the seeds
-- batch * 1,000,000 and up.  HOGD_RANDOM_BLOCK_CASES sets another count and
-- HOGD_RANDOM_BLOCK_FIRST_SEED moves the first seed up by that much, to
-- search further from the command line.  A failure reports its seed and
-- every step of the case; three failures end the batch.
--
-- The totals of the default batch are those the C++ test prints for it.
-- Returns the totals, which the C++ test prints, for the test's report.
runBatch :: Shape -> Word64 -> Totals -> IO String
runBatch shape batch expected = withCommitWorker $ \submit -> do
  casesOverride <- fmap read <$> lookupEnv "HOGD_RANDOM_BLOCK_CASES"
  seedOverride <- fmap read <$> lookupEnv "HOGD_RANDOM_BLOCK_FIRST_SEED"
  let cases = fromMaybe kCasesPerBatch casesOverride
      firstSeed = batch * 1000000 + fromMaybe 0 seedOverride
  totals <- newIORef (Totals 0 0 0 0 0 0)
  let go failures [] = pure failures
      go failures (seed : rest)
        | length failures >= 3 = pure failures
        | otherwise =
            runCase submit seed shape totals >>= \case
              Nothing -> go failures rest
              Just report -> go (failures ++ [report]) rest
  failures <- go [] (take cases [firstSeed ..])
  reached <- readIORef totals
  unless (null failures) $
    assertFailure (intercalate "\n\n" failures ++ "\n" ++ describeTotals reached)
  when (casesOverride == Nothing && seedOverride == Nothing) $
    assertEqual "the batch ran as the C++ batch with the same seeds runs" (describeTotals expected) (describeTotals reached)
  pure (describeTotals reached)

random :: TestTree
random =
  testGroup
    "RandomBlockReplayTest"
    [ -- Each instance runs a batch of cases, so that a failure names its
      -- batch.
      testGroup
        "ValidatorsReachTheProposersState"
        [ testCaseInfo (show batch) (runBatch defaultShape batch expected)
        | (batch, expected) <-
            zip
              [0 ..]
              [ Totals 60 221 114 339 125 33
              , Totals 60 201 100 346 131 41
              , Totals 60 207 115 327 109 33
              , Totals 60 218 113 340 123 35
              ]
        ]
    , -- The same with owners that cannot pay for much: what a transaction has
      -- to reserve then decides whether it is admitted.
      testGroup
        "ValidatorsReachTheProposersStateWithPoorOwners"
        [ testCaseInfo (show batch) (runBatch defaultShape {shPoorOwners = True} batch expected)
        | (batch, expected) <-
            zip
              [0 ..]
              [ Totals 60 204 103 352 161 81
              , Totals 60 208 86 326 158 76
              , Totals 60 224 96 343 153 70
              , Totals 60 210 107 319 139 54
              ]
        ]
    ]

tests :: TestTree
tests = testGroup "BlockReplay" [scripted, random]
