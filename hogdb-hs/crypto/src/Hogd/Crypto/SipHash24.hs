-- | SipHash-2-4 with an explicit key.
--
-- The C++ services mostly use SipHash with a random per-process key to seed
-- hash tables, which never leaves the process and needs no counterpart here.
-- The exception is shard routing (@hogd/db_shard_routing/shard_routing.h@):
-- the shard that holds an address is @sipHash24 0 0 address `mod` shards@,
-- and every process of a validator must agree on it.  This module is that
-- function, the standard SipHash-2-4 with a 64-bit result.
module Hogd.Crypto.SipHash24
  ( sipHash24
  ) where

import Data.Bits
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Unsafe qualified as BU
import Data.Word (Word64)

data State = State !Word64 !Word64 !Word64 !Word64

sipRound :: State -> State
sipRound (State v0 v1 v2 v3) =
  let a0 = v0 + v1
      a1 = rotateL v1 13 `xor` a0
      b0 = rotateL a0 32
      a2 = v2 + v3
      a3 = rotateL v3 16 `xor` a2
      c0 = b0 + a3
      b3 = rotateL a3 21 `xor` c0
      b2 = a2 + a1
      b1 = rotateL a1 17 `xor` b2
      c2 = rotateL b2 32
   in State c0 b1 c2 b3
{-# INLINE sipRound #-}

-- | Absorb one 64-bit message word: two rounds.
absorb :: State -> Word64 -> State
absorb (State v0 v1 v2 v3) m =
  let State w0 w1 w2 w3 = sipRound (sipRound (State v0 v1 v2 (v3 `xor` m)))
   in State (w0 `xor` m) w1 w2 w3
{-# INLINE absorb #-}

-- | Up to eight bytes starting at an offset, as a little-endian word.
wordAt :: ByteString -> Int -> Int -> Word64
wordAt bytes off count = go (count - 1) 0
  where
    go i !acc
      | i < 0 = acc
      | otherwise = go (i - 1) ((acc `shiftL` 8) .|. fromIntegral (BU.unsafeIndex bytes (off + i)))
{-# INLINE wordAt #-}

-- | @sipHash24 k0 k1 message@: SipHash-2-4 under the 128-bit key whose
-- little-endian halves are @k0@ and @k1@.
sipHash24 :: Word64 -> Word64 -> ByteString -> Word64
sipHash24 k0 k1 message = finish (blocks 0 initial)
  where
    len = BS.length message
    whole = len - len `rem` 8
    initial =
      State
        (k0 `xor` 0x736f6d6570736575)
        (k1 `xor` 0x646f72616e646f6d)
        (k0 `xor` 0x6c7967656e657261)
        (k1 `xor` 0x7465646279746573)
    blocks !off !st
      | off < whole = blocks (off + 8) (absorb st (wordAt message off 8))
      | otherwise = st
    -- The final word carries the leftover bytes and the length modulo 256.
    final = wordAt message whole (len - whole) .|. (fromIntegral len `shiftL` 56)
    finish st =
      let State v0 v1 v2 v3 = absorb st final
          State w0 w1 w2 w3 =
            sipRound (sipRound (sipRound (sipRound (State v0 v1 (v2 `xor` 0xff) v3))))
       in w0 `xor` w1 `xor` w2 `xor` w3
