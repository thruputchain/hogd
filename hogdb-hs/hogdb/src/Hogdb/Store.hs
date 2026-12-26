-- | The layout of hog_db's rows in ramdb: key prefixes, item type bytes, and
-- the functions that build keys (@hog_db/hog_db_dao.h@), plus a thin wrapper
-- over the engine that speaks 'HogDbCode'.
--
-- Everything here is persisted, and for state items hashed into consensus:
-- none of these bytes can change without migrating existing data.
module Hogdb.Store
  ( -- * The engine
    Store
  , newStore
  , storeDatabase
  , storeGet
  , storeGetIfType
  , storeGetIfTypeSized
  , storeGetSize
  , storeGetType
  , storePut
  , storeRemove
  , storeCommit
  , storeCommitAndSnapshot
  , storeSnapshotRecommended
  , storeDiskBytesWritten
  , storeGetEachParallel
  , DBItem (..)
    -- * Key prefixes
  , Prefix (..)
  , prefixByte
  , isStateItem
  , owningShard
  , kContractCodeShard
  , shardOfAddress
    -- * Keys
  , makeAddressKey
  , makeContractCodeKey
  , makeContractCodeChunkKey
  , makeContractRefcountKey
  , makeContractDataKey
  , makeReplayCacheDataKey
  , makeRetrocausalQueueBlockKey
  , kContractDataItemKeySize
  , kRetrocausalQueueBlockKeySize
    -- * Item types
  , kContractCodeInline
  , kNNInt128
  , kBytes
  , kRetrocausalQueue
  , kContractCodeChunkedHead
  , kContractCodeChunk
  , kContractRefcount
    -- * Contract code rows
  , kContractCodeChunkPayloadSize
  , contractCodeItems
  , contractRefcountToBytes
  , contractRefcountFromItem
  , itemFits
  ) where

import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.Int (Int64)
import Data.Word (Word64, Word8)
import Hogd.Base.Bytes
import Hogd.Base.Panic
import Hogd.Crypto.SipHash24 (sipHash24)
import Hogd.Protocol (BlockHeight, SHA256Hash)
import Hogdb.Status
import Hogdb.Types
import Ramdb (DBItem (..), itemFits)
import Ramdb qualified

-- | The low-level interface hog_db uses to reach ramdb.
newtype Store = Store Ramdb.Database

newStore :: Ramdb.Database -> Store
newStore = Store

storeDatabase :: Store -> Ramdb.Database
storeDatabase (Store db) = db

lift :: IO (Either Ramdb.DBCode a) -> IO (HogDbStatus a)
lift = fmap (either (Left . fromDbCode) Right)

storeGet :: Store -> ByteString -> IO (HogDbStatus DBItem)
storeGet (Store db) key = lift (Ramdb.get db key)

-- | The value, if the item has this type; 'ETypeMismatch' otherwise.
storeGetIfType :: Store -> ByteString -> Word8 -> IO (HogDbStatus ByteString)
storeGetIfType (Store db) key ty = lift (Ramdb.getIfType db key ty)

-- | As 'storeGetIfType', and the value must be exactly this long.
storeGetIfTypeSized :: Store -> ByteString -> Word8 -> Int -> IO (HogDbStatus ByteString)
storeGetIfTypeSized (Store db) key ty size = lift (Ramdb.getIfTypeSized db key ty size)

storeGetSize :: Store -> ByteString -> IO (HogDbStatus Int)
storeGetSize (Store db) key = lift (Ramdb.getSize db key)

storeGetType :: Store -> ByteString -> IO (HogDbStatus Word8)
storeGetType (Store db) key = lift (Ramdb.getType db key)

storePut :: Store -> ByteString -> Word8 -> ByteString -> IO (HogDbStatus ())
storePut (Store db) key ty value = lift (Ramdb.put db key ty value)

storeRemove :: Store -> ByteString -> IO (HogDbStatus ())
storeRemove (Store db) key = lift (Ramdb.remove db key)

-- | Make every pending change durable; returns the commit's LSN.
storeCommit :: Store -> IO (HogDbStatus Word64)
storeCommit (Store db) = lift (Ramdb.sync db)

-- | 'storeCommit', and start a full snapshot in the background so that disk
-- cleanup can reclaim the log it covers.  The snapshot is not awaited: if it
-- fails, 'storeSnapshotRecommended' stays true and a later commit retries.
storeCommitAndSnapshot :: Store -> IO (HogDbStatus Word64)
storeCommitAndSnapshot (Store db) = lift (fmap fst <$> Ramdb.syncAndSnapshot db 0)

storeSnapshotRecommended :: Store -> IO Bool
storeSnapshotRecommended (Store db) = Ramdb.snapshotRecommended db

storeDiskBytesWritten :: Store -> IO Int
storeDiskBytesWritten (Store db) = Ramdb.diskBytesWritten db

-- | Visit every item; the callback may run on several threads at once.
storeGetEachParallel :: Store -> (ByteString -> Word8 -> ByteString -> IO ()) -> IO ()
storeGetEachParallel (Store db) = Ramdb.getEachParallel db

-- | The first byte of every key: the category of data under it.  The rest of
-- the key is normally an address; code and refcount rows use the hash of the
-- contract code instead.
data Prefix
  = PrefixNativeTokenAge -- ^ @A@; not part of the state hash.
  | PrefixBalance -- ^ @B@
  | PrefixAddressAuthData -- ^ @D@
  | PrefixAddressMetadata -- ^ @M@
  | PrefixContractDataKey -- ^ @K@
  | PrefixContractCode -- ^ @C@
  | PrefixContractRefcount -- ^ @R@
  | PrefixReplayCache -- ^ @U@
  | PrefixRetrocausalQueueBlock -- ^ @Q@
  | -- | @<@: global rows such as the tip; not part of the state hash.
    PrefixGlobalMetadata
  deriving (Eq, Show, Enum, Bounded)

prefixByte :: Prefix -> Word8
prefixByte = \case
  PrefixNativeTokenAge -> 0x41
  PrefixBalance -> 0x42
  PrefixAddressAuthData -> 0x44
  PrefixAddressMetadata -> 0x4d
  PrefixContractDataKey -> 0x4b
  PrefixContractCode -> 0x43
  PrefixContractRefcount -> 0x52
  PrefixReplayCache -> 0x55
  PrefixRetrocausalQueueBlock -> 0x51
  PrefixGlobalMetadata -> 0x3c

prefixOf :: Word8 -> Maybe Prefix
prefixOf b = lookup b [(prefixByte p, p) | p <- [minBound .. maxBound]]

-- | Whether a row is folded into the consensus state hash.
isStateItem :: ByteString -> Bool
isStateItem key = case BS.uncons key of
  Nothing -> False
  Just (b, _) -> case prefixOf b of
    Just PrefixNativeTokenAge -> False
    Just PrefixGlobalMetadata -> False
    Just _ -> True
    Nothing -> False

-- | Shard 0 holds all contract code.
kContractCodeShard :: Int
kContractCodeShard = 0

-- | The shard that holds an address's data.  The hash key is fixed, so every
-- process, and every restart, maps an address to the same shard.
shardOfAddress :: ByteString -> Int -> Int
shardOfAddress address shardCount
  | shardCount <= 0 = panic "shardOfAddress: no shards"
  | otherwise = fromIntegral (sipHash24 0 0 address `rem` fromIntegral shardCount)

-- | The shard that holds a key, or 'Nothing' for the global rows every shard
-- keeps its own copy of.  hogdb writes every key, so an empty key or an
-- unknown prefix is a bug.
owningShard :: ByteString -> Int -> Maybe Int
owningShard key totalShards = case BS.uncons key of
  Nothing -> panic "owningShard: empty key"
  Just (b, rest) -> case prefixOf b of
    Just PrefixContractCode -> Just kContractCodeShard
    Just PrefixContractRefcount -> Just kContractCodeShard
    Just PrefixGlobalMetadata -> Nothing
    Just _
      | BS.length rest >= kAddressSize -> Just (shardOfAddress (BS.take kAddressSize rest) totalShards)
      | otherwise -> panic "owningShard: key shorter than an address"
    Nothing -> panic ("owning_shard: unknown key prefix " ++ show b)

makeAddressKey :: Address -> Prefix -> ByteString
makeAddressKey addr p = BS.cons (prefixByte p) (addressBytes addr)

makeContractCodeKey :: SHA256Hash -> ByteString
makeContractCodeKey h = BS.cons (prefixByte PrefixContractCode) h

makeContractCodeChunkKey :: SHA256Hash -> Word8 -> ByteString
makeContractCodeChunkKey h i = BS.snoc (makeContractCodeKey h) i

makeContractRefcountKey :: SHA256Hash -> ByteString
makeContractRefcountKey h = BS.cons (prefixByte PrefixContractRefcount) h

kContractDataItemKeySize :: Int
kContractDataItemKeySize = 1 + kAddressSize + kItemKeySize

makeContractDataKey :: ItemKey -> ByteString
makeContractDataKey k
  | isContractData k = BS.cons (prefixByte PrefixContractDataKey) (itemKeyBytes k)
  | otherwise = panic ("makeContractDataKey: not a contract data key: " ++ show (itemKeyType k))

-- | The row holding the nonces of one address that expire at one height.
makeReplayCacheDataKey :: Address -> BlockHeight -> ByteString
makeReplayCacheDataKey addr height =
  BS.cons (prefixByte PrefixReplayCache) (addressBytes addr) <> putLE64 (fromIntegral (height :: Int64))

kRetrocausalQueueBlockKeySize :: Int
kRetrocausalQueueBlockKeySize = kContractDataItemKeySize + 8

makeRetrocausalQueueBlockKey :: ItemKey -> Word64 -> ByteString
makeRetrocausalQueueBlockKey k blockNumber
  | isContractData k = BS.cons (prefixByte PrefixRetrocausalQueueBlock) (itemKeyBytes k) <> putLE64 blockNumber
  | otherwise = panic "makeRetrocausalQueueBlockKey: not a contract data key"

-- | Item type bytes, stored in ramdb's type field.  One namespace: values
-- never overlap, though some only occur under particular prefixes.  Each is
-- frozen once shipped, since (key, type, value) feeds the state hash.
kContractCodeInline, kNNInt128, kBytes, kRetrocausalQueue, kContractCodeChunkedHead, kContractCodeChunk, kContractRefcount :: Word8
kContractCodeInline = 0
kNNInt128 = 1
kBytes = 2
kRetrocausalQueue = 3
kContractCodeChunkedHead = 4
kContractCodeChunk = 5
kContractRefcount = 6

-- | Payload bytes per chunk of a chunked contract code row.
kContractCodeChunkPayloadSize :: Int
kContractCodeChunkPayloadSize = 63 * 1024

-- | The rows that store one contract code blob, in write order.  A blob
-- that fits one item is stored inline.  A larger one becomes payload chunks
-- at @prefix || hash || index@ followed by a head row holding the total
-- length; chunks come first so a reader that finds a head finds them all.
-- The layout is a function of the size alone, so every node writes the same
-- rows.
contractCodeItems :: SHA256Hash -> ByteString -> [(ByteString, Word8, ByteString)]
contractCodeItems h buf
  | itemFits (BS.length headKey) (BS.length buf) = [(headKey, kContractCodeInline, buf)]
  | chunkCount > 255 = panic "contract code needs more than 255 chunks"
  | otherwise =
      [ ( makeContractCodeChunkKey h (fromIntegral i)
        , kContractCodeChunk
        , BS.take kContractCodeChunkPayloadSize (BS.drop (i * kContractCodeChunkPayloadSize) buf)
        )
      | i <- [0 .. chunkCount - 1]
      ]
        ++ [(headKey, kContractCodeChunkedHead, putBE32 (fromIntegral (BS.length buf)))]
  where
    headKey = makeContractCodeKey h
    chunkCount = (BS.length buf + kContractCodeChunkPayloadSize - 1) `div` kContractCodeChunkPayloadSize

-- | A refcount row's value: the count, little-endian, never zero (a count of
-- zero is the absence of the row, so each count has one encoding).
contractRefcountToBytes :: Word64 -> ByteString
contractRefcountToBytes count
  | count == 0 = panic "contract refcount row for a count of zero"
  | otherwise = putLE64 count

-- | The count a refcount row holds; 'ECorruption' for anything but the
-- canonical encoding of a nonzero count.
contractRefcountFromItem :: Word8 -> ByteString -> HogDbStatus Word64
contractRefcountFromItem ty value
  | ty /= kContractRefcount || BS.length value /= 8 = Left ECorruption
  | count == 0 = Left ECorruption
  | otherwise = Right count
  where
    count = getLE64 value 0

