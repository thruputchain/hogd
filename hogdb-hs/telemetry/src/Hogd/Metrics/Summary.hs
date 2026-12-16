-- | A summary: configured quantiles estimated from equal-width buckets, with
-- a running sum and count.
--
-- A quantile is reported as the upper edge of the bucket that contains it, so
-- its resolution is the bucket width chosen at registration.
module Hogd.Metrics.Summary
  ( Summary
  , newSummary
  , summaryRecord
  , summaryCount
  , summarySum
  , summaryQuantileUpperBound
  , summaryDump
  ) where

import Data.ByteString.Builder (Builder, string7, word64Dec)
import Data.Word (Word64)
import GHC.Stack (HasCallStack)
import Hogd.Base.Panic (check)
import Hogd.Metrics.Atomic
import Hogd.Metrics.Format
import Hogd.Metrics.Histogram

data Summary = Summary
  { sBuckets :: !(LinearBuckets Word64)
  , sQuantiles :: ![Double]
  , sSum :: !AtomicArray
  }

-- | @newSummary min max numBuckets quantiles@.  The quantiles must be
-- non-empty, sorted, and within @[0, 1]@.
newSummary :: HasCallStack => Word64 -> Word64 -> Int -> [Double] -> IO Summary
newSummary lo hi numBuckets quantiles = do
  check (not (null quantiles)) "summary has at least one quantile"
  check (and (zipWith (<=) quantiles (drop 1 quantiles))) "summary quantiles are sorted"
  check (all (\q -> q >= 0 && q <= 1) quantiles) "summary quantiles are within [0, 1]"
  buckets <- newLinearBuckets lo hi numBuckets
  total <- newAtomicArray 1
  pure Summary {sBuckets = buckets, sQuantiles = quantiles, sSum = total}

summaryRecord :: Summary -> Word64 -> IO ()
summaryRecord s val = do
  bucketsAdd (sBuckets s) val
  addDoubleCell (sSum s) 0 (fromIntegral val)

summaryCount :: Summary -> IO Word64
summaryCount = bucketsCount . sBuckets

summarySum :: Summary -> IO Double
summarySum s = readDoubleCell (sSum s) 0

summaryQuantileUpperBound :: HasCallStack => Summary -> Double -> IO String
summaryQuantileUpperBound = quantileUpperBound . sBuckets

-- | The sample lines for a scrape.
summaryDump :: Summary -> Builder -> IO Builder
summaryDump s name = do
  quantileLines <- mapM quantileLine (sQuantiles s)
  total <- summarySum s
  count <- summaryCount s
  pure $
    mconcat quantileLines
      <> name <> "_sum " <> string7 (formatDouble total) <> "\n"
      <> name <> "_count " <> word64Dec count <> "\n"
  where
    quantileLine q = do
      bound <- quantileUpperBound (sBuckets s) q
      pure $
        name <> "{quantile=\"" <> string7 (formatDouble q) <> "\"} " <> string7 bound <> "\n"
