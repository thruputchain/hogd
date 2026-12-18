-- | Pending modifications to database items (@hog_db/item_change.h@).
--
-- An 'ItemChange' has two parts: a /reservation/, which decides what
-- conflicts with other transactions' changes, and the /change/ itself, which
-- becomes the item's value if the transaction commits.  A subtransaction's
-- reservation must be at least as restrictive as its parent's for the same
-- item -- otherwise rolling the subtransaction back could fail on a lock
-- another transaction took meanwhile -- so the reservation may be wider than
-- the change.  'narrow' combines a new change with the reservation of the
-- one it replaces.
module Hogdb.ItemChange
  ( -- * Nonnegative integers
    NNInt128
  , mkNNInt128
  , nnBase
  , nnDelta
  , nnPlus
  , nnMinus
  , nnValue
  , narrowNNInt128
    -- * Balances
  , Balance
  , mkBalance
  , balanceDelta
  , balancePlus
  , balanceMinus
  , narrowBalance
    -- * Contracts
  , DeployedContractData (..)
  , NewContractData (..)
    -- * Auth data
  , AuthDataItem
  , authDataItem
  , authDataItemForMissingRow
  , setNewPk
  , setNewRequiredWeight
  , authBase
  , authRowExists
  , authPkChanges
  , authRequiredWeightChange
  , authWritesRow
  , authCountActiveKeys
  , authIntroducesDuplicateSigner
  , narrowAuthDataItem
    -- * Replay cache
  , ReplayCacheIt (..)
    -- * Outboxes
  , OutboxIt (..)
    -- * Retrocausal queues
  , RetrocausalQueueIt
  , mkRetrocausalQueueIt
  , rcqDelta
  , rcqMaxInsertCount
  , rcqHoldsConsumerSlot
  , rcqIsReplace
  , rcqConsume
  , rcqCurrentBlockConsumed
  , rcqConsumedPastEntries
  , setRcqConsumedPastEntries
  , narrowRetrocausalQueueIt
    -- * Item changes
  , ItemChange
  , Payload (..)
  , changePayload
    -- ** Construction
  , nnint128Change
  , balanceChange
  , bytesChange
  , deletionChange
  , deployContractChange
  , newContractChange
  , authDataChange
  , replayCacheChange
  , outboxChange
  , retrocausalQueueChange
  , fromNNInt128
  , fromBalance
  , fromRetrocausalQueue
  , setPermanentExclusive
    -- ** Queries
  , isExclusive
  , isPermanentExclusive
  , isNNInt128
  , isBalance
  , isBytes
  , isDeletion
  , isDeployContract
  , isCreateContract
  , isAuthData
  , isReplayCache
  , isOutbox
  , isRetrocausalQueue
  , toNNInt128
  , toBytes
  , toBalance
  , asNNInt128
  , asBalance
  , asBytes
  , asDeletion
  , asDeployedContract
  , asNewContract
  , asAuthData
  , asReplayCache
  , asOutbox
  , asRetrocausalQueue
    -- ** Narrowing
  , narrow
  ) where

import Data.IORef
import Data.Maybe (isJust)
import Data.Vector qualified as V
import Hogd.Base.Bytes (encodeHex)
import Hogd.Base.Int128
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.Status

--------------------------------------------------------------------------------
-- NNInt128

-- | A change to a nonnegative integer: set it to @base@ and add @delta@.
-- Two such changes commute when their bases agree and the item can neither
-- go negative nor overflow whichever of them commit; @plus@ and @minus@ are
-- the bounds the reservation holds for that (the largest positive and the
-- most negative total this transaction has asked for).
data NNInt128 = NNInt128
  { nnBase :: !Int128
  , nnDelta :: !Int128
  , nnPlus :: !Int128
  , nnMinus :: !Int128
  }
  deriving (Eq)

instance Show NNInt128 where
  show n =
    "NNInt128{base="
      ++ show (nnBase n)
      ++ ", delta="
      ++ show (nnDelta n)
      ++ ", plus="
      ++ show (nnPlus n)
      ++ ", minus="
      ++ show (nnMinus n)
      ++ "}"

mkNNInt128 :: Int128 -> Int128 -> NNInt128
mkNNInt128 base delta
  | delta > 0 = NNInt128 base delta delta 0
  | otherwise = NNInt128 base delta 0 delta

-- | The item's value if this change commits alone.
nnValue :: NNInt128 -> Int128
nnValue n = nnBase n + nnDelta n

-- | Widen the new change's bounds to cover the existing one's.  'Nothing'
-- when the two cannot share a reservation (different bases, or the combined
-- bounds could take the item negative or overflow it).
narrowNNInt128 :: NNInt128 -> NNInt128 -> Maybe NNInt128
narrowNNInt128 new old
  | nnBase new /= nnBase old = Nothing
  | nnBase new + minus < 0 = Nothing
  | snd (overflowingAdd (nnBase new) plus) = Nothing
  | otherwise = Just new {nnPlus = plus, nnMinus = minus}
  where
    plus = max (nnPlus new) (nnPlus old)
    minus = min (nnMinus new) (nnMinus old)

--------------------------------------------------------------------------------
-- Balance

-- | A change to an address's native-token balance.  Like 'NNInt128' but
-- with no base: a balance is only ever added to or subtracted from.
data Balance = Balance
  { balanceDelta :: !Int128
  , balancePlus :: !Int128
  , balanceMinus :: !Int128
  }
  deriving (Eq)

instance Show Balance where
  show b =
    "Balance{delta="
      ++ show (balanceDelta b)
      ++ ", plus="
      ++ show (balancePlus b)
      ++ ", minus="
      ++ show (balanceMinus b)
      ++ "}"

mkBalance :: Int128 -> Balance
mkBalance delta
  | delta < 0 = Balance delta 0 delta
  | otherwise = Balance delta delta 0

-- | Balances always share a reservation: there is no base to disagree on.
narrowBalance :: Balance -> Balance -> Balance
narrowBalance new old =
  new
    { balancePlus = max (balancePlus new) (balancePlus old)
    , balanceMinus = min (balanceMinus new) (balanceMinus old)
    }

--------------------------------------------------------------------------------
-- Contracts

-- | Deploy the contract with this hash at an address.
newtype DeployedContractData = DeployedContractData {deployedContractHash :: DeployedContractHash}
  deriving (Eq, Show)

-- | Store new contract code.
newtype NewContractData = NewContractData {newContract :: Contract}
  deriving (Eq, Show)

--------------------------------------------------------------------------------
-- Auth data

-- | A change to an address's signers: per slot, a key to register or a
-- clear, and optionally a new required weight, all relative to the row the
-- change was made against.
data AuthDataItem = AuthDataItem
  { authPkChanges :: !(Vector (Maybe PublicKeyConfigOpt))
    -- ^ One entry per signer slot: 'Nothing' leaves the slot alone,
    -- @Just Nothing@ clears it, @Just (Just k)@ registers @k@.
  , authRequiredWeightChange :: !(Maybe Weight)
  , authBase :: !AddressAuthData
  , authRowExists :: !Bool
  }
  deriving (Eq)

instance Show AuthDataItem where
  show a =
    "AuthDataItem{"
      ++ concat
        [ "{index:" ++ show i ++ ", pk:" ++ show pk ++ "}"
        | (i, Just pk) <- zip [0 :: Int ..] (V.toList (authPkChanges a))
        ]
      ++ "}"

-- | A change to an address whose committed row is the given one.
authDataItem :: AddressAuthData -> AuthDataItem
authDataItem base =
  AuthDataItem
    { authPkChanges = V.replicate kMaxSigners Nothing
    , authRequiredWeightChange = Nothing
    , authBase = base
    , authRowExists = True
    }

-- | A change to an address with no committed row.  The row it creates
-- requires the default weight unless the change writes one, and is created
-- only if the change registers a key or writes a threshold.
authDataItemForMissingRow :: AuthDataItem
authDataItemForMissingRow =
  ( authDataItem
      AddressAuthData
        { public_keys = V.replicate kMaxSigners Nothing
        , required_weight = kDefaultNewAddressRequiredWeight
        , last_written_height = 0
        }
  )
    { authRowExists = False
    }

-- | Register (or, with 'Nothing', clear) the key in a signer slot.  The
-- caller has checked the slot against @kMaxSigners@.
setNewPk :: Word32 -> PublicKeyConfigOpt -> AuthDataItem -> AuthDataItem
setNewPk keyId pk a
  | keyId >= kMaxSigners = panic ("signer slot " ++ show keyId ++ " out of range")
  | otherwise = a {authPkChanges = authPkChanges a V.// [(fromIntegral keyId, Just pk)]}

setNewRequiredWeight :: Weight -> AuthDataItem -> AuthDataItem
setNewRequiredWeight w a = a {authRequiredWeightChange = Just w}

-- | Whether committing this change leaves a row to write.
authWritesRow :: AuthDataItem -> Bool
authWritesRow a =
  authRowExists a
    || isJust (authRequiredWeightChange a)
    || V.any (\c -> case c of Just (Just _) -> True; _ -> False) (authPkChanges a)

-- The key a slot holds once the change is applied.
effectiveKey :: AuthDataItem -> Int -> PublicKeyConfigOpt
effectiveKey a slot = case authPkChanges a V.! slot of
  Just change -> change
  Nothing -> (authBase a).public_keys V.! slot

authCountActiveKeys :: AuthDataItem -> Int
authCountActiveKeys a = length [() | slot <- [0 .. kMaxSigners - 1], isJust (effectiveKey a slot)]

-- | Whether this change registers a key in one slot while another slot of
-- the table it produces holds the same key.  Such a table would count one
-- key's weight twice, so every reservation path refuses it.  Only slots the
-- change sets are checked: a duplicate already committed does not block
-- changes that leave it alone, and a change that clears one copy while
-- keeping the other is a move, not a duplicate.
authIntroducesDuplicateSigner :: AuthDataItem -> Bool
authIntroducesDuplicateSigner a =
  or
    [ held.key == registered.key
    | slot <- [0 .. kMaxSigners - 1]
    , isJust (authPkChanges a V.! slot)
    , Just (registered :: PublicKeyConfig) <- [effectiveKey a slot]
    , other <- [0 .. kMaxSigners - 1]
    , other /= slot
    , Just (held :: PublicKeyConfig) <- [effectiveKey a other]
    ]

-- | Two auth changes of one transaction must have been made against the
-- same row; if not, a sibling block committed in between.
narrowAuthDataItem :: AuthDataItem -> AuthDataItem -> HogDbStatus Bool
narrowAuthDataItem new old
  | authRowExists new /= authRowExists old || authBase new /= authBase old = Left EStaleBlock
  | otherwise = Right True

--------------------------------------------------------------------------------
-- Replay cache

-- | Consume a transaction's uniquifier: add it to its address's replay
-- cache, failing if it is already there.
newtype ReplayCacheIt = ReplayCacheIt {replayAddition :: Uniquifier}
  deriving (Eq, Show)

--------------------------------------------------------------------------------
-- Outboxes

-- | How many times one transaction has inserted into one contract's
-- outbound queue, counting every insert it has not discarded.
newtype OutboxIt = OutboxIt {outboxMessageCount :: Word64}
  deriving (Eq)

instance Show OutboxIt where
  show o = "OutboxIt{messages: " ++ show (outboxMessageCount o) ++ "}"

--------------------------------------------------------------------------------
-- Retrocausal queues

-- | A transaction's cumulative delta to a retrocausal queue.
--
-- The consumed-past-entries count mirrors a @mutable@ member of the C++
-- class: the number of entries the delta consumes from blocks before this
-- one.  It depends on the sizes of stored queue blocks, so admission
-- ("Hogdb.ItemLock.RetrocausalQueue") computes it and commit reads it back
-- without touching the database again.  It lives in an 'IORef', so copies of
-- a value share the cell where C++ copies would each carry their own.  That
-- is sound: the count is a function of the delta (which copies share) and
-- of the committed queue, and admission recomputes it every time a change
-- that consumes becomes a transaction's current reservation -- including
-- the re-admission a rollback performs -- before any commit can read it.
data RetrocausalQueueIt = RetrocausalQueueIt
  { rcqDelta :: !RetrocausalQueueDelta
  , rcqMaxInsertCount :: !Int
    -- ^ The high-water mark of inserts across this transaction's
    -- subtransactions.  The executor prunes self-consumed entries from the
    -- front of the insert list, so the list can shrink; the lock's block
    -- space reservation follows the peak.
  , rcqHoldsConsumerSlot :: !Bool
    -- ^ Set once this change or an earlier narrowed one consumed.  The lock
    -- keeps the single consumer slot while it is set, so that a rollback
    -- never has to win the slot back.
  , rcqConsumedPastRef :: !(IORef Word64)
  }

instance Show RetrocausalQueueIt where
  show r = "RetrocausalQueueIt{delta: " ++ show (rcqDelta r) ++ "}"

mkRetrocausalQueueIt :: RetrocausalQueueDelta -> IO RetrocausalQueueIt
mkRetrocausalQueueIt delta = do
  ref <- newIORef 0
  pure
    RetrocausalQueueIt
      { rcqDelta = delta
      , rcqMaxInsertCount = V.length delta.insert.added_entries
      , rcqHoldsConsumerSlot = case delta.consume of
          RetrocausalQueueConsume'kRcqConsume _ -> True
          RetrocausalQueueConsume'kRcqReplaceConsume _ -> True
          _ -> False
      , rcqConsumedPastRef = ref
      }

rcqConsumedPastEntries :: RetrocausalQueueIt -> IO Word64
rcqConsumedPastEntries = readIORef . rcqConsumedPastRef

setRcqConsumedPastEntries :: RetrocausalQueueIt -> Word64 -> IO ()
setRcqConsumedPastEntries = writeIORef . rcqConsumedPastRef

-- | Whether the transaction deleted or overwrote the key first, leaving the
-- database to consume the committed queue.
rcqIsReplace :: RetrocausalQueueIt -> Bool
rcqIsReplace r = case (rcqDelta r).consume of
  RetrocausalQueueConsume'kRcqReplace -> True
  RetrocausalQueueConsume'kRcqReplaceConsume _ -> True
  _ -> False

-- | The explicit consume, if the delta carries one.
rcqConsume :: RetrocausalQueueIt -> Maybe RetrocausalQueueConsumeDelta
rcqConsume r = case (rcqDelta r).consume of
  RetrocausalQueueConsume'kRcqConsume d -> Just d
  _ -> Nothing

-- | The current-block entries the delta consumes; empty if none.
rcqCurrentBlockConsumed :: RetrocausalQueueIt -> Vector QueueEntry
rcqCurrentBlockConsumed r = case (rcqDelta r).consume of
  RetrocausalQueueConsume'kRcqConsume d -> d.current_block_consumed
  RetrocausalQueueConsume'kRcqReplaceConsume entries -> entries
  _ -> V.empty

-- | Carry the earlier change's reservation into the new one and check that
-- the executor's cumulative delta moved only forwards.
narrowRetrocausalQueueIt :: RetrocausalQueueIt -> RetrocausalQueueIt -> HogDbStatus RetrocausalQueueIt
narrowRetrocausalQueueIt new earlier
  -- Once a transaction replaces the queue it stays replaced: a later delete
  -- and recreate replaces it again.
  | rcqIsReplace earlier && not (rcqIsReplace new) = Left EInvalidExecutorBehavior
  | rcqIsReplace new =
      -- A replacement consumes the whole committed queue, which subsumes any
      -- earlier past-block position, and may leave that consume to the
      -- database, so an explicit consume may disappear.  Concurrent entries
      -- already consumed are carried over and can only grow.
      if V.length (rcqCurrentBlockConsumed merged) < V.length (rcqCurrentBlockConsumed earlier)
        then Left EInvalidExecutorBehavior
        else Right merged
  | otherwise = case (rcqConsume earlier, rcqConsume new) of
      -- Deleting and reinserting the queue drops a consume unless it removed
      -- concurrent entries, which the recreated queue carries over.
      (Just ec, Nothing)
        | not (V.null ec.current_block_consumed) -> Left EInvalidExecutorBehavior
        | otherwise -> Right merged
      (Just ec, Just nc)
        | monotonic ec nc -> Right merged
        | otherwise -> Left EInvalidExecutorBehavior
      _ -> Right merged
  where
    merged =
      new
        { rcqMaxInsertCount = max (rcqMaxInsertCount new) (rcqMaxInsertCount earlier)
        , rcqHoldsConsumerSlot = rcqHoldsConsumerSlot new || rcqHoldsConsumerSlot earlier
        }
    monotonic (ec :: RetrocausalQueueConsumeDelta) (nc :: RetrocausalQueueConsumeDelta) =
      ec.past_block_consume < nc.past_block_consume
        || ( ec.past_block_consume == nc.past_block_consume
              && V.length ec.current_block_consumed <= V.length nc.current_block_consumed
           )

--------------------------------------------------------------------------------
-- ItemChange

-- | What a change does to its item.
data Payload
  = PNone
  | PNNInt128 !NNInt128
  | PBalance !Balance
  | PBytes !ByteString
  | PDeletion
  | PDeployedContract !DeployedContractData
  | PNewContract !NewContractData
  | PAuthData !AuthDataItem
  | PReplayCache !ReplayCacheIt
  | PRetrocausalQueue !RetrocausalQueueIt
  | POutbox !OutboxIt

-- Which alternative a payload is; changes of different alternatives cannot
-- share a reservation.
payloadIndex :: Payload -> Int
payloadIndex = \case
  PNone -> 0
  PNNInt128 _ -> 1
  PBalance _ -> 2
  PBytes _ -> 3
  PDeletion -> 4
  PDeployedContract _ -> 5
  PNewContract _ -> 6
  PAuthData _ -> 7
  PReplayCache _ -> 8
  PRetrocausalQueue _ -> 9
  POutbox _ -> 10

-- | A pending modification to an item.  An /exclusive/ change is one whose
-- transaction must be the item's only holder: either the transaction made
-- two changes that cannot share a reservation, or (/permanently/ exclusive)
-- it asked for the item to be closed to every other transaction for the
-- rest of the block.
data ItemChange = ItemChange
  { changePayload :: !Payload
  , isExclusive :: !Bool
  , isPermanentExclusive :: !Bool
  }

instance Show ItemChange where
  show c = case changePayload c of
    PNone -> "monostate"
    p ->
      "Exclusive(Permanent): "
        ++ show (isExclusive c)
        ++ "("
        ++ show (isPermanentExclusive c)
        ++ "), "
        ++ showPayload p
    where
      showPayload = \case
        PNone -> "monostate"
        PNNInt128 n -> show n
        PBalance b -> show b
        PBytes b -> "Bytes{hex:" ++ encodeHex b ++ "}"
        PDeletion -> "Deletion"
        PDeployedContract d -> "DeployedContractData{deployed_contract_hash:" ++ show (deployedContractHash d) ++ "}"
        PNewContract n -> "NewContractData{new_contract:" ++ show (newContract n) ++ "}"
        PAuthData a -> show a
        PReplayCache r -> "ReplayCacheIt{addition_: " ++ show (replayAddition r) ++ ", }"
        PRetrocausalQueue r -> show r
        POutbox o -> show o

plain :: Payload -> ItemChange
plain p = ItemChange p False False

-- | Set a nonnegative integer to @base + delta@.
nnint128Change :: Int128 -> Int128 -> ItemChange
nnint128Change base delta = fromNNInt128 (mkNNInt128 base delta)

fromNNInt128 :: NNInt128 -> ItemChange
fromNNInt128 = plain . PNNInt128

-- | Add to (or, with a negative delta, take from) a balance.
balanceChange :: Int128 -> ItemChange
balanceChange = fromBalance . mkBalance

fromBalance :: Balance -> ItemChange
fromBalance = plain . PBalance

bytesChange :: ByteString -> ItemChange
bytesChange = plain . PBytes

deletionChange :: ItemChange
deletionChange = plain PDeletion

deployContractChange :: DeployedContractHash -> ItemChange
deployContractChange = plain . PDeployedContract . DeployedContractData

newContractChange :: Contract -> ItemChange
newContractChange = plain . PNewContract . NewContractData

authDataChange :: AuthDataItem -> ItemChange
authDataChange = plain . PAuthData

replayCacheChange :: Uniquifier -> ItemChange
replayCacheChange = plain . PReplayCache . ReplayCacheIt

-- | A transaction's running count of inserts into an outbound queue.
outboxChange :: Word64 -> ItemChange
outboxChange = plain . POutbox . OutboxIt

-- | In 'IO' because the change carries a mutable cell; see
-- 'RetrocausalQueueIt'.
retrocausalQueueChange :: RetrocausalQueueDelta -> IO ItemChange
retrocausalQueueChange delta = fromRetrocausalQueue <$> mkRetrocausalQueueIt delta

fromRetrocausalQueue :: RetrocausalQueueIt -> ItemChange
fromRetrocausalQueue = plain . PRetrocausalQueue

setPermanentExclusive :: ItemChange -> ItemChange
setPermanentExclusive c = c {isExclusive = True, isPermanentExclusive = True}

isNNInt128, isBalance, isBytes, isDeletion, isDeployContract, isCreateContract, isAuthData, isReplayCache, isRetrocausalQueue, isOutbox :: ItemChange -> Bool
isNNInt128 = isJust . asNNInt128
isBalance = isJust . asBalance
isBytes = isJust . asBytes
isDeletion = isJust . asDeletion
isDeployContract = isJust . asDeployedContract
isCreateContract = isJust . asNewContract
isAuthData = isJust . asAuthData
isReplayCache = isJust . asReplayCache
isOutbox = isJust . asOutbox
isRetrocausalQueue = isJust . asRetrocausalQueue

asNNInt128 :: ItemChange -> Maybe NNInt128
asNNInt128 c = case changePayload c of PNNInt128 n -> Just n; _ -> Nothing

asBalance :: ItemChange -> Maybe Balance
asBalance c = case changePayload c of PBalance b -> Just b; _ -> Nothing

asBytes :: ItemChange -> Maybe ByteString
asBytes c = case changePayload c of PBytes b -> Just b; _ -> Nothing

asDeletion :: ItemChange -> Maybe ()
asDeletion c = case changePayload c of PDeletion -> Just (); _ -> Nothing

asDeployedContract :: ItemChange -> Maybe DeployedContractData
asDeployedContract c = case changePayload c of PDeployedContract d -> Just d; _ -> Nothing

asNewContract :: ItemChange -> Maybe NewContractData
asNewContract c = case changePayload c of PNewContract n -> Just n; _ -> Nothing

asAuthData :: ItemChange -> Maybe AuthDataItem
asAuthData c = case changePayload c of PAuthData a -> Just a; _ -> Nothing

asReplayCache :: ItemChange -> Maybe ReplayCacheIt
asReplayCache c = case changePayload c of PReplayCache r -> Just r; _ -> Nothing

asOutbox :: ItemChange -> Maybe OutboxIt
asOutbox c = case changePayload c of POutbox o -> Just o; _ -> Nothing

asRetrocausalQueue :: ItemChange -> Maybe RetrocausalQueueIt
asRetrocausalQueue c = case changePayload c of PRetrocausalQueue r -> Just r; _ -> Nothing

-- | The value a nonnegative-integer change would commit: base plus delta.
toNNInt128 :: ItemChange -> Maybe Int128
toNNInt128 = fmap nnValue . asNNInt128

-- | The bytes of a bytestring change.
toBytes :: ItemChange -> Maybe ByteString
toBytes = asBytes

toBalance :: ItemChange -> Maybe Balance
toBalance = asBalance

-- | @narrow new old@: the new change, with its reservation made at least as
-- restrictive as the old one's.  The value of the old change is not merged:
-- the result replaces it.
--
-- When the two cannot share a reservation -- different kinds of change, an
-- old change that is already exclusive, or a payload whose narrowing fails
-- -- the result is exclusive; that is a legitimate outcome, not an error.
-- An error means a structural problem: 'EInvalidExecutorBehavior' (the
-- executor produced an impossible delta) or 'EStaleBlock' (a sibling block
-- committed and changed the base state).  It aborts the transaction.
narrow :: ItemChange -> ItemChange -> HogDbStatus ItemChange
narrow new old
  | payloadIndex (changePayload new) /= payloadIndex (changePayload old) || isExclusive old =
      Right new {isExclusive = True}
  | otherwise = case (changePayload new, changePayload old) of
      (PNNInt128 n, PNNInt128 o) -> case narrowNNInt128 n o of
        Just n' -> Right new {changePayload = PNNInt128 n'}
        Nothing -> Right new {isExclusive = True}
      (PBalance n, PBalance o) -> Right new {changePayload = PBalance (narrowBalance n o)}
      (PBytes n, PBytes o) -> compatible (n == o)
      (PDeletion, PDeletion) -> Right new
      -- A transaction deploys or creates one thing per key; a second,
      -- different request for the same key is an executor bug the C++
      -- asserts on in debug builds and lets through otherwise.
      (PDeployedContract _, PDeployedContract _) -> Right new
      (PNewContract _, PNewContract _) -> Right new
      (PAuthData n, PAuthData o) -> narrowAuthDataItem n o >>= compatible
      -- The executor consumes a transaction's uniquifier once, at its
      -- start, so one transaction never changes a replay cache twice.
      (PReplayCache _, PReplayCache _) -> panic "CHECK failed: a transaction changed a replay cache twice"
      (PRetrocausalQueue n, PRetrocausalQueue o) ->
        (\n' -> new {changePayload = PRetrocausalQueue n'}) <$> narrowRetrocausalQueueIt n o
      -- Inserts commute.  The outbox is append-only, so a later push's
      -- count, the transaction's running total, never drops: only a rollback
      -- restores an earlier count, and a rollback does not narrow.
      (POutbox n, POutbox o)
        | outboxMessageCount n < outboxMessageCount o -> Left EInvalidExecutorBehavior
        | otherwise -> Right new
      _ -> Right new
  where
    compatible ok = Right new {isExclusive = isExclusive new || not ok}
