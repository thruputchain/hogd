-- | The metrics registry.
--
-- A 'Registry' stores gauges, counters, histograms and summaries grouped by
-- component, and renders them all in the Prometheus text format.  A process
-- normally uses the one 'globalRegistry'.
--
-- Metrics are registered while a component initialises.  Keep the handle a
-- registration returns, then call 'markDoneWithInit' for the component.
-- Registering more metrics for the component after that is a bug, and a
-- component that is still initialising is left out of the scrape.
--
-- > queueDepth <- registerGauge globalRegistry ComponentDb "queue_depth"
-- >                 "Current queue depth."
-- > txCount <- registerCounter globalRegistry ComponentDb "tx_count"
-- >                 "Transactions processed."
-- > markDoneWithInit globalRegistry ComponentDb
-- >
-- > gaugeRecord queueDepth 17
-- > counterIncrement txCount
-- >
-- > text <- dumpToPrometheus globalRegistry
--
-- A metric named @queue_depth@ in component 'ComponentDb' is exposed as
-- @db_queue_depth@.
module Hogd.Metrics
  ( -- * Registry
    Registry
  , newRegistry
  , globalRegistry
  , ComponentName (..)
  , componentPrefix
  , clearRegistry
    -- * Registration
  , registerGauge
  , registerCounter
  , registerPerThreadCounter
  , registerHistogram
  , registerSummary
  , defaultSummaryQuantiles
  , markDoneWithInit
  , setDoneWithInit
  , doneWithInit
  , findGauge
    -- * Scraping
  , dumpToPrometheus
  , addScrapeHook
  , runScrapeHooks
    -- * Metric handles
  , Gauge
  , gaugeRecord
  , gaugeValue
  , Counter
  , counterIncrement
  , counterAdd
  , counterValue
  , Histogram
  , histogramRecord
  , histogramCount
  , histogramSum
  , powerOfTwoByteBounds
  , Summary
  , summaryRecord
  ) where

import Control.Monad (forM)
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Builder (Builder, byteString, toLazyByteString)
import Data.ByteString.Lazy qualified as BL
import Data.IORef
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as Map
import Data.Word (Word64)
import GHC.Stack (HasCallStack)
import Hogd.Base.Panic (check)
import Hogd.Metrics.Counter
import Hogd.Metrics.Gauge
import Hogd.Metrics.Histogram
import Hogd.Metrics.Summary
import System.IO.Unsafe (unsafePerformIO)

-- | The component a metric belongs to; its name prefixes the metric's.
data ComponentName
  = ComponentExecutor
  | ComponentDb
  | ComponentMempool
  | ComponentEvent
  | ComponentIndexer
  | ComponentAuth
  deriving (Eq, Ord, Show, Enum, Bounded)

-- | The Prometheus prefix of a component.
componentPrefix :: ComponentName -> ByteString
componentPrefix = \case
  ComponentExecutor -> "executor"
  ComponentDb -> "db"
  ComponentMempool -> "mempool"
  ComponentEvent -> "event"
  ComponentIndexer -> "indexer"
  ComponentAuth -> "auth"

data Metric
  = MetricGauge !Gauge
  | MetricCounter !Counter
  | MetricHistogram !Histogram
  | MetricSummary !Summary

data Entry = Entry
  { entryDescription :: !ByteString
  , entryMetric :: !Metric
  }

data Component = Component
  { componentDone :: !(IORef Bool)
  , componentMetrics :: !(IORef (Map ByteString Entry))
  }

data Registry = Registry
  { registryComponents :: !(Map ComponentName Component)
  , registryScrapeHooks :: !(IORef [IO ()])
  }

newRegistry :: IO Registry
newRegistry = do
  components <- forM [minBound .. maxBound] $ \name -> do
    done <- newIORef False
    metrics <- newIORef Map.empty
    pure (name, Component done metrics)
  hooks <- newIORef []
  pure (Registry (Map.fromList components) hooks)

-- | The process-wide registry.
globalRegistry :: Registry
globalRegistry = unsafePerformIO newRegistry
{-# NOINLINE globalRegistry #-}

component :: Registry -> ComponentName -> Component
component registry name = registryComponents registry Map.! name

-- | Forget every metric, every scrape hook, and every component's
-- initialisation state.  Handles obtained earlier keep working but are no
-- longer scraped.  For tests.
clearRegistry :: Registry -> IO ()
clearRegistry registry = do
  mapM_ reset (Map.elems (registryComponents registry))
  writeIORef (registryScrapeHooks registry) []
  where
    reset c = do
      writeIORef (componentDone c) False
      writeIORef (componentMetrics c) Map.empty

register :: HasCallStack => Registry -> ComponentName -> ByteString -> ByteString -> Metric -> IO ()
register registry name metricName description metric = do
  let c = component registry name
  done <- readIORef (componentDone c)
  check (not done) "metrics are registered before the component is marked done with init"
  inserted <- atomicModifyIORef' (componentMetrics c) $ \metrics ->
    if Map.member metricName metrics
      then (metrics, False)
      else (Map.insert metricName (Entry description metric) metrics, True)
  check inserted "a metric name is registered once per component"

-- | Register a gauge.  An empty description omits the @# HELP@ line.
registerGauge :: HasCallStack => Registry -> ComponentName -> ByteString -> ByteString -> IO Gauge
registerGauge registry name metricName description = do
  g <- newGauge
  register registry name metricName description (MetricGauge g)
  pure g

-- | Register a counter kept in one atomic word.
registerCounter :: HasCallStack => Registry -> ComponentName -> ByteString -> ByteString -> IO Counter
registerCounter registry name metricName description = do
  c <- newCounter CounterAtomic
  register registry name metricName description (MetricCounter c)
  pure c

-- | Register a counter that many threads increment at once.
registerPerThreadCounter
  :: HasCallStack => Registry -> ComponentName -> ByteString -> ByteString -> IO Counter
registerPerThreadCounter registry name metricName description = do
  c <- newCounter CounterPerThread
  register registry name metricName description (MetricCounter c)
  pure c

-- | Register a histogram.  The upper bounds must be finite and strictly
-- increasing; @+Inf@ is implied.
registerHistogram
  :: HasCallStack => Registry -> ComponentName -> ByteString -> ByteString -> [Double] -> IO Histogram
registerHistogram registry name metricName description upperBounds = do
  h <- newHistogram upperBounds
  register registry name metricName description (MetricHistogram h)
  pure h

-- | The quantiles a summary reports unless told otherwise.
defaultSummaryQuantiles :: [Double]
defaultSummaryQuantiles = [0.5, 0.9, 0.99]

-- | @registerSummary registry component name description min max numBuckets
-- quantiles@.  Samples are bucketed into @numBuckets@ equal buckets over
-- @(min, max]@, and each quantile is reported as the upper edge of the
-- bucket it falls in.
registerSummary
  :: HasCallStack
  => Registry
  -> ComponentName
  -> ByteString
  -> ByteString
  -> Word64
  -> Word64
  -> Int
  -> [Double]
  -> IO Summary
registerSummary registry name metricName description lo hi numBuckets quantiles = do
  s <- newSummary lo hi numBuckets quantiles
  register registry name metricName description (MetricSummary s)
  pure s

-- | Declare that a component has registered all its metrics.  From then on
-- they are scraped, and registering another is a bug.
markDoneWithInit :: HasCallStack => Registry -> ComponentName -> IO ()
markDoneWithInit registry name = setDoneWithInit registry name True

-- | Set a component's initialisation state.  The state must change:
-- marking a component done twice is a bug.
setDoneWithInit :: HasCallStack => Registry -> ComponentName -> Bool -> IO ()
setDoneWithInit registry name mark = do
  changed <- atomicModifyIORef' (componentDone (component registry name)) $ \done ->
    (if done == mark then done else mark, done /= mark)
  check changed "a component's init state changes when it is marked"

doneWithInit :: Registry -> ComponentName -> IO Bool
doneWithInit registry name = readIORef (componentDone (component registry name))

-- | The gauge registered under a name, if there is one.  The component must
-- be done with init, after which its metrics no longer change.
findGauge :: HasCallStack => Registry -> ComponentName -> ByteString -> IO (Maybe Gauge)
findGauge registry name metricName = do
  let c = component registry name
  done <- readIORef (componentDone c)
  check done "find_gauge requires a component that is done with init"
  metrics <- readIORef (componentMetrics c)
  pure $ case entryMetric <$> Map.lookup metricName metrics of
    Just (MetricGauge g) -> Just g
    _ -> Nothing

-- | Run an action before every scrape served through
-- 'Hogd.Metrics.Shared.addHealthMetricsRoutes', to refresh gauges that
-- mirror state held elsewhere.  Hooks run in the order they were added.
addScrapeHook :: Registry -> IO () -> IO ()
addScrapeHook registry hook =
  atomicModifyIORef' (registryScrapeHooks registry) (\hooks -> (hooks ++ [hook], ()))

runScrapeHooks :: Registry -> IO ()
runScrapeHooks registry = readIORef (registryScrapeHooks registry) >>= sequence_

-- | Every metric of every initialised component in the Prometheus text
-- format: components in declaration order, metrics by name.
--
-- A component that is still initialising is absent from the scrape;
-- monitoring can alert on the expected series being absent to catch a
-- component that never came up.
dumpToPrometheus :: Registry -> IO ByteString
dumpToPrometheus registry = do
  parts <- forM (Map.toList (registryComponents registry)) $ \(name, c) -> do
    done <- readIORef (componentDone c)
    if not done
      then pure mempty
      else do
        metrics <- readIORef (componentMetrics c)
        mconcat <$> mapM (dumpEntry name) (Map.toList metrics)
  pure (BL.toStrict (toLazyByteString (mconcat parts)))

dumpEntry :: ComponentName -> (ByteString, Entry) -> IO Builder
dumpEntry name (metricName, entry) = do
  samples <- case metric of
    MetricGauge g -> gaugeDump g fullName
    MetricCounter c -> counterDump c fullName
    MetricHistogram h -> histogramDump h fullName
    -- The C++ ends a summary's samples with a blank line.
    MetricSummary s -> (<> "\n") <$> summaryDump s fullName
  pure (help <> "# TYPE " <> fullName <> " " <> typeName <> "\n" <> samples)
  where
    metric = entryMetric entry
    description = entryDescription entry
    fullName = byteString (componentPrefix name) <> "_" <> byteString metricName
    help
      | BS.null description = mempty
      | otherwise = "# HELP " <> fullName <> " " <> byteString description <> "\n"
    typeName = case metric of
      MetricGauge _ -> "gauge"
      MetricCounter _ -> "counter"
      MetricHistogram _ -> "histogram"
      MetricSummary _ -> "summary"
