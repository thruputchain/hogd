{-# LANGUAGE MagicHash #-}
{-# LANGUAGE UnboxedTuples #-}

-- | Lock-free cells for metric samples.
--
-- A metric is updated on hot paths and read only by the occasional scrape,
-- so a sample is a machine word in an unboxed array that is updated with
-- atomic primitives, as the C++ metrics use @std::atomic@.  No allocation
-- and no lock is involved in an update.
--
-- Doubles are stored as their IEEE-754 bit pattern in a word, which is why
-- this module assumes a 64-bit platform (as hogd does).
module Hogd.Metrics.Atomic
  ( AtomicArray
  , newAtomicArray
  , atomicLength
  , readCell
  , writeCell
  , addCell
  , casCell
    -- * Doubles
  , readDoubleCell
  , addDoubleCell
  ) where

import GHC.Exts
import GHC.Float (castDoubleToWord64, castWord64ToDouble)
import GHC.IO (IO (..))

-- | A fixed-length array of word-sized cells, all initially zero.
data AtomicArray = AtomicArray Int (MutableByteArray# RealWorld)

wordBytes :: Int
wordBytes = 8

-- | An array of @n@ zeroed cells.
newAtomicArray :: Int -> IO AtomicArray
newAtomicArray n = IO $ \s0 ->
  case newByteArray# bytes s0 of
    (# s1, mba #) -> case setByteArray# mba 0# bytes 0# s1 of
      s2 -> (# s2, AtomicArray n mba #)
  where
    !(I# bytes) = max 1 n * wordBytes

atomicLength :: AtomicArray -> Int
atomicLength (AtomicArray n _) = n

readCell :: AtomicArray -> Int -> IO Int
readCell (AtomicArray _ mba) (I# i) = IO $ \s ->
  case atomicReadIntArray# mba i s of
    (# s1, v #) -> (# s1, I# v #)
{-# INLINE readCell #-}

writeCell :: AtomicArray -> Int -> Int -> IO ()
writeCell (AtomicArray _ mba) (I# i) (I# v) = IO $ \s ->
  case atomicWriteIntArray# mba i v s of
    s1 -> (# s1, () #)
{-# INLINE writeCell #-}

-- | Add to a cell, wrapping on overflow.
addCell :: AtomicArray -> Int -> Int -> IO ()
addCell (AtomicArray _ mba) (I# i) (I# d) = IO $ \s ->
  case fetchAddIntArray# mba i d s of
    (# s1, _ #) -> (# s1, () #)
{-# INLINE addCell #-}

-- | Compare-and-swap; returns the value the cell held before the call, which
-- equals the expected value exactly when the swap happened.
casCell :: AtomicArray -> Int -> Int -> Int -> IO Int
casCell (AtomicArray _ mba) (I# i) (I# expected) (I# new) = IO $ \s ->
  case casIntArray# mba i expected new s of
    (# s1, v #) -> (# s1, I# v #)
{-# INLINE casCell #-}

readDoubleCell :: AtomicArray -> Int -> IO Double
readDoubleCell arr i = bitsToDouble <$> readCell arr i

-- | Add to a cell that holds a double.
addDoubleCell :: AtomicArray -> Int -> Double -> IO ()
addDoubleCell arr i d = readCell arr i >>= loop
  where
    loop old = do
      let new = doubleToBits (bitsToDouble old + d)
      seen <- casCell arr i old new
      if seen == old then pure () else loop seen

bitsToDouble :: Int -> Double
bitsToDouble = castWord64ToDouble . fromIntegral

doubleToBits :: Double -> Int
doubleToBits = fromIntegral . castDoubleToWord64
