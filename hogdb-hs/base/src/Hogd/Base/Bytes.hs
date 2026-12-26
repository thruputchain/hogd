-- | Small byte-string helpers: fixed-width little/big-endian integers, hex,
-- and the unpadded URL-safe base64 used when printing addresses.
module Hogd.Base.Bytes
  ( putLE16, putLE32, putLE64
  , putBE32, putBE64
  , getLE16, getLE32, getLE64
  , getBE32, getBE64
  , encodeHex
  , decodeHex
  , encodeBase64
  , encodeBase64Url
  ) where

import Data.Bits
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Char8 qualified as BC
import Data.ByteString.Unsafe qualified as BU
import Data.Char (isHexDigit, ord)
import Data.Word

putLE16 :: Word16 -> ByteString
putLE16 w = BS.pack [fromIntegral w, fromIntegral (w `shiftR` 8)]

putLE32 :: Word32 -> ByteString
putLE32 w = BS.pack [fromIntegral (w `shiftR` s) | s <- [0, 8, 16, 24]]

putLE64 :: Word64 -> ByteString
putLE64 w = BS.pack [fromIntegral (w `shiftR` s) | s <- [0, 8 .. 56]]

putBE32 :: Word32 -> ByteString
putBE32 w = BS.pack [fromIntegral (w `shiftR` s) | s <- [24, 16, 8, 0]]

putBE64 :: Word64 -> ByteString
putBE64 w = BS.pack [fromIntegral (w `shiftR` s) | s <- [56, 48 .. 0]]

-- | Read a fixed-width integer at a byte offset.  The caller guarantees the
-- bytes are present.
getLE16 :: ByteString -> Int -> Word16
getLE16 b o = le b o 2

getLE32 :: ByteString -> Int -> Word32
getLE32 b o = le b o 4

getLE64 :: ByteString -> Int -> Word64
getLE64 b o = le b o 8

getBE32 :: ByteString -> Int -> Word32
getBE32 b o = be b o 4

getBE64 :: ByteString -> Int -> Word64
getBE64 b o = be b o 8

le :: (Bits a, Num a) => ByteString -> Int -> Int -> a
le b o n = go (n - 1) 0
  where
    go i !acc
      | i < 0 = acc
      | otherwise = go (i - 1) ((acc `shiftL` 8) .|. fromIntegral (BU.unsafeIndex b (o + i)))
{-# INLINE le #-}

be :: (Bits a, Num a) => ByteString -> Int -> Int -> a
be b o n = go 0 0
  where
    go i !acc
      | i >= n = acc
      | otherwise = go (i + 1) ((acc `shiftL` 8) .|. fromIntegral (BU.unsafeIndex b (o + i)))
{-# INLINE be #-}

hexDigits :: ByteString
hexDigits = "0123456789abcdef"

encodeHex :: ByteString -> String
encodeHex = concatMap byte . BS.unpack
  where
    byte w = [digit (w `shiftR` 4), digit (w .&. 15)]
    digit n = BC.index hexDigits (fromIntegral n)

-- | Decode an even-length string of hex digits; 'Nothing' otherwise.
decodeHex :: String -> Maybe ByteString
decodeHex s
  | odd (length s) || not (all isHexDigit s) = Nothing
  | otherwise = Just (BS.pack (pairs s))
  where
    pairs (a : b : rest) = fromIntegral (nibble a * 16 + nibble b) : pairs rest
    pairs _ = []
    nibble c
      | c >= '0' && c <= '9' = ord c - ord '0'
      | c >= 'a' && c <= 'f' = ord c - ord 'a' + 10
      | otherwise = ord c - ord 'A' + 10

-- | Base64 without padding: six bits per character, most significant
-- first, the final group zero-filled.
encodeBase64 :: ByteString -> String
encodeBase64 = base64With (['A' .. 'Z'] ++ ['a' .. 'z'] ++ ['0' .. '9'] ++ "+/")

-- | 'encodeBase64' with the URL-safe alphabet.
encodeBase64Url :: ByteString -> String
encodeBase64Url = base64With (['A' .. 'Z'] ++ ['a' .. 'z'] ++ ['0' .. '9'] ++ "-_")

base64With :: String -> ByteString -> String
base64With alphabet = go . BS.unpack
  where
    ch :: Word32 -> Char
    ch n = alphabet !! fromIntegral (n .&. 63)
    go (a : b : c : rest) =
      let n = (fromIntegral a `shiftL` 16) .|. (fromIntegral b `shiftL` 8) .|. fromIntegral c :: Word32
       in ch (n `shiftR` 18) : ch (n `shiftR` 12) : ch (n `shiftR` 6) : ch n : go rest
    go [a, b] =
      let n = (fromIntegral a `shiftL` 16) .|. (fromIntegral b `shiftL` 8) :: Word32
       in [ch (n `shiftR` 18), ch (n `shiftR` 12), ch (n `shiftR` 6)]
    go [a] =
      let n = fromIntegral a `shiftL` 16 :: Word32
       in [ch (n `shiftR` 18), ch (n `shiftR` 12)]
    go [] = []
