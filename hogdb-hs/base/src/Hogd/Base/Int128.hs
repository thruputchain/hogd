-- | 128-bit integers with the arithmetic hogd's C++ uses for token amounts
-- (@int128_t@ / @uint128_t@): two's-complement, wrapping on overflow, with
-- explicit overflow-detecting operations where the callers need them.
--
-- The representation is a range-normalised 'Integer'.  Values this size sit
-- in one or two machine words, so the arithmetic is cheap, and keeping the
-- wrap in one place ('wrapI', 'wrapW') makes the semantics easy to audit.
module Hogd.Base.Int128
  ( Int128
  , Word128
  , int128Min
  , int128Max
  , word128Max
  , overflowingAdd
  , overflowingSub
  , overflowingMul
  , wrappingAdd
  , wrappingSub
  , int128ToWord128
  , word128ToInt128
    -- * Limbs
  , int128FromHiLo
  , int128HiLo
  , word128FromHiLo
  , word128HiLo
  ) where

import Data.Bits
import Data.Int (Int64)
import Data.Word (Word64)

newtype Int128 = Int128 Integer
  deriving (Eq, Ord)

newtype Word128 = Word128 Integer
  deriving (Eq, Ord)

two127, two128, two64 :: Integer
two127 = bit 127
two128 = bit 128
two64 = bit 64

wrapI :: Integer -> Int128
wrapI n
  | n >= negate two127 && n < two127 = Int128 n
  | otherwise =
      let m = n .&. (two128 - 1)
       in Int128 (if m >= two127 then m - two128 else m)
{-# INLINE wrapI #-}

wrapW :: Integer -> Word128
wrapW n
  | n >= 0 && n < two128 = Word128 n
  | otherwise = Word128 (n .&. (two128 - 1))
{-# INLINE wrapW #-}

int128Min, int128Max :: Int128
int128Min = Int128 (negate two127)
int128Max = Int128 (two127 - 1)

word128Max :: Word128
word128Max = Word128 (two128 - 1)

instance Show Int128 where
  showsPrec p (Int128 n) = showsPrec p n

instance Show Word128 where
  showsPrec p (Word128 n) = showsPrec p n

instance Bounded Int128 where
  minBound = int128Min
  maxBound = int128Max

instance Bounded Word128 where
  minBound = Word128 0
  maxBound = word128Max

instance Num Int128 where
  Int128 a + Int128 b = wrapI (a + b)
  Int128 a - Int128 b = wrapI (a - b)
  Int128 a * Int128 b = wrapI (a * b)
  negate (Int128 a) = wrapI (negate a)
  abs (Int128 a) = wrapI (abs a)
  signum (Int128 a) = Int128 (signum a)
  fromInteger = wrapI

instance Num Word128 where
  Word128 a + Word128 b = wrapW (a + b)
  Word128 a - Word128 b = wrapW (a - b)
  Word128 a * Word128 b = wrapW (a * b)
  negate (Word128 a) = wrapW (negate a)
  abs = id
  signum (Word128 a) = Word128 (signum a)
  fromInteger = wrapW

instance Real Int128 where
  toRational (Int128 a) = toRational a

instance Real Word128 where
  toRational (Word128 a) = toRational a

instance Enum Int128 where
  toEnum = fromIntegral
  fromEnum (Int128 a) = fromInteger a

instance Enum Word128 where
  toEnum = fromIntegral
  fromEnum (Word128 a) = fromInteger a

-- | Division truncates toward zero for 'quot'/'rem', as in C++.
instance Integral Int128 where
  toInteger (Int128 a) = a
  quotRem (Int128 a) (Int128 b) = let (q, r) = quotRem a b in (wrapI q, wrapI r)
  divMod (Int128 a) (Int128 b) = let (q, r) = divMod a b in (wrapI q, wrapI r)

instance Integral Word128 where
  toInteger (Word128 a) = a
  quotRem (Word128 a) (Word128 b) = let (q, r) = quotRem a b in (Word128 q, Word128 r)
  divMod = quotRem

-- | The sum, and whether it overflowed (the sum is then the wrapped value).
overflowingAdd :: Int128 -> Int128 -> (Int128, Bool)
overflowingAdd (Int128 a) (Int128 b) = checked (a + b)

overflowingSub :: Int128 -> Int128 -> (Int128, Bool)
overflowingSub (Int128 a) (Int128 b) = checked (a - b)

overflowingMul :: Int128 -> Int128 -> (Int128, Bool)
overflowingMul (Int128 a) (Int128 b) = checked (a * b)

checked :: Integer -> (Int128, Bool)
checked n = (wrapI n, n < negate two127 || n >= two127)

wrappingAdd, wrappingSub :: Int128 -> Int128 -> Int128
wrappingAdd = (+)
wrappingSub = (-)

-- | Reinterpret the bits, as a C++ cast between the two types does.
int128ToWord128 :: Int128 -> Word128
int128ToWord128 (Int128 a) = wrapW a

word128ToInt128 :: Word128 -> Int128
word128ToInt128 (Word128 a) = wrapI a

int128FromHiLo :: Int64 -> Word64 -> Int128
int128FromHiLo hi lo = Int128 (toInteger hi * two64 + toInteger lo)

int128HiLo :: Int128 -> (Int64, Word64)
int128HiLo (Int128 a) = (fromInteger (a `shiftR` 64), fromInteger (a .&. (two64 - 1)))

word128FromHiLo :: Word64 -> Word64 -> Word128
word128FromHiLo hi lo = Word128 (toInteger hi * two64 + toInteger lo)

word128HiLo :: Word128 -> (Word64, Word64)
word128HiLo (Word128 a) = (fromInteger (a `shiftR` 64), fromInteger (a .&. (two64 - 1)))
