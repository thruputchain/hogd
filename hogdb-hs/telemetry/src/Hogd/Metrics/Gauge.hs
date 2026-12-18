-- | A gauge: a signed sample that is overwritten on every record.
module Hogd.Metrics.Gauge
  ( Gauge
  , newGauge
  , gaugeRecord
  , gaugeValue
  , gaugeDump
  ) where

import Data.ByteString.Builder (Builder, char7, intDec)
import Hogd.Metrics.Atomic

newtype Gauge = Gauge AtomicArray

newGauge :: IO Gauge
newGauge = Gauge <$> newAtomicArray 1

gaugeRecord :: Gauge -> Int -> IO ()
gaugeRecord (Gauge cell) = writeCell cell 0
{-# INLINE gaugeRecord #-}

gaugeValue :: Gauge -> IO Int
gaugeValue (Gauge cell) = readCell cell 0

-- | The sample lines for a scrape, under the fully qualified metric name.
gaugeDump :: Gauge -> Builder -> IO Builder
gaugeDump g name = do
  v <- gaugeValue g
  pure (name <> char7 ' ' <> intDec v <> char7 '\n')
