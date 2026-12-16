-- | Result codes, item limits and tunables shared by the ramdb modules.
module Ramdb.Types
  ( DBCode (..)
  , dbCodeMessage
  , DBItem (..)
  , itemFits
  , itemHeaderSize
  , itemCost
  , alignUp8
  , logletRegionSize
  , bigItemThreshold
  , diskLogFileThreshold
  , diskLogCleanupRatio
  ) where

import Data.ByteString (ByteString)
import Data.Word (Word8)

-- | Database error codes, in the order of the C++ @DBCode@ enum.
data DBCode
  = NotFound     -- ^ The item was not found.
  | Exists       -- ^ The item already exists.
  | TypeMismatch -- ^ The requested item type did not match the stored type.
  | TooBig       -- ^ The item exceeds the size limit.
  | NoMemory     -- ^ Out of memory.
  | Internal     -- ^ An internal error occurred.
  | IO           -- ^ An I/O error (e.g. disk failure) occurred.
  | Corruption   -- ^ Data corruption detected.
  | Busy         -- ^ The operation conflicts with one already in progress.
  deriving (Eq, Ord, Show, Enum, Bounded)

dbCodeMessage :: DBCode -> String
dbCodeMessage = \case
  NotFound -> "Not Found"
  Exists -> "Exists"
  TypeMismatch -> "Type Mismatch"
  TooBig -> "Too Big"
  NoMemory -> "Out of Memory"
  Internal -> "Internal Error"
  IO -> "Input/Output Error"
  Corruption -> "Data Corruption"
  Busy -> "Busy"

-- | An item's value and its type byte, as returned by a lookup.
data DBItem = DBItem
  { itemType :: !Word8
  , itemValue :: !ByteString
  }
  deriving (Eq, Show)

-- | Size of the header that precedes every record in a log or snapshot file.
itemHeaderSize :: Int
itemHeaderSize = 24

-- | The size of each loglet region in the C++ engine; heap sizes are rounded
-- up to a multiple of it.
logletRegionSize :: Int
logletRegionSize = 2 * 1024 * 1024

-- | An item (header, key and value together) may not exceed this.
bigItemThreshold :: Int
bigItemThreshold = 64 * 1024

-- | The size of an on-disk log file before a new one is started.
diskLogFileThreshold :: Int
diskLogFileThreshold = 128 * 1024 * 1024

-- | Log files may together reach this many times the file threshold before
-- cleanup looks for files a snapshot has made redundant.
diskLogCleanupRatio :: Int
diskLogCleanupRatio = 4

alignUp8 :: Int -> Int
alignUp8 n = (n + 7) `div` 8 * 8
{-# INLINE alignUp8 #-}

-- | Whether an item with these key and value lengths is within the storage
-- limits 'Ramdb.Database.put' enforces with 'TooBig'.  The predicate is that
-- of @ScalableMap::item_fits@.
itemFits :: Int -> Int -> Bool
itemFits keyLen valueLen =
  keyLen >= 0
    && valueLen >= 0
    && keyLen <= 0xffff
    && valueLen <= 0xffffffff
    && itemHeaderSize + keyLen + valueLen <= bigItemThreshold

-- | The bytes an item is charged against the heap budget: its record size,
-- the same quantity the C++ engine bump-allocates in a loglet.
itemCost :: Int -> Int -> Int
itemCost keyLen valueLen = alignUp8 (itemHeaderSize + keyLen + valueLen)
{-# INLINE itemCost #-}
