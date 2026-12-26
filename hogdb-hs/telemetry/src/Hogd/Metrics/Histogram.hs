-- | Histograms.
--
-- 'Histogram' is the Prometheus histogram the registry hands out: explicit,
-- inclusive upper bounds, a running sum, and an implied @+Inf@ bucket.
--
-- 'LinearBuckets' is the older equal-width bucketing (@HistogramBuckets@ in
-- the C++), kept because summaries estimate their quantiles from it.
module Hogd.Metrics.Histogram
  ( -- * Prometheus histograms
    Histogram
  , newHistogram
  , histogramRecord
  , histogramCount
  , histogramSum
  , histogramDump
  , powerOfTwoByteBounds
    -- * Equal-width buckets
  , LinearBuckets
  , BucketValue (..)
  , newLinearBuckets
  , bucketsAdd
  , bucketCount
  , underflowCount
  , overflowCount
  , bucketsCount
  , quantileUpperBound
  , bucketsDump
  ) where

import Data.Array.Unboxed (UArray, bounds, listArray, (!))
import Data.ByteString.Builder (Builder, string7, word64Dec)
import Data.Word (Word64)
import GHC.Stack (HasCallStack)
import Hogd.Base.Panic (check)
import Hogd.Metrics.Atomic
import Hogd.Metrics.Format

-- | A histogram over fixed upper bounds.  Record values in base units
-- (seconds, bytes).
data Histogram = Histogram
  { hBounds :: !(UArray Int Double)
  , hLabels :: ![String]
    -- ^ The @le@ label of each bound, formatted once at registration.
  , hBuckets :: !AtomicArray
    -- ^ One count per bound, then one for observations above the last bound.
  , hSum :: !AtomicArray
  }

-- The buffer the C++ formats a bound into; a bound that does not fit is
-- rejected at registration rather than on the first scrape.
maxBoundLabelLength :: Int
maxBoundLabelLength = 64

-- | A histogram with the given upper bounds, which must be non-empty, finite
-- and strictly increasing.
newHistogram :: HasCallStack => [Double] -> IO Histogram
newHistogram upperBounds = do
  check (not (null upperBounds)) "histogram has at least one upper bound"
  check (all isFinite upperBounds) "histogram upper bounds are finite"
  check (and (zipWith (<) upperBounds (drop 1 upperBounds)))
    "histogram upper bounds are strictly increasing"
  let labels = map formatFixed upperBounds
  check (all ((<= maxBoundLabelLength) . length) labels)
    "histogram upper bounds are printable in fixed point"
  buckets <- newAtomicArray (n + 1)
  total <- newAtomicArray 1
  pure
    Histogram
      { hBounds = listArray (0, n - 1) upperBounds
      , hLabels = labels
      , hBuckets = buckets
      , hSum = total
      }
  where
    n = length upperBounds
    isFinite d = not (isNaN d || isInfinite d)

-- | Record one observation.  NaN belongs to no bucket and would poison the
-- sum, so it is dropped.
histogramRecord :: Histogram -> Double -> IO ()
histogramRecord h value
  | isNaN value = pure ()
  | otherwise = do
      addCell (hBuckets h) (lowerBound (hBounds h) value) 1
      addDoubleCell (hSum h) 0 value

-- The index of the first bound that is not below the value, or the number of
-- bounds when there is none.
lowerBound :: UArray Int Double -> Double -> Int
lowerBound arr value = go lo0 (hi0 + 1)
  where
    (lo0, hi0) = bounds arr
    go lo hi
      | lo >= hi = lo
      | arr ! mid < value = go (mid + 1) hi
      | otherwise = go lo mid
      where
        mid = (lo + hi) `div` 2

histogramCount :: Histogram -> IO Word64
histogramCount h = sum <$> mapM (bucketAt h) [0 .. atomicLength (hBuckets h) - 1]

histogramSum :: Histogram -> IO Double
histogramSum h = readDoubleCell (hSum h) 0

bucketAt :: Histogram -> Int -> IO Word64
bucketAt h i = fromIntegral <$> readCell (hBuckets h) i

-- | The sample lines for a scrape.  @_count@ is derived from the same bucket
-- reads as the @+Inf@ bucket, so a concurrent record can never make the two
-- disagree.
histogramDump :: Histogram -> Builder -> IO Builder
histogramDump h name = do
  counts <- mapM (bucketAt h) [0 .. atomicLength (hBuckets h) - 1]
  total <- histogramSum h
  let cumulative = drop 1 (scanl (+) 0 counts)
      overall = if null cumulative then 0 else last cumulative
      line label count =
        name <> "_bucket{le=\"" <> string7 label <> "\"} " <> word64Dec count <> "\n"
  pure $
    mconcat (zipWith line (hLabels h) cumulative)
      <> line "+Inf" overall
      <> name <> "_sum " <> string7 (formatDouble total) <> "\n"
      <> name <> "_count " <> word64Dec overall <> "\n"

-- | Histogram upper bounds for byte sizes: powers of two from 1 KiB through
-- 512 MiB.
powerOfTwoByteBounds :: [Double]
powerOfTwoByteBounds = [2 ^ k | k <- [10 .. 29 :: Int]]

-- | The sample types 'LinearBuckets' is used with.
class (Ord a, Num a) => BucketValue a where
  bucketToDouble :: a -> Double
  -- | The value as @std::format("{}")@ prints it.
  bucketFormat :: a -> String

instance BucketValue Double where
  bucketToDouble = id
  bucketFormat = formatDouble

instance BucketValue Int where
  bucketToDouble = fromIntegral
  bucketFormat = show

instance BucketValue Word64 where
  bucketToDouble = fromIntegral
  bucketFormat = show

-- | @numBuckets@ equal-width buckets over @(min, max]@.  Each bucket excludes
-- its lower edge and includes its upper edge; values at or below @min@ count
-- as underflow and values above @max@ as overflow.
data LinearBuckets a = LinearBuckets
  { lbMin :: !a
  , lbMax :: !a
  , lbDelta :: !Double
  , lbBuckets :: !Int
  , lbCells :: !AtomicArray
    -- ^ The buckets, then the underflow and overflow counts.
  }

newLinearBuckets :: BucketValue a => a -> a -> Int -> IO (LinearBuckets a)
newLinearBuckets lo hi numBuckets = do
  cells <- newAtomicArray (numBuckets + 2)
  pure
    LinearBuckets
      { lbMin = lo
      , lbMax = hi
      , lbDelta = bucketToDouble (hi - lo) / fromIntegral numBuckets
      , lbBuckets = numBuckets
      , lbCells = cells
      }

bucketsAdd :: BucketValue a => LinearBuckets a -> a -> IO ()
bucketsAdd lb val
  | val <= lbMin lb = addCell (lbCells lb) (lbBuckets lb) 1
  | val > lbMax lb = addCell (lbCells lb) (lbBuckets lb + 1) 1
  | otherwise = addCell (lbCells lb) idx 1
  where
    raw = ceiling (bucketToDouble (val - lbMin lb) / lbDelta lb) - 1 :: Int
    -- Rounding in the division must not carry the top edge past the last
    -- bucket.
    idx = max 0 (min (lbBuckets lb - 1) raw)

cellCount :: LinearBuckets a -> Int -> IO Word64
cellCount lb i = fromIntegral <$> readCell (lbCells lb) i

bucketCount :: LinearBuckets a -> Int -> IO Word64
bucketCount = cellCount

underflowCount :: LinearBuckets a -> IO Word64
underflowCount lb = cellCount lb (lbBuckets lb)

overflowCount :: LinearBuckets a -> IO Word64
overflowCount lb = cellCount lb (lbBuckets lb + 1)

bucketsCount :: LinearBuckets a -> IO Word64
bucketsCount lb = sum <$> mapM (cellCount lb) [0 .. lbBuckets lb + 1]

bucketUpperBound :: BucketValue a => LinearBuckets a -> Int -> Double
bucketUpperBound lb idx = bucketToDouble (lbMin lb) + fromIntegral (idx + 1) * lbDelta lb

-- | The upper edge of the bucket that holds the given quantile, as text:
-- @NaN@ when nothing was recorded, @+Inf@ when the quantile lies in the
-- overflow.
quantileUpperBound :: (HasCallStack, BucketValue a) => LinearBuckets a -> Double -> IO String
quantileUpperBound lb quantile = do
  check (quantile >= 0 && quantile <= 1) "quantile is within [0, 1]"
  total <- bucketsCount lb
  under <- underflowCount lb
  counts <- mapM (bucketCount lb) [0 .. lbBuckets lb - 1]
  let target = max 1 (ceiling (quantile * fromIntegral total) :: Word64)
      cumulative = drop 1 (scanl (+) under counts)
      reached = [i | (i, c) <- zip [0 ..] cumulative, c >= target]
  pure $
    if total == 0
      then "NaN"
      else
        if under >= target
          then bucketFormat (lbMin lb)
          else case reached of
            i : _ -> formatDouble (bucketUpperBound lb i)
            [] -> "+Inf"

-- | The buckets as cumulative Prometheus @_bucket@ lines and a @_count@.
bucketsDump :: BucketValue a => LinearBuckets a -> Builder -> IO Builder
bucketsDump lb name = do
  under <- underflowCount lb
  over <- overflowCount lb
  counts <- mapM (bucketCount lb) [0 .. lbBuckets lb - 1]
  let cumulative = drop 1 (scanl (+) under counts)
      overall = (if null cumulative then under else last cumulative) + over
      line label count =
        name <> "_bucket{le=\"" <> string7 label <> "\"} " <> word64Dec count <> "\n"
      edges = [formatDouble (bucketUpperBound lb i) | i <- [0 .. lbBuckets lb - 1]]
  pure $
    line (bucketFormat (lbMin lb)) under
      <> mconcat (zipWith line edges cumulative)
      <> line "+Inf" overall
      <> name <> "_count " <> word64Dec overall <> "\n"
