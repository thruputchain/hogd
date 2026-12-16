-- | CRC32C (Castagnoli), the checksum of ramdb's commit records.
module Ramdb.Crc32c
  ( crc32c
  , crc32cExtend
  , crc32cExtendPortable
  ) where

import Data.ByteString (ByteString)
import Data.ByteString.Unsafe (unsafeUseAsCStringLen)
import Data.Word (Word32, Word8)
import Foreign.C.Types (CSize (..))
import Foreign.Ptr (Ptr, castPtr)
import System.IO.Unsafe (unsafeDupablePerformIO)

foreign import ccall unsafe "ramdb_crc32c_extend"
  c_extend :: Word32 -> Ptr Word8 -> CSize -> IO Word32

foreign import ccall unsafe "ramdb_crc32c_extend_portable"
  c_extend_portable :: Word32 -> Ptr Word8 -> CSize -> IO Word32

-- | The CRC32C of a buffer.
crc32c :: ByteString -> Word32
crc32c = crc32cExtend 0

-- | Continue a running CRC32C: @crc32cExtend (crc32c a) b == crc32c (a <> b)@.
crc32cExtend :: Word32 -> ByteString -> Word32
crc32cExtend crc bs = unsafeDupablePerformIO $
  unsafeUseAsCStringLen bs $ \(p, n) -> c_extend crc (castPtr p) (fromIntegral n)

-- | 'crc32cExtend' computed without CPU acceleration; exposed so tests can
-- compare the two implementations.
crc32cExtendPortable :: Word32 -> ByteString -> Word32
crc32cExtendPortable crc bs = unsafeDupablePerformIO $
  unsafeUseAsCStringLen bs $ \(p, n) -> c_extend_portable crc (castPtr p) (fromIntegral n)
