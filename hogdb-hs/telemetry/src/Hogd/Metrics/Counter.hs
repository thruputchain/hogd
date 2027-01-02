-- | A counter: an unsigned 64-bit total that only grows (and wraps, as
-- @uint64_t@ does).
--
-- The C++ registry offers two storage strategies with the same observable
-- value: one atomic word, or a per-thread shard for counters that many
-- threads bump at once.  The second is kept here as a counter striped across
-- the runtime's capabilities, so concurrent increments rarely touch the same
-- cache line.
module Hogd.Metrics.Counter
  ( Counter
  , CounterStorage (..)
  , newCounter
  , counterAdd
  , counterIncrement
  , counterValue
  , counterDump
  ) where

import Control.Concurrent (getNumCapabilities, myThreadId, threadCapability)
import Data.ByteString.Builder (Builder, char7, word64Dec)
import Data.Word (Word64)
import Hogd.Metrics.Atomic

data CounterStorage
  = CounterAtomic    -- ^ One shared word.
  | CounterPerThread -- ^ One word per capability, summed on read.
  deriving (Eq, Show)

data Counter
  = AtomicCounter !AtomicArray
  | StripedCounter !Int !AtomicArray

-- Cells between two stripes: 64 bytes, so stripes do not share a cache line.
stripeSpacing :: Int
stripeSpacing = 8

newCounter :: CounterStorage -> IO Counter
newCounter CounterAtomic = AtomicCounter <$> newAtomicArray 1
newCounter CounterPerThread = do
  stripes <- max 1 <$> getNumCapabilities
  StripedCounter stripes <$> newAtomicArray (stripes * stripeSpacing)

counterAdd :: Counter -> Word64 -> IO ()
counterAdd (AtomicCounter cell) delta = addCell cell 0 (fromIntegral delta)
counterAdd (StripedCounter stripes cells) delta = do
  (cap, _) <- threadCapability =<< myThreadId
  addCell cells ((cap `mod` stripes) * stripeSpacing) (fromIntegral delta)
{-# INLINE counterAdd #-}

counterIncrement :: Counter -> IO ()
counterIncrement c = counterAdd c 1
{-# INLINE counterIncrement #-}

counterValue :: Counter -> IO Word64
counterValue (AtomicCounter cell) = fromIntegral <$> readCell cell 0
counterValue (StripedCounter stripes cells) = go 0 0
  where
    go i !acc
      | i >= stripes = pure acc
      | otherwise = do
          v <- readCell cells (i * stripeSpacing)
          go (i + 1) (acc + fromIntegral v)

counterDump :: Counter -> Builder -> IO Builder
counterDump c name = do
  v <- counterValue c
  pure (name <> char7 ' ' <> word64Dec v <> char7 '\n')
