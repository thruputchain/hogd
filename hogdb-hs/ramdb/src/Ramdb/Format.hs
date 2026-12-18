-- | The on-disk format of ramdb's log and snapshot files.
--
-- = Files
--
-- A database is a directory of two kinds of file:
--
-- [@{lsn}.log@] A write-ahead log.  @lsn@ is the first log sequence number
--   it can hold commits for.
--
-- [@{begin}-{end}.snap@] A snapshot of every item last written at an LSN in
--   @[begin, end)@.  It is written as @__{begin}-{end}.snap.tmp@ and renamed
--   into place once durable.
--
-- Only the canonical decimal spelling of each name is recognised; anything
-- else in the directory is ignored.
--
-- = Records
--
-- Both kinds of file are a sequence of records.  A record is a 24-byte header
-- followed by a payload; all integers are little-endian:
--
-- > offset  size  field
-- >      0     1  storage    0 = item, 1 = big item (never written),
-- >                          2 = tombstone, 3 = commit
-- >      1     1  type       the item's type byte (0 for tombstone and commit)
-- >      2     2  key_len
-- >      4     4  value_len
-- >      8     8  lsn
-- >     16     8  zero       (the in-memory chain pointer of the C++ engine)
--
-- An item's payload is its key, then its value, then zero padding up to a
-- multiple of 8 bytes.  A tombstone's payload is the padded key alone, and
-- records the key's removal.
--
-- A commit record has @key_len = 4@ and @value_len = 0@; its payload is a
-- 4-byte CRC32C and is not padded, so the record is 28 bytes.  The checksum
-- covers every byte written since the previous commit record (or the start of
-- the file) and then the commit record's own header.
--
-- = Sequence numbers
--
-- Every item and tombstone written between two syncs carries the same LSN
-- @n@, and the sync ends them with a commit record for @n@.  The sync then
-- reports @n + 1@: the LSN the database is at once the commit is durable.  A
-- log file holds one commit per LSN, in order.  A snapshot holds items of many
-- LSNs and a single commit record, for LSN @end - 1@.
module Ramdb.Format
  ( -- * Records
    Storage (..)
  , Header (..)
  , parseHeader
  , payloadBytes
  , encodeItem
  , encodeTombstone
  , encodeCommitHeader
  , encodeCommit
  , itemBuilder
  , commitRecordSize
    -- * File names
  , FileMeta (..)
  , parseFileName
  , compareFiles
  , logFileName
  , snapshotFileName
  , snapshotTempName
  ) where

import Data.Bits (shiftR)
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Builder qualified as B
import Data.ByteString.Internal qualified as BSI
import Data.ByteString.Short (ShortByteString)
import Data.ByteString.Short qualified as SBS
import Data.ByteString.Unsafe (unsafeUseAsCStringLen)
import Data.Char (isDigit)
import Data.Int (Int64)
import Data.Word (Word32, Word64, Word8)
import Foreign.Marshal.Utils (copyBytes, fillBytes)
import Foreign.Ptr (Ptr, castPtr, plusPtr)
import Foreign.Storable (pokeByteOff)
import Hogd.Base.Bytes (getLE16, getLE32, getLE64, putLE32)
import Ramdb.Crc32c (crc32cExtend)
import Ramdb.Types

data Storage
  = StNormal    -- ^ A key-value pair.
  | StBig       -- ^ Reserved for items stored out of line; never written.
  | StTombstone -- ^ The removal of a key.
  | StCommit    -- ^ Commits the records before it.
  deriving (Eq, Show, Enum, Bounded)

data Header = Header
  { hStorage :: !Storage
  , hType :: !Word8
  , hKeyLen :: !Int
  , hValueLen :: !Int
  , hLsn :: !Word64
  }
  deriving (Eq, Show)

-- | Decode and validate a 24-byte header.  A header is rejected if its
-- storage kind is unknown, its key is empty, the item exceeds the size limit,
-- or the reserved word is not zero.
parseHeader :: ByteString -> Maybe Header
parseHeader bs
  | BS.length bs /= itemHeaderSize = Nothing
  | storage > 3 = Nothing
  | keyLen == 0 = Nothing
  | itemHeaderSize + keyLen + valueLen > bigItemThreshold = Nothing
  | getLE64 bs 16 /= 0 = Nothing
  | otherwise =
      Just
        Header
          { hStorage = toEnum (fromIntegral storage)
          , hType = BS.index bs 1
          , hKeyLen = keyLen
          , hValueLen = valueLen
          , hLsn = getLE64 bs 8
          }
  where
    storage = BS.index bs 0
    keyLen = fromIntegral (getLE16 bs 2) :: Int
    valueLen = fromIntegral (getLE32 bs 4) :: Int

-- | The number of bytes that follow a header on disk.
payloadBytes :: Header -> Int
payloadBytes h
  | hStorage h == StCommit = hKeyLen h + hValueLen h
  | otherwise = alignUp8 (hKeyLen h + hValueLen h)

pokeHeader :: Ptr Word8 -> Word8 -> Word8 -> Int -> Int -> Word64 -> IO ()
pokeHeader p storage ty keyLen valueLen lsn = do
  pokeByteOff p 0 storage
  pokeByteOff p 1 ty
  pokeLE p 2 2 (fromIntegral keyLen)
  pokeLE p 4 4 (fromIntegral valueLen)
  pokeLE p 8 8 lsn
  pokeLE p 16 8 0

-- | Store the low @n@ bytes of a word at an offset, least significant first.
pokeLE :: Ptr Word8 -> Int -> Int -> Word64 -> IO ()
pokeLE p off n w = go 0
  where
    go i
      | i >= n = pure ()
      | otherwise = do
          pokeByteOff p (off + i) (fromIntegral (w `shiftR` (8 * i)) :: Word8)
          go (i + 1)

encodeRecord :: Word8 -> Word8 -> Word64 -> ByteString -> ByteString -> ByteString
encodeRecord storage ty lsn key value =
  BSI.unsafeCreate total $ \p -> do
    pokeHeader p storage ty keyLen valueLen lsn
    unsafeUseAsCStringLen key $ \(src, n) ->
      copyBytes (p `plusPtr` itemHeaderSize) (castPtr src) n
    unsafeUseAsCStringLen value $ \(src, n) ->
      copyBytes (p `plusPtr` (itemHeaderSize + keyLen)) (castPtr src) n
    fillBytes (p `plusPtr` (itemHeaderSize + keyLen + valueLen)) (0 :: Word8) pad
  where
    keyLen = BS.length key
    valueLen = BS.length value
    padded = alignUp8 (keyLen + valueLen)
    pad = padded - keyLen - valueLen
    total = itemHeaderSize + padded

-- | The record that stores an item.
encodeItem :: Word8 -> Word64 -> ByteString -> ByteString -> ByteString
encodeItem = encodeRecord 0

-- | The record that removes a key.
encodeTombstone :: Word64 -> ByteString -> ByteString
encodeTombstone lsn key = encodeRecord 2 0 lsn key BS.empty

-- | The header of the commit record for an LSN.
encodeCommitHeader :: Word64 -> ByteString
encodeCommitHeader lsn =
  BSI.unsafeCreate itemHeaderSize $ \p -> pokeHeader p 3 0 4 0 lsn

commitRecordSize :: Int
commitRecordSize = itemHeaderSize + 4

-- | The commit record for an LSN, given the running checksum of the records
-- it commits.
encodeCommit :: Word32 -> Word64 -> ByteString
encodeCommit crc lsn = hdr <> putLE32 (crc32cExtend crc hdr)
  where
    hdr = encodeCommitHeader lsn

-- | An item record as a 'B.Builder', for streaming a snapshot without
-- materialising each record.
itemBuilder :: Word8 -> Word64 -> ShortByteString -> ShortByteString -> B.Builder
itemBuilder ty lsn key value =
  B.word8 0
    <> B.word8 ty
    <> B.word16LE (fromIntegral keyLen)
    <> B.word32LE (fromIntegral valueLen)
    <> B.word64LE lsn
    <> B.word64LE 0
    <> B.shortByteString key
    <> B.shortByteString value
    <> padding (alignUp8 (keyLen + valueLen) - keyLen - valueLen)
  where
    keyLen = SBS.length key
    valueLen = SBS.length value
    padding n = mconcat (replicate n (B.word8 0))

--------------------------------------------------------------------------------
-- File names

-- | A log or snapshot file found in the database directory.
data FileMeta = FileMeta
  { fmPath :: !FilePath
  , fmBegin :: !Word64
  , fmEndExclusive :: !Word64
    -- ^ For a log file, which has no upper bound, @maxBound@.
  , fmSnapshot :: !Bool
  , fmBytes :: !Int64
  }
  deriving (Eq, Show)

logFileName :: Word64 -> FilePath
logFileName lsn = show lsn ++ ".log"

snapshotFileName :: Word64 -> Word64 -> FilePath
snapshotFileName begin end = show begin ++ "-" ++ show end ++ ".snap"

snapshotTempName :: Word64 -> Word64 -> FilePath
snapshotTempName begin end = "__" ++ snapshotFileName begin end ++ ".tmp"

-- | Parse a decimal @uint64@ from the front of a string, returning the rest.
parseWord64 :: String -> Maybe (Word64, String)
parseWord64 s = case span isDigit s of
  ([], _) -> Nothing
  (digits, rest)
    | n > toInteger (maxBound :: Word64) -> Nothing
    | otherwise -> Just (fromInteger n, rest)
    where
      n = read digits :: Integer

-- | Recognise a log or snapshot file name: @(isSnapshot, begin, end)@.
--
-- Names that parse to an LSN range but are not its canonical spelling (a
-- leading zero, trailing characters) are rejected, so that a directory holds
-- at most one file per range and recovery cannot depend on the order the
-- directory is listed in.
parseFileName :: FilePath -> Maybe (Bool, Word64, Word64)
parseFileName name = snapshot `orElse` logFile
  where
    snapshot = do
      (begin, r1) <- parseWord64 name
      ('-' : r2) <- Just r1
      (end, _) <- parseWord64 r2
      if name == snapshotFileName begin end then Just (True, begin, end) else Nothing
    logFile = do
      (begin, _) <- parseWord64 name
      if name == logFileName begin then Just (False, begin, maxBound) else Nothing
    orElse (Just x) _ = Just x
    orElse Nothing y = y

-- | The order recovery reads files in: snapshots before logs, then by first
-- LSN, then the longer range first.
compareFiles :: FileMeta -> FileMeta -> Ordering
compareFiles a b =
  compare (not (fmSnapshot a)) (not (fmSnapshot b))
    <> compare (fmBegin a) (fmBegin b)
    <> compare (fmEndExclusive b) (fmEndExclusive a)
