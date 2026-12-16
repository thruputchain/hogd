-- | Conversions between native integers and their XDR forms
-- (@hogd/base/xdr_util.h@).
module Hogdb.XdrUtil
  ( int128ToXdr
  , int128FromXdr
  , word128ToXdr
  , word128FromXdr
  , int128ToXdrBytes
  , int128FromXdrBytes
  , int128XdrSize
  ) where

import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Hogd.Base.Bytes
import Hogd.Base.Int128
import Hogd.Protocol

int128ToXdr :: Int128 -> Int128_xdr
int128ToXdr v = let (hi, lo) = int128HiLo v in Int128_xdr {highbits = hi, lowbits = lo}

int128FromXdr :: Int128_xdr -> Int128
int128FromXdr x = int128FromHiLo x.highbits x.lowbits

word128ToXdr :: Word128 -> Uint128_xdr
word128ToXdr v = let (hi, lo) = word128HiLo v in Uint128_xdr {highbits = hi, lowbits = lo}

word128FromXdr :: Uint128_xdr -> Word128
word128FromXdr x = word128FromHiLo x.highbits x.lowbits

-- | The width of a persisted 128-bit integer row.
int128XdrSize :: Int
int128XdrSize = 16

-- | The 16 bytes hog_db persists (and hashes into the state hash) for a
-- nonnegative integer or a balance: both limbs big-endian, high first.
int128ToXdrBytes :: Int128 -> ByteString
int128ToXdrBytes v =
  let (hi, lo) = int128HiLo v in putBE64 (fromIntegral hi) <> putBE64 lo

-- | The inverse of 'int128ToXdrBytes'.  The input must be 16 bytes.
int128FromXdrBytes :: ByteString -> Int128
int128FromXdrBytes b
  | BS.length b /= int128XdrSize = error "int128FromXdrBytes: not 16 bytes"
  | otherwise = int128FromHiLo (fromIntegral (getBE64 b 0)) (getBE64 b 8)
