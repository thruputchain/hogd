-- | BLAKE3: the 32-byte hash and its extendable output (XOF).
--
-- This is the official C implementation from the repository's
-- @external/blake3@ submodule, the same code the C++ services link, with the
-- SIMD back ends it selects at run time.
module Hogd.Crypto.Blake3
  ( blake3
  , blake3Xof
  , blake3Chunks
  , blake3XofChunks
  , blake3OutLen
    -- * Foreign-call policy, shared with "Hogd.Crypto.LtHash16"
  , unsafeCallLimit
  ) where

import Control.Monad (forM_)
import Data.ByteString (ByteString)
import Data.ByteString.Internal qualified as BI
import Data.ByteString.Unsafe qualified as BU
import Data.Word (Word8)
import Foreign.C.Types (CSize (..))
import Foreign.Marshal.Alloc (allocaBytesAligned)
import Foreign.Ptr (Ptr, castPtr)
import System.IO.Unsafe (unsafeDupablePerformIO)

-- | The default digest length in bytes.
blake3OutLen :: Int
blake3OutLen = 32

-- | Inputs up to this many bytes are hashed through an @unsafe@ foreign
-- call, which is cheap but keeps the garbage collector (and so every other
-- Haskell thread) waiting until it returns; BLAKE3 gets through this much in
-- a few microseconds.  Larger inputs take the @safe@ path.
unsafeCallLimit :: Int
unsafeCallLimit = 16 * 1024

foreign import ccall unsafe "hogd_crypto.h hogd_blake3_xof"
  c_xof_unsafe :: Ptr Word8 -> CSize -> Ptr Word8 -> CSize -> IO ()

foreign import ccall safe "hogd_crypto.h hogd_blake3_xof"
  c_xof_safe :: Ptr Word8 -> CSize -> Ptr Word8 -> CSize -> IO ()

foreign import ccall unsafe "hogd_crypto.h hogd_blake3_hasher_size"
  c_hasher_size :: CSize

foreign import ccall unsafe "hogd_crypto.h hogd_blake3_hasher_align"
  c_hasher_align :: CSize

foreign import ccall unsafe "hogd_crypto.h hogd_blake3_init"
  c_init :: Ptr () -> IO ()

foreign import ccall unsafe "hogd_crypto.h hogd_blake3_update"
  c_update_unsafe :: Ptr () -> Ptr Word8 -> CSize -> IO ()

foreign import ccall safe "hogd_crypto.h hogd_blake3_update"
  c_update_safe :: Ptr () -> Ptr Word8 -> CSize -> IO ()

foreign import ccall unsafe "hogd_crypto.h hogd_blake3_finalize"
  c_finalize_unsafe :: Ptr () -> Ptr Word8 -> CSize -> IO ()

foreign import ccall safe "hogd_crypto.h hogd_blake3_finalize"
  c_finalize_safe :: Ptr () -> Ptr Word8 -> CSize -> IO ()

-- | The 32-byte BLAKE3 hash of a buffer.
blake3 :: ByteString -> ByteString
blake3 = blake3Xof blake3OutLen

-- | The first @n@ bytes of BLAKE3's extended output for a buffer.  Outputs
-- of different lengths for one input are prefixes of one another, and the
-- first 32 bytes are the plain hash.
blake3Xof :: Int -> ByteString -> ByteString
blake3Xof n input
  | n < 0 = error "blake3Xof: negative output length"
  | otherwise =
      BI.unsafeCreate n $ \out ->
        BU.unsafeUseAsCStringLen input $ \(p, len) ->
          let xof = if len + n <= unsafeCallLimit then c_xof_unsafe else c_xof_safe
           in xof (castPtr p) (fromIntegral len) out (fromIntegral n)

-- | The hash of the concatenation of the chunks, without building it.
blake3Chunks :: [ByteString] -> ByteString
blake3Chunks = blake3XofChunks blake3OutLen

-- | 'blake3Xof' over the concatenation of the chunks.
blake3XofChunks :: Int -> [ByteString] -> ByteString
blake3XofChunks n chunks
  | n < 0 = error "blake3XofChunks: negative output length"
  | otherwise =
      unsafeDupablePerformIO $
        allocaBytesAligned (fromIntegral c_hasher_size) (fromIntegral c_hasher_align) $ \hasher -> do
          c_init hasher
          forM_ chunks $ \chunk ->
            BU.unsafeUseAsCStringLen chunk $ \(p, len) ->
              let update = if len <= unsafeCallLimit then c_update_unsafe else c_update_safe
               in update hasher (castPtr p) (fromIntegral len)
          BI.create n $ \out ->
            let finalize = if n <= unsafeCallLimit then c_finalize_unsafe else c_finalize_safe
             in finalize hasher out (fromIntegral n)

