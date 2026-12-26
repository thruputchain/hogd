-- | Addresses and item keys (@hog_db/hog_types.h@).
module Hogdb.Types
  ( BlockTXID
  , InvokeTXID
  , InvokeTxKey (..)
  , kAddressSize
  , kItemKeySize
    -- * Addresses
  , Address
  , mkAddress
  , addressBytes
  , makeAddressFromString
  , makeAddressFromInt
    -- * Item keys
  , ItemKeyType (..)
  , ItemKey
  , itemKeyAddress
  , itemKeyKey
  , itemKeyType
  , itemKeyBytes
  , mkContractDataKey
  , makeItemKeyFromString
  , makeItemKeyFromInt
  , makeAddressBalanceItemKey
  , makeAddressAuthDataItemKey
  , makeAddressMetadataItemKey
  , makeContractCodeItemKey
  , makeContractRefcountItemKey
  , makeReplayCacheItemKey
  , makeOutboxItemKey
  , makeItemKey
  , toAddressAndKey
  , isAddressBalance
  , isAddressAuthData
  , isAddressMetadata
  , isContractData
  , isContractCode
  , isContractRefcount
  , isReplayCache
  , isOutbox
  , toContractAddress
  , contractCodeHash
  ) where

import Data.ByteString qualified as BS
import Data.Hashable (Hashable (..))
import Hogd.Base.Bytes
import Hogd.Base.Panic
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol

-- | A handle for a block transaction.
type BlockTXID = Word64

-- | A handle for an invocation's transaction.
type InvokeTXID = Word64

data InvokeTxKey = InvokeTxKey {blockTxId :: !BlockTXID, invokeTxId :: !InvokeTXID}
  deriving (Eq, Ord, Show)

instance Hashable InvokeTxKey where
  hashWithSalt s (InvokeTxKey b i) = s `hashWithSalt` b `hashWithSalt` i

kAddressSize, kItemKeySize :: Int
kAddressSize = 32
kItemKeySize = 32

-- | An on-chain address: 32 bytes.  It holds at least a balance and may hold
-- storage items and contract code.
newtype Address = Address ByteString
  deriving (Eq, Ord)

instance Hashable Address where
  hashWithSalt s (Address a) = hashWithSalt s a

-- | Prints as the C++ formatter does: @G@ and the URL-safe base64 of the
-- bytes.
instance Show Address where
  show (Address a) = 'G' : encodeBase64Url a

mkAddress :: ByteString -> Address
mkAddress a
  | BS.length a == kAddressSize = Address a
  | otherwise = panic ("address of " ++ show (BS.length a) ++ " bytes")

addressBytes :: Address -> ByteString
addressBytes (Address a) = a

-- | The address tests derive from a name: its SHA-256.
makeAddressFromString :: ByteString -> Address
makeAddressFromString = Address . sha256

-- | The address tests derive from a number: little-endian, zero-padded.
makeAddressFromInt :: Word64 -> Address
makeAddressFromInt n = Address (putLE64 n <> BS.replicate (kAddressSize - 8) 0)

-- | A superset of the protocol's storage key types: every storage key
-- belongs to an address, but contract code and its reference count are keyed
-- by a code hash.
data ItemKeyType
  = KeyContractData
  | KeyFreeNativeTokenBalance
  | KeyAddressAuthData
  | KeyAddressMetadata
  | KeyContractCode
  | KeyContractRefcount
  | KeyReplayCache
  | -- | A contract's outbox.  Never stored; see "Hogdb.ItemLock.Outbox".
    KeyOutbox
  deriving (Eq, Ord, Show, Enum, Bounded)

-- | Identifies one storage item.  Only contract data uses the key half; for
-- every other type it is kept all-zero, so the derived equality and ordering
-- are the ones the C++ defines by hand.
data ItemKey = ItemKey
  { ikAddress :: !Address
  , ikKey :: !ByteString
  , ikType :: !ItemKeyType
  }
  deriving (Eq, Ord)

instance Hashable ItemKey where
  hashWithSalt s (ItemKey (Address a) k t) = s `hashWithSalt` a `hashWithSalt` k `hashWithSalt` fromEnum t

instance Show ItemKey where
  show k
    | isAddressBalance k = show (ikAddress k) ++ ":balance"
    | isOutbox k = show (ikAddress k) ++ ":outbox"
    | otherwise = show (ikAddress k) ++ ":" ++ encodeBase64Url (ikKey k)

zeroKey :: ByteString
zeroKey = BS.replicate kItemKeySize 0

itemKeyAddress :: ItemKey -> Address
itemKeyAddress = ikAddress

itemKeyKey :: ItemKey -> ByteString
itemKeyKey = ikKey

itemKeyType :: ItemKey -> ItemKeyType
itemKeyType = ikType

-- | The bytes that follow the prefix in the item's database key: address and
-- key for contract data, the address (or code hash) alone otherwise.
itemKeyBytes :: ItemKey -> ByteString
itemKeyBytes (ItemKey (Address a) k t) = case t of
  KeyContractData -> a <> k
  _ -> a

mkContractDataKey :: Address -> ByteString -> ItemKey
mkContractDataKey addr k
  | BS.length k == kItemKeySize = ItemKey addr k KeyContractData
  | otherwise = panic ("item key of " ++ show (BS.length k) ++ " bytes")

makeItemKeyFromString :: Address -> ByteString -> ItemKey
makeItemKeyFromString addr name = ItemKey addr (sha256 name) KeyContractData

makeItemKeyFromInt :: Address -> Word64 -> ItemKey
makeItemKeyFromInt addr n = ItemKey addr (putLE64 n <> BS.replicate (kItemKeySize - 8) 0) KeyContractData

makeAddressBalanceItemKey, makeAddressAuthDataItemKey, makeAddressMetadataItemKey, makeReplayCacheItemKey :: Address -> ItemKey
makeAddressBalanceItemKey addr = ItemKey addr zeroKey KeyFreeNativeTokenBalance
makeAddressAuthDataItemKey addr = ItemKey addr zeroKey KeyAddressAuthData
makeAddressMetadataItemKey addr = ItemKey addr zeroKey KeyAddressMetadata
makeReplayCacheItemKey addr = ItemKey addr zeroKey KeyReplayCache

-- | The outbox of the contract at an address.  Outbox items have no row in
-- the database and no storage cost.
makeOutboxItemKey :: Address -> ItemKey
makeOutboxItemKey addr = ItemKey addr zeroKey KeyOutbox

-- | Contract code and reference counts are keyed by the hash of the code,
-- carried in the address half.
makeContractCodeItemKey, makeContractRefcountItemKey :: SHA256Hash -> ItemKey
makeContractCodeItemKey h = ItemKey (mkAddress h) zeroKey KeyContractCode
makeContractRefcountItemKey h = ItemKey (mkAddress h) zeroKey KeyContractRefcount

makeItemKey :: AddressAndKey -> ItemKey
makeItemKey ak =
  let addr = mkAddress ak.address
   in case ak.key of
        StorageKey'FreeNativeTokenBalance -> makeAddressBalanceItemKey addr
        StorageKey'AuthData -> makeAddressAuthDataItemKey addr
        StorageKey'Metadata -> makeAddressMetadataItemKey addr
        StorageKey'ContractData k -> mkContractDataKey addr k
        StorageKey'ReplayCache -> makeReplayCacheItemKey addr
        StorageKey'OutboundQueue -> makeOutboxItemKey addr

-- | The wire form of an item key that has one (code and refcount keys do
-- not).
toAddressAndKey :: ItemKey -> Maybe AddressAndKey
toAddressAndKey k = wrap <$> storageKey
  where
    wrap sk = AddressAndKey {address = addressBytes (ikAddress k), key = sk}
    storageKey = case ikType k of
      KeyContractData -> Just (StorageKey'ContractData (ikKey k))
      KeyFreeNativeTokenBalance -> Just StorageKey'FreeNativeTokenBalance
      KeyAddressAuthData -> Just StorageKey'AuthData
      KeyAddressMetadata -> Just StorageKey'Metadata
      KeyReplayCache -> Just StorageKey'ReplayCache
      KeyOutbox -> Just StorageKey'OutboundQueue
      KeyContractCode -> Nothing
      KeyContractRefcount -> Nothing

isAddressBalance, isAddressAuthData, isAddressMetadata, isContractData, isContractCode, isContractRefcount, isReplayCache, isOutbox :: ItemKey -> Bool
isAddressBalance k = ikType k == KeyFreeNativeTokenBalance
isAddressAuthData k = ikType k == KeyAddressAuthData
isAddressMetadata k = ikType k == KeyAddressMetadata
isContractData k = ikType k == KeyContractData
isContractCode k = ikType k == KeyContractCode
isContractRefcount k = ikType k == KeyContractRefcount
isReplayCache k = ikType k == KeyReplayCache
isOutbox k = ikType k == KeyOutbox

toContractAddress :: ItemKey -> ContractAddress
toContractAddress = addressBytes . ikAddress

contractCodeHash :: ItemKey -> SHA256Hash
contractCodeHash = addressBytes . ikAddress
