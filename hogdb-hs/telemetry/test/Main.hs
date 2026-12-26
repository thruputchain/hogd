module Main (main) where

import Control.Concurrent
import Control.Exception
import Control.Monad
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Char8 qualified as BC
import Data.ByteString.Builder (toLazyByteString)
import Data.ByteString.Lazy qualified as BL
import Data.Int (Int64)
import Data.List (isInfixOf)
import Data.Time.Calendar (fromGregorian)
import Data.Time.Clock (UTCTime (..), picosecondsToDiffTime)
import Data.Word
import Hogd.Base.Panic
import Hogd.Health
import Hogd.Http
import Hogd.Metrics
import Hogd.Metrics.Format
import Hogd.Metrics.Histogram
import Hogd.Metrics.Process
import Hogd.Metrics.Shared
import Hogd.Metrics.Summary
import Network.Socket
import Network.Socket.ByteString (recv, sendAll)
import System.Posix.Process (getProcessID)
import System.Timeout (timeout)
import Test.Tasty
import Test.Tasty.HUnit
import Test.Tasty.QuickCheck (testProperty, (===))
import Test.Tasty.Runners (NumThreads (..))

main :: IO ()
main = do
  -- A failed CHECK aborts the process; the tests observe it as an exception.
  setPanicMode ThrowOnPanic
  defaultMain $
    -- The health state and the global registry are process-wide.
    localOption (NumThreads 1) $
      testGroup
        "hogd-telemetry"
        [ formatTests
        , histogramTests
        , summaryTests
        , metricsTests
        , healthTests
        , httpTests
        , routeTests
        ]

--------------------------------------------------------------------------------
-- Helpers

-- | Whether an action fails a CHECK.
panics :: IO a -> IO Bool
panics action =
  (action >> pure False) `catch` \(PanicException _) -> pure True

assertPanics :: String -> IO a -> Assertion
assertPanics what action = panics action >>= assertBool (what ++ " should fail a CHECK")

dumpLines :: ByteString -> [ByteString]
dumpLines = BC.lines

assertDumpContains :: ByteString -> ByteString -> Assertion
assertDumpContains dump expected =
  assertBool
    ("missing line: " ++ BC.unpack expected ++ "\ndump:\n" ++ BC.unpack dump)
    (expected `elem` dumpLines dump)

assertDumpOmits :: ByteString -> ByteString -> Assertion
assertDumpOmits dump unexpected =
  assertBool
    ("unexpected line: " ++ BC.unpack unexpected ++ "\ndump:\n" ++ BC.unpack dump)
    (unexpected `notElem` dumpLines dump)

assertContains :: ByteString -> ByteString -> Assertion
assertContains haystack needle =
  assertBool
    ("missing: " ++ show needle ++ "\nin:\n" ++ BC.unpack haystack)
    (needle `BS.isInfixOf` haystack)

builderText :: (a -> IO b) -> (b -> BL.ByteString) -> a -> IO ByteString
builderText run toBytes x = BL.toStrict . toBytes <$> run x

connectTo :: Word16 -> IO Socket
connectTo port = do
  sock <- socket AF_INET Stream defaultProtocol
  connect sock (SockAddrInet (fromIntegral port) (tupleToHostAddress (127, 0, 0, 1)))
    `onException` close sock
  pure sock

readAll :: Socket -> IO ByteString
readAll sock = go []
  where
    go acc = do
      chunk <- recv sock 1024 `catch` \(_ :: IOException) -> pure BS.empty
      if BS.null chunk then pure (BS.concat (reverse acc)) else go (chunk : acc)

-- | Send a request in one segment and read the whole response.
request :: Word16 -> ByteString -> IO ByteString
request port wire = requestChunked port [wire]

-- | Send a request as separate segments, pausing between them so the server
-- has to satisfy it across several reads.
requestChunked :: Word16 -> [ByteString] -> IO ByteString
requestChunked port chunks =
  bracket (connectTo port) close $ \sock -> do
    forM_ (zip [0 :: Int ..] chunks) $ \(i, chunk) -> do
      when (i > 0) $ threadDelay 50000
      sendAll sock chunk
    readAll sock

get :: Word16 -> ByteString -> IO ByteString
get port path = request port ("GET " <> path <> " HTTP/1.1\r\nHost: localhost\r\n\r\n")

loopback :: HostPort
loopback = HostPort "127.0.0.1" 0

withServer :: (HttpServer -> IO ()) -> (HttpServer -> Word16 -> IO a) -> IO a
withServer = withHttpServer loopback

--------------------------------------------------------------------------------
-- Number formatting

formatTests :: TestTree
formatTests =
  testGroup
    "Format"
    [ testCase "general format matches std::format" $
        -- Expected strings are the output of libstdc++'s std::format("{}").
        forM_
          [ (0, "0")
          , (-0.0, "-0")
          , (1, "1")
          , (-1, "-1")
          , (0.5, "0.5")
          , (0.9, "0.9")
          , (0.99, "0.99")
          , (4.25, "4.25")
          , (15, "15")
          , (0.1, "0.1")
          , (0.001, "0.001")
          , (0.0001, "1e-04")
          , (0.0005, "5e-04")
          , (1.5e-7, "1.5e-07")
          , (123456, "123456")
          , (100000, "1e+05")
          , (1e6, "1e+06")
          , (1234567, "1234567")
          , (1e15, "1e+15")
          , (1e23, "1e+23")
          , (9007199254740992, "9007199254740992")
          , (9007199254740994, "9007199254740994")
          , (1152921504606846976, "1152921504606846976")
          , (1e300, "1e+300")
          , (5e-324, "5e-324")
          , (2.2250738585072014e-308, "2.2250738585072014e-308")
          , (1.7976931348623157e308, "1.7976931348623157e+308")
          , (1 / 3, "0.3333333333333333")
          , (123.456, "123.456")
          , (0.000123456, "0.000123456")
          , (3.14159e-10, "3.14159e-10")
          , (6.02214076e23, "6.02214076e+23")
          , (1059438285926254.2, "1059438285926254.2")
          , (3145728, "3145728")
          ]
          $ \(x, expected) -> formatDouble x @?= expected
    , testCase "non-finite values" $ do
        formatDouble (1 / 0) @?= "inf"
        formatDouble (-1 / 0) @?= "-inf"
        formatDouble (0 / 0 :: Double) `elem` ["nan", "-nan"] @? "nan"
    , testCase "fixed format matches std::to_chars" $
        forM_
          [ (0, "0")
          , (0.25, "0.25")
          , (1, "1")
          , (60, "60")
          , (0.0001, "0.0001")
          , (0.0005, "0.0005")
          , (1e-7, "0.0000001")
          , (1.5e-7, "0.00000015")
          , (100000, "100000")
          , (2097152, "2097152")
          , (536870912, "536870912")
          , (1e22, "10000000000000000000000")
          , (1e23, "99999999999999991611392")
          , (6.02214076e23, "602214075999999987023872")
          , (3.14159e-10, "0.000000000314159")
          ]
          $ \(x, expected) -> formatFixed x @?= expected
    , testProperty "the general format reads back as the same double" $ \x ->
        let text = formatDouble (x :: Double)
            normal = not (isNaN x || isInfinite x)
         in if normal then read (haskellise text) === x else text === text
    , testProperty "digits are never longer than seventeen" $ \x ->
        (x :: Double) == 0 || isNaN x || isInfinite x || length (fst (shortestDigits (abs x))) <= 17
    ]
  where
    -- 'read' wants a digit on each side of the point and no '+' in the
    -- exponent.
    haskellise = filter (/= '+')

--------------------------------------------------------------------------------
-- Histograms

histogramTests :: TestTree
histogramTests =
  testGroup
    "Histogram"
    [ testCase "linear buckets are lower-exclusive, upper-inclusive" $ do
        buckets <- newLinearBuckets (0.0 :: Double) 5.0 5
        mapM_ (bucketsAdd buckets) [0.0, 0.1, 1.0, 1.1, 2.0, 5.0]
        underflowCount buckets >>= (@?= 1)
        overflowCount buckets >>= (@?= 0)
        mapM (bucketCount buckets) [0 .. 4] >>= (@?= [2, 2, 0, 0, 1])
    , testCase "values outside the range use underflow and overflow" $ do
        buckets <- newLinearBuckets (0 :: Int) 5 5
        mapM_ (bucketsAdd buckets) [-1, 0, 6]
        underflowCount buckets >>= (@?= 2)
        overflowCount buckets >>= (@?= 1)
    , testCase "linear buckets dump cumulative counts" $ do
        buckets <- newLinearBuckets (0 :: Word64) 10 5
        mapM_ (bucketsAdd buckets) [0, 1, 3, 7, 9, 11]
        text <- builderText (bucketsDump buckets) toLazyByteString "h"
        text
          @?= "h_bucket{le=\"0\"} 1\n\
              \h_bucket{le=\"2\"} 2\n\
              \h_bucket{le=\"4\"} 3\n\
              \h_bucket{le=\"6\"} 3\n\
              \h_bucket{le=\"8\"} 4\n\
              \h_bucket{le=\"10\"} 5\n\
              \h_bucket{le=\"+Inf\"} 6\n\
              \h_count 6\n"
    , testCase "bounds are inclusive and overflow is only in +Inf" $ do
        -- Binary-exact values, so _sum formats without rounding noise.
        h <- newHistogram [0.25, 0.5, 1]
        mapM_ (histogramRecord h) [0.125, 0.25, 0.375, 1, 2.5]
        text <- builderText (histogramDump h) toLazyByteString "lat"
        text
          @?= "lat_bucket{le=\"0.25\"} 2\n\
              \lat_bucket{le=\"0.5\"} 3\n\
              \lat_bucket{le=\"1\"} 4\n\
              \lat_bucket{le=\"+Inf\"} 5\n\
              \lat_sum 4.25\n\
              \lat_count 5\n"
    , testCase "count and sum read back what was recorded" $ do
        h <- newHistogram [0.25, 0.5, 1]
        histogramCount h >>= (@?= 0)
        histogramSum h >>= (@?= 0)
        mapM_ (histogramRecord h) [0.125, 2.5, 0 / 0]
        histogramCount h >>= (@?= 2)
        histogramSum h >>= (@?= 2.625)
    , testCase "an empty histogram exposes every series at zero" $ do
        h <- newHistogram [0.5, 2]
        text <- builderText (histogramDump h) toLazyByteString "lat"
        text
          @?= "lat_bucket{le=\"0.5\"} 0\n\
              \lat_bucket{le=\"2\"} 0\n\
              \lat_bucket{le=\"+Inf\"} 0\n\
              \lat_sum 0\n\
              \lat_count 0\n"
    , testCase "small bounds use fixed point" $ do
        h <- newHistogram [0.0001, 0.0005, 60]
        text <- builderText (histogramDump h) toLazyByteString "lat"
        text
          @?= "lat_bucket{le=\"0.0001\"} 0\n\
              \lat_bucket{le=\"0.0005\"} 0\n\
              \lat_bucket{le=\"60\"} 0\n\
              \lat_bucket{le=\"+Inf\"} 0\n\
              \lat_sum 0\n\
              \lat_count 0\n"
    , testCase "NaN is ignored" $ do
        h <- newHistogram [1]
        mapM_ (histogramRecord h) [0 / 0, 0.5]
        text <- builderText (histogramDump h) toLazyByteString "lat"
        text
          @?= "lat_bucket{le=\"1\"} 1\n\
              \lat_bucket{le=\"+Inf\"} 1\n\
              \lat_sum 0.5\n\
              \lat_count 1\n"
    , testCase "invalid bounds are rejected" $ do
        assertPanics "no bounds" (newHistogram [])
        assertPanics "repeated bound" (newHistogram [1, 1])
        assertPanics "decreasing bounds" (newHistogram [2, 1])
        assertPanics "infinite bound" (newHistogram [1, 1 / 0])
        -- Too wide to print in fixed point: caught at registration, not on
        -- scrape.
        assertPanics "unprintable bound" (newHistogram [1, 1e70])
    , testCase "concurrent records are all counted" $ do
        h <- newHistogram [1, 2]
        done <- newEmptyMVar
        forM_ [1 .. 4 :: Int] $ \_ ->
          forkIO (replicateM_ 5000 (histogramRecord h 1.5) >> putMVar done ())
        replicateM_ 4 (takeMVar done)
        histogramCount h >>= (@?= 20000)
        histogramSum h >>= (@?= 30000)
    ]

--------------------------------------------------------------------------------
-- Summaries

summaryTests :: TestTree
summaryTests =
  testGroup
    "Summary"
    [ testCase "dumps configured quantiles, sum and count" $ do
        s <- newSummary 0 10 5 [0.5, 0.9]
        mapM_ (summaryRecord s) [0, 1, 3, 7, 9]
        summaryCount s >>= (@?= 5)
        summarySum s >>= (@?= 20)
        summaryQuantileUpperBound s 0.5 >>= (@?= "4")
        summaryQuantileUpperBound s 0.9 >>= (@?= "10")
        text <- builderText (summaryDump s) toLazyByteString "validation_latency_ms"
        text
          @?= "validation_latency_ms{quantile=\"0.5\"} 4\n\
              \validation_latency_ms{quantile=\"0.9\"} 10\n\
              \validation_latency_ms_sum 20\n\
              \validation_latency_ms_count 5\n"
    , testCase "an empty summary dumps a NaN quantile" $ do
        s <- newSummary 0 10 5 [0.5]
        summaryCount s >>= (@?= 0)
        summarySum s >>= (@?= 0)
        summaryQuantileUpperBound s 0.5 >>= (@?= "NaN")
    , testCase "quantiles at the edges" $ do
        s <- newSummary 0 10 5 [0, 1]
        mapM_ (summaryRecord s) [0, 0, 0]
        -- Everything is at or below the minimum.
        summaryQuantileUpperBound s 0.5 >>= (@?= "0")
        mapM_ (summaryRecord s) (replicate 10 100)
        -- Most samples are above the maximum.
        summaryQuantileUpperBound s 1 >>= (@?= "+Inf")
    , testCase "the default quantiles are the median and two tails" $
        defaultSummaryQuantiles @?= [0.5, 0.9, 0.99]
    , testCase "invalid quantiles are rejected" $ do
        assertPanics "no quantiles" (newSummary 0 10 5 [])
        assertPanics "unsorted quantiles" (newSummary 0 10 5 [0.9, 0.5])
        assertPanics "quantile above one" (newSummary 0 10 5 [0.5, 1.5])
    ]

--------------------------------------------------------------------------------
-- The registry

freshRegistry :: (Registry -> Assertion) -> Assertion
freshRegistry body = newRegistry >>= body

metricsTests :: TestTree
metricsTests =
  testGroup
    "Metrics"
    [ testCase "component names format as Prometheus prefixes" $
        map componentPrefix [minBound .. maxBound]
          @?= ["executor", "db", "mempool", "event", "indexer", "auth"]
    , testCase "power-of-two byte histogram includes the firehose edges" $ freshRegistry $ \r -> do
        recordBytes <-
          registerHistogram r ComponentEvent "record_bytes" "event pull record bytes" powerOfTwoByteBounds
        markDoneWithInit r ComponentEvent
        -- 3 MiB sits strictly between the 2 MiB and 4 MiB edges.
        histogramRecord recordBytes (3 * 1024 * 1024)
        dump <- dumpToPrometheus r
        assertDumpContains dump "event_record_bytes_bucket{le=\"2097152\"} 0"
        assertDumpContains dump "event_record_bytes_bucket{le=\"4194304\"} 1"
        assertDumpContains dump "event_record_bytes_count 1"
        length powerOfTwoByteBounds @?= 20
        head powerOfTwoByteBounds @?= 1024
        last powerOfTwoByteBounds @?= 536870912
    , testCase "a scrape samples resident bytes" $ freshRegistry $ \r -> do
        registerResidentBytes r ComponentAuth
        markDoneWithInit r ComponentAuth
        sampleResidentBytes r
        dump <- dumpToPrometheus r
        assertContains dump "auth_resident_bytes "
        assertBool "resident bytes were sampled" (not ("auth_resident_bytes 0\n" `BS.isInfixOf` dump))
    , testCase "sampling skips resident bytes while initialising" $ freshRegistry $ \r -> do
        registerResidentBytes r ComponentAuth
        sampleResidentBytes r
        dumpToPrometheus r >>= (@?= "")
        markDoneWithInit r ComponentAuth
        dump <- dumpToPrometheus r
        assertDumpContains dump "auth_resident_bytes 0"
    , testCase "dump includes a recorded gauge" $ freshRegistry $ \r -> do
        queueDepth <- registerGauge r ComponentExecutor "metrics_test_executor_queue_depth" ""
        markDoneWithInit r ComponentExecutor
        gaugeRecord queueDepth 17
        dump <- dumpToPrometheus r
        assertDumpContains dump "# TYPE executor_metrics_test_executor_queue_depth gauge"
        assertDumpContains dump "executor_metrics_test_executor_queue_depth 17"
    , testCase "a gauge handle reads back and is described" $ freshRegistry $ \r -> do
        queueDepth <-
          registerGauge r ComponentExecutor "metrics_test_factory_queue_depth" "Current executor queue depth."
        markDoneWithInit r ComponentExecutor
        gaugeRecord queueDepth 17
        gaugeValue queueDepth >>= (@?= 17)
        dump <- dumpToPrometheus r
        dump
          @?= "# HELP executor_metrics_test_factory_queue_depth Current executor queue depth.\n\
              \# TYPE executor_metrics_test_factory_queue_depth gauge\n\
              \executor_metrics_test_factory_queue_depth 17\n"
    , testCase "a counter handle accumulates" $ freshRegistry $ \r -> do
        txCount <- registerCounter r ComponentExecutor "metrics_test_factory_tx_count" "Transactions."
        markDoneWithInit r ComponentExecutor
        counterIncrement txCount
        counterAdd txCount 3
        counterValue txCount >>= (@?= 4)
        dump <- dumpToPrometheus r
        assertDumpContains dump "# TYPE executor_metrics_test_factory_tx_count counter"
        assertDumpContains dump "executor_metrics_test_factory_tx_count 4"
    , testCase "a per-thread counter aggregates across threads" $ freshRegistry $ \r -> do
        txCount <-
          registerPerThreadCounter r ComponentExecutor "metrics_test_factory_per_thread_tx_count" "Transactions."
        markDoneWithInit r ComponentExecutor
        counterAdd txCount 3
        recorded <- newEmptyMVar
        finish <- newEmptyMVar
        _ <- forkOS (counterAdd txCount 4 >> putMVar recorded () >> takeMVar finish)
        takeMVar recorded
        counterValue txCount >>= (@?= 7)
        dump <- dumpToPrometheus r
        assertDumpContains dump "# TYPE executor_metrics_test_factory_per_thread_tx_count counter"
        assertDumpContains dump "executor_metrics_test_factory_per_thread_tx_count 7"
        putMVar finish ()
    , testCase "a per-thread counter aggregates beyond the signed range" $ freshRegistry $ \r -> do
        -- Cumulative counters (executor gas) can exceed the signed range when
        -- summed across shards.
        gas <- registerPerThreadCounter r ComponentExecutor "metrics_test_per_thread_gas_consumed" "Executor gas consumed."
        markDoneWithInit r ComponentExecutor
        let shardGas = fromIntegral (maxBound `div` 2 :: Int64) + 1 :: Word64
        done <- newEmptyMVar
        replicateM_ 2 (forkOS (counterAdd gas shardGas >> putMVar done ()))
        replicateM_ 2 (takeMVar done)
        counterValue gas >>= (@?= 2 * shardGas)
        2 * shardGas @?= 9223372036854775808
        dump <- dumpToPrometheus r
        assertDumpContains dump "executor_metrics_test_per_thread_gas_consumed 9223372036854775808"
    , testCase "concurrent increments are all counted" $ freshRegistry $ \r -> do
        shared <- registerCounter r ComponentDb "shared" ""
        striped <- registerPerThreadCounter r ComponentDb "striped" ""
        done <- newEmptyMVar
        forM_ [1 .. 8 :: Int] $ \_ ->
          forkIO $ do
            replicateM_ 10000 (counterIncrement shared >> counterIncrement striped)
            putMVar done ()
        replicateM_ 8 (takeMVar done)
        counterValue shared >>= (@?= 80000)
        counterValue striped >>= (@?= 80000)
    , testCase "a histogram handle dumps buckets, count and sum" $ freshRegistry $ \r -> do
        latency <-
          registerHistogram r ComponentMempool "metrics_test_validation_latency_ms" "Validation latency in milliseconds" [0, 2, 4]
        markDoneWithInit r ComponentMempool
        mapM_ (histogramRecord latency) [0, 1, 3, 11]
        dump <- dumpToPrometheus r
        dump
          @?= "# HELP mempool_metrics_test_validation_latency_ms Validation latency in milliseconds\n\
              \# TYPE mempool_metrics_test_validation_latency_ms histogram\n\
              \mempool_metrics_test_validation_latency_ms_bucket{le=\"0\"} 1\n\
              \mempool_metrics_test_validation_latency_ms_bucket{le=\"2\"} 2\n\
              \mempool_metrics_test_validation_latency_ms_bucket{le=\"4\"} 3\n\
              \mempool_metrics_test_validation_latency_ms_bucket{le=\"+Inf\"} 4\n\
              \mempool_metrics_test_validation_latency_ms_sum 15\n\
              \mempool_metrics_test_validation_latency_ms_count 4\n"
    , testCase "a summary handle dumps quantiles, sum and count" $ freshRegistry $ \r -> do
        latency <-
          registerSummary r ComponentMempool "metrics_test_latency_summary_ms" "Validation latency summary in milliseconds" 0 10 5 [0.5, 0.9]
        markDoneWithInit r ComponentMempool
        mapM_ (summaryRecord latency) [0, 1, 3, 7, 9]
        dump <- dumpToPrometheus r
        -- A summary's samples end with a blank line.
        dump
          @?= "# HELP mempool_metrics_test_latency_summary_ms Validation latency summary in milliseconds\n\
              \# TYPE mempool_metrics_test_latency_summary_ms summary\n\
              \mempool_metrics_test_latency_summary_ms{quantile=\"0.5\"} 4\n\
              \mempool_metrics_test_latency_summary_ms{quantile=\"0.9\"} 10\n\
              \mempool_metrics_test_latency_summary_ms_sum 20\n\
              \mempool_metrics_test_latency_summary_ms_count 5\n\
              \\n"
    , testCase "dump omits a missing description" $ freshRegistry $ \r -> do
        snapshotCount <- registerGauge r ComponentDb "metrics_test_unrecorded_db_snapshot_count" ""
        markDoneWithInit r ComponentDb
        gaugeRecord snapshotCount 5
        dump <- dumpToPrometheus r
        dump
          @?= "# TYPE db_metrics_test_unrecorded_db_snapshot_count gauge\n\
              \db_metrics_test_unrecorded_db_snapshot_count 5\n"
    , testCase "an initialised metric starts at zero" $ freshRegistry $ \r -> do
        _ <- registerGauge r ComponentDb "metrics_test_db_snapshot_count" "Snapshots known to the database"
        markDoneWithInit r ComponentDb
        dump <- dumpToPrometheus r
        assertDumpContains dump "# HELP db_metrics_test_db_snapshot_count Snapshots known to the database"
        assertDumpContains dump "db_metrics_test_db_snapshot_count 0"
    , testCase "recording the same gauge keeps the latest sample" $ freshRegistry $ \r -> do
        snapshotCount <- registerGauge r ComponentDb "metrics_test_db_snapshot_count" ""
        markDoneWithInit r ComponentDb
        gaugeRecord snapshotCount 3
        gaugeRecord snapshotCount 9
        dump <- dumpToPrometheus r
        assertDumpContains dump "db_metrics_test_db_snapshot_count 9"
        assertDumpOmits dump "db_metrics_test_db_snapshot_count 3"
    , testCase "gauges support signed values" $ freshRegistry $ \r -> do
        delta <- registerGauge r ComponentDb "metrics_test_signed_snapshot_delta" ""
        markDoneWithInit r ComponentDb
        gaugeRecord delta (-7)
        gaugeValue delta >>= (@?= (-7))
        dump <- dumpToPrometheus r
        assertDumpContains dump "db_metrics_test_signed_snapshot_delta -7"
    , testCase "dump includes metrics from several components, in component order" $ freshRegistry $ \r -> do
        mempoolMetric <- registerGauge r ComponentMempool "metrics_test_multi_mempool" ""
        markDoneWithInit r ComponentMempool
        executorMetric <- registerGauge r ComponentExecutor "metrics_test_multi_executor" ""
        markDoneWithInit r ComponentExecutor
        gaugeRecord executorMetric 11
        gaugeRecord mempoolMetric 22
        dump <- dumpToPrometheus r
        dump
          @?= "# TYPE executor_metrics_test_multi_executor gauge\n\
              \executor_metrics_test_multi_executor 11\n\
              \# TYPE mempool_metrics_test_multi_mempool gauge\n\
              \mempool_metrics_test_multi_mempool 22\n"
    , testCase "metrics of a component are dumped by name" $ freshRegistry $ \r -> do
        _ <- registerGauge r ComponentDb "b" ""
        _ <- registerCounter r ComponentDb "a" ""
        markDoneWithInit r ComponentDb
        dump <- dumpToPrometheus r
        dump @?= "# TYPE db_a counter\ndb_a 0\n# TYPE db_b gauge\ndb_b 0\n"
    , testCase "dump omits a component that is still initialising" $ freshRegistry $ \r -> do
        executorMetric <- registerGauge r ComponentExecutor "metrics_test_mixed_executor" ""
        markDoneWithInit r ComponentExecutor
        -- Mempool is registered but left initialising.
        mempoolMetric <- registerGauge r ComponentMempool "metrics_test_mixed_mempool" ""
        gaugeRecord executorMetric 11
        gaugeRecord mempoolMetric 22
        dump <- dumpToPrometheus r
        assertDumpContains dump "executor_metrics_test_mixed_executor 11"
        assertDumpOmits dump "mempool_metrics_test_mixed_mempool 22"
    , testCase "find_gauge returns only gauges" $ freshRegistry $ \r -> do
        g <- registerGauge r ComponentDb "g" ""
        _ <- registerCounter r ComponentDb "c" ""
        markDoneWithInit r ComponentDb
        gaugeRecord g 5
        found <- findGauge r ComponentDb "g"
        maybe (assertFailure "gauge not found") (gaugeValue >=> (@?= 5)) found
        findGauge r ComponentDb "c" >>= assertBool "a counter is not a gauge" . null
        findGauge r ComponentDb "missing" >>= assertBool "an unknown name is not found" . null
    , testCase "registration rules are enforced" $ freshRegistry $ \r -> do
        _ <- registerGauge r ComponentDb "g" ""
        assertPanics "a duplicate name" (registerCounter r ComponentDb "g" "")
        assertPanics "find_gauge before init is done" (findGauge r ComponentDb "g")
        markDoneWithInit r ComponentDb
        assertPanics "registration after init" (registerGauge r ComponentDb "late" "")
        assertPanics "marking done twice" (markDoneWithInit r ComponentDb)
        -- The same name is free in another component.
        _ <- registerGauge r ComponentAuth "g" ""
        pure ()
    , testCase "the init mark can be withdrawn" $ freshRegistry $ \r -> do
        _ <- registerGauge r ComponentDb "g" ""
        markDoneWithInit r ComponentDb
        doneWithInit r ComponentDb >>= (@?= True)
        setDoneWithInit r ComponentDb False
        doneWithInit r ComponentDb >>= (@?= False)
        dumpToPrometheus r >>= (@?= "")
        assertPanics "withdrawing twice" (setDoneWithInit r ComponentDb False)
    , testCase "clear forgets metrics and init state" $ freshRegistry $ \r -> do
        _ <- registerGauge r ComponentDb "g" ""
        markDoneWithInit r ComponentDb
        clearRegistry r
        doneWithInit r ComponentDb >>= (@?= False)
        _ <- registerGauge r ComponentDb "g" ""
        markDoneWithInit r ComponentDb
        dumpToPrometheus r >>= (@?= "# TYPE db_g gauge\ndb_g 0\n")
    , testCase "scrape hooks run in order" $ freshRegistry $ \r -> do
        g <- registerGauge r ComponentDb "g" ""
        markDoneWithInit r ComponentDb
        addScrapeHook r (gaugeRecord g 1)
        addScrapeHook r (gaugeValue g >>= gaugeRecord g . (* 10))
        runScrapeHooks r
        gaugeValue g >>= (@?= 10)
    , testCase "saturating gauge values clamp to the signed range" $ do
        saturatingGaugeValue (5 :: Word64) @?= 5
        saturatingGaugeValue (maxBound :: Word64) @?= maxBound
        saturatingGaugeValue (fromIntegral (maxBound :: Int) + 1 :: Word64) @?= maxBound
        saturatingGaugeValue (-3 :: Int) @?= (-3)
    , testCase "process facts are readable" $ do
        name <- processName
        assertBool "the process has a name" (not (BS.null name))
        assertBool "the name has no newline" (not ("\n" `BS.isInfixOf` name))
        rss <- residentMemoryBytes
        assertBool "resident memory is reported" (rss > 0)
    ]

--------------------------------------------------------------------------------
-- Health

-- A deliberately small reader for the one JSON document under test: it
-- finds a top-level field's raw value text.
field :: ByteString -> ByteString -> Maybe ByteString
field doc name =
  let key = "\"" <> name <> "\":"
      (_, rest) = BS.breakSubstring key doc
   in if BS.null rest then Nothing else Just (BS.drop (BS.length key) rest)

fieldString :: ByteString -> ByteString -> Maybe ByteString
fieldString doc name = do
  rest <- field doc name
  body <- BS.stripPrefix "\"" rest
  pure (BC.takeWhile (/= '"') body)

fieldInt :: ByteString -> ByteString -> Maybe Integer
fieldInt doc name = field doc name >>= fmap fst . BC.readInteger

resetHealth :: IO ()
resetHealth = do
  setRole "" ""
  setStatus StatusStarting ""
  setCurrentBlockHeight (-1)

healthCase :: TestName -> Assertion -> TestTree
healthCase name body = testCase name (resetHealth >> body)

healthTests :: TestTree
healthTests =
  testGroup
    "Health"
    [ healthCase "the document reports the initial state" $ do
        doc <- dumpToString
        pid <- getProcessID
        exe <- executablePath
        name <- processName
        fieldString doc "schema" @?= Just "thruput-health-v1"
        fieldString doc "process_name" @?= Just name
        fieldInt doc "pid" @?= Just (toInteger pid)
        fieldString doc "executable_path" @?= Just exe
        fieldString doc "status" @?= Just "starting"
        fieldInt doc "current_block_height" @?= Just (-1)
        fieldString doc "role" @?= Just ""
        fieldString doc "readiness" @?= Just "starting"
        fieldString doc "readiness_detail" @?= Just ""
        assertContains doc "\"positions\":[]"
        case fieldString doc "last_updated_timestamp" of
          Just stamp -> do
            BS.length stamp @?= 30
            assertBool "the timestamp has a date-time separator" ("T" `BS.isInfixOf` stamp)
            assertBool "the timestamp is UTC" ("Z" `BS.isSuffixOf` stamp)
          Nothing -> assertFailure "no timestamp"
        case fieldString doc "protocol_token" of
          Just token -> do
            assertBool "the token has the protocol prefix" ("hogp/" `BS.isPrefixOf` token)
            BS.length token @?= 20
          Nothing -> assertFailure "no protocol token"
    , healthCase "the document has the exact layout of the C++ writer" $ do
        setBuildInfo (BuildInfo "0.1.2" "abc123" (protocolTokenFromCommit "374df3870e0449e0aa"))
        setRole "indexer" "indexed"
        setStatus StatusError "disk \"full\"\n"
        setCurrentBlockHeight 42
        doc <- dumpToString
        pid <- getProcessID
        exe <- executablePath
        name <- processName
        let stamp = maybe "" id (fieldString doc "last_updated_timestamp")
        doc
          @?= BS.concat
            [ "{\"schema\":\"thruput-health-v1\",\"process_name\":\""
            , name
            , "\",\"pid\":"
            , BC.pack (show pid)
            , ",\"executable_path\":\""
            , exe
            , "\",\"last_updated_timestamp\":\""
            , stamp
            , "\",\"status\":\"error\",\"current_block_height\":42,\"role\":\"indexer\","
            , "\"build\":{\"version\":\"0.1.2\",\"commit\":\"abc123\"},"
            , "\"protocol_token\":\"hogp/374df3870e0449e\",\"readiness\":\"not_ready\","
            , "\"readiness_detail\":\"disk \\\"full\\\"\\n\","
            , "\"positions\":[{\"name\":\"indexed\",\"height\":42}]}"
            ]
    , healthCase "the document and the operator status agree" $ do
        setRole "indexer" "indexed"
        setStatus StatusOk ""
        setCurrentBlockHeight 42
        doc <- dumpToString
        reply <- operatorStatus
        fieldString doc "role" @?= Just "indexer"
        statusRole reply @?= "indexer"
        fieldString doc "process_name" @?= Just (statusProcessName reply)
        fieldString doc "protocol_token" @?= Just (statusProtocolToken reply)
        fieldString doc "readiness" @?= Just "ready"
        statusReadiness reply @?= OperatorReady
        statusPositions reply @?= [OperatorPosition "indexed" 42]
        assertContains doc "\"positions\":[{\"name\":\"indexed\",\"height\":42}]"
    , healthCase "the network hash appears, in hex, only when a process reports one" $ do
        setRole "mempool" ""
        before <- dumpToString
        assertBool "absent without one" (not ("network_hash" `BS.isInfixOf` before))
        (statusNetworkHash <$> operatorStatus) >>= (@?= Nothing)
        let hash = BS.pack [0 .. 31]
        setRoleOnNetwork "mempool" "" (Just hash)
        doc <- dumpToString
        assertContains doc "\"protocol_token\":"
        assertContains doc ",\"network_hash\":\"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\",\"readiness\":"
        (statusNetworkHash <$> operatorStatus) >>= (@?= Just hash)
    , healthCase "no position until the height is known" $ do
        setRole "indexer" "indexed"
        doc <- dumpToString
        assertContains doc "\"positions\":[]"
        operatorStatus >>= (@?= []) . statusPositions
    , healthCase "no position without a main position name" $ do
        setRole "db" ""
        setCurrentBlockHeight 7
        operatorStatus >>= (@?= []) . statusPositions
        dumpToString >>= \doc -> fieldInt doc "current_block_height" @?= Just 7
    , healthCase "readiness follows status" $ do
        forM_
          [ (StatusStarting, "starting", "starting", OperatorStarting)
          , (StatusOk, "ok", "ready", OperatorReady)
          , (StatusError, "error", "not_ready", OperatorNotReady)
          ]
          $ \(status, statusText, readiness, wire) -> do
            setStatus status "why"
            getStatus >>= (@?= status)
            doc <- dumpToString
            fieldString doc "status" @?= Just statusText
            fieldString doc "readiness" @?= Just readiness
            fieldString doc "readiness_detail" @?= Just "why"
            reply <- operatorStatus
            statusReadiness reply @?= wire
            statusReadinessDetail reply @?= "why"
        -- A later status without a detail clears it.
        setStatus StatusOk ""
        operatorStatus >>= (@?= "") . statusReadinessDetail
    , healthCase "setters update the document" $ do
        setStatus StatusError ""
        setCurrentBlockHeight 123
        doc <- dumpToString
        fieldString doc "status" @?= Just "error"
        fieldInt doc "current_block_height" @?= Just 123
    , healthCase "text that does not fit the wire is rejected" $ do
        assertPanics "a long role" (setRole (BC.replicate 33 'r') "")
        assertPanics "a long position name" (setRole "db" (BC.replicate 65 'p'))
        assertPanics "a long detail" (setStatus StatusError (BC.replicate 257 'd'))
        setRole (BC.replicate 32 'r') (BC.replicate 64 'p')
        setStatus StatusError (BC.replicate 256 'd')
    , testCase "readiness wire values are in protocol order" $
        map fromEnum [OperatorStarting, OperatorReady, OperatorNotReady] @?= [0, 1, 2]
    , testCase "the protocol token is padded or truncated to twenty bytes" $ do
        protocolTokenFromCommit "unknown" @?= "hogp/unknown________"
        protocolTokenFromCommit "ea1c932a9a8ef4db2e8edf65f51fb3a091334c56" @?= "hogp/ea1c932a9a8ef4d"
        protocolTokenFromCommit "" @?= "hogp/_______________"
    , testCase "timestamps carry nanoseconds" $ do
        let at = UTCTime (fromGregorian 2026 10 9) (picosecondsToDiffTime 71399046318862000)
        formatIso8601 at @?= "2026-10-09T19:49:59.046318862Z"
        formatIso8601 (UTCTime (fromGregorian 2026 1 2) 0) @?= "2026-01-02T00:00:00.000000000Z"
    , testCase "JSON strings are escaped byte for byte" $ do
        let escaped = BL.toStrict . toLazyByteString . jsonEscape
        escaped "plain" @?= "\"plain\""
        escaped "a\"b\\c" @?= "\"a\\\"b\\\\c\""
        escaped "\b\f\n\r\t" @?= "\"\\b\\f\\n\\r\\t\""
        escaped (BS.pack [0x01, 0x1f]) @?= "\"\\u0001\\u001f\""
        -- Bytes above ASCII pass through, so UTF-8 stays UTF-8.
        escaped (BS.pack [0xc3, 0xa9]) @?= BS.pack [0x22, 0xc3, 0xa9, 0x22]
    ]

--------------------------------------------------------------------------------
-- The HTTP server

httpTests :: TestTree
httpTests =
  testGroup
    "Http"
    [ testCase "a known GET route returns the handler's response" $
        withServer (\s -> addRoute s "/hello" (pure (HttpResponse 200 "application/test" "hello"))) $ \_ port -> do
          response <- get port "/hello"
          response
            @?= "HTTP/1.1 200 OK\r\n\
                \Content-Type: application/test\r\n\
                \Content-Length: 5\r\n\
                \Connection: close\r\n\
                \\r\n\
                \hello"
    , testCase "an unknown GET route returns 404" $
        withServer (const (pure ())) $ \_ port -> do
          response <- get port "/missing"
          response
            @?= "HTTP/1.1 404 Not Found\r\n\
                \Content-Type: text/plain\r\n\
                \Content-Length: 10\r\n\
                \Connection: close\r\n\
                \\r\n\
                \Not Found\n"
    , testCase "an unsupported method returns 405" $
        withServer (\s -> addRoute s "/health" (pure (plainResponse 200 ""))) $ \_ port -> do
          response <- request port "POST /health HTTP/1.1\r\nHost: localhost\r\n\r\n"
          assertContains response "HTTP/1.1 405 Method Not Allowed\r\n"
          assertBool "the body names the error" ("\r\n\r\nMethod Not Allowed\n" `BS.isSuffixOf` response)
    , testCase "a malformed request line returns 400" $
        withServer (const (pure ())) $ \_ port -> do
          response <- request port "GET\r\nHost: localhost\r\n\r\n"
          assertContains response "HTTP/1.1 400 Bad Request\r\n"
          assertBool "the body names the error" ("\r\n\r\nBad Request\n" `BS.isSuffixOf` response)
    , testCase "request lines are validated" $ do
        parseRequestLine "GET / HTTP/1.1" @?= Just ("GET", "/", "HTTP/1.1")
        parseRequestLine "GET /a?b=c HTTP/1.0" @?= Just ("GET", "/a?b=c", "HTTP/1.0")
        parseRequestLine "GET / HTTP/2" @?= Nothing
        parseRequestLine "GET /" @?= Nothing
        parseRequestLine "GET / HTTP/1.1 extra" @?= Nothing
        parseRequestLine " / HTTP/1.1" @?= Nothing
        parseRequestLine "GET  HTTP/1.1" @?= Nothing
    , testCase "a request split across reads is parsed correctly" $
        withServer (\s -> addRoute s "/hello" (pure (HttpResponse 200 "application/test" "hello"))) $ \_ port -> do
          response <- requestChunked port ["GET /hel", "lo HTTP/1.1\r\nHost: localhost\r\n\r\n"]
          assertContains response "HTTP/1.1 200 OK\r\n"
          assertBool "the body arrives" ("\r\n\r\nhello" `BS.isSuffixOf` response)
    , testCase "bare line feeds end the headers too" $
        withServer (\s -> addRoute s "/a" (pure (plainResponse 200 "a"))) $ \_ port -> do
          response <- request port "GET /a HTTP/1.0\n\n"
          assertContains response "HTTP/1.1 200 OK\r\n"
    , testCase "the query string is ignored when routing" $
        withServer (\s -> addRoute s "/a" (pure (plainResponse 200 "a"))) $ \_ port -> do
          response <- get port "/a?verbose=1"
          assertContains response "HTTP/1.1 200 OK\r\n"
    , testCase "several routes dispatch independently" $
        withServer
          ( \s -> do
              addRoute s "/a" (pure (plainResponse 200 "a"))
              addRoute s "/b" (pure (plainResponse 201 "b"))
          )
          $ \server port -> do
            a <- get port "/a"
            assertContains a "HTTP/1.1 200 OK\r\n"
            assertBool "body a" ("\r\n\r\na" `BS.isSuffixOf` a)
            samePort <- serverPort server
            samePort @?= port
            b <- get samePort "/b"
            assertContains b "HTTP/1.1 201 Created\r\n"
            assertBool "body b" ("\r\n\r\nb" `BS.isSuffixOf` b)
    , testCase "a handler that throws returns 500" $
        withServer (\s -> addRoute s "/boom" (throwIO (userError "kaput"))) $ \_ port -> do
          response <- get port "/boom"
          assertContains response "HTTP/1.1 500 Internal Server Error\r\n"
          assertContains response "Internal Server Error: "
          assertBool "the reason is reported" ("kaput" `isInfixOf` BC.unpack response)
    , testCase "an oversized request without a header end returns 400" $
        withServer (const (pure ())) $ \_ port ->
          bracket (connectTo port) close $ \sock -> do
            -- Exactly the limit, so the server has read everything it was
            -- sent before it answers and closes.
            sendAll sock ("GET /" <> BC.replicate (16 * 1024 - 5) 'a')
            response <- readAll sock
            assertContains response "HTTP/1.1 400 Bad Request\r\n"
    , testCase "a client that leaves before its headers gets no reply" $
        withServer (const (pure ())) $ \_ port ->
          bracket (connectTo port) close $ \sock -> do
            sendAll sock "GET /health HTTP/1.1\r\nHost:"
            shutdown sock ShutdownSend
            readAll sock >>= (@?= "")
    , testCase "unknown status codes have a reason" $ do
        reasonPhrase 418 @?= "I'm a groundhog"
        reasonPhrase 503 @?= "Service Unavailable"
        reasonPhrase 302 @?= "Unknown"
        serializeResponse (HttpResponse 302 "text/plain" "")
          @?= "HTTP/1.1 302 Unknown\r\nContent-Type: text/plain\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
    , testCase "stopping closes connections with a partial request" $ do
        server <- newHttpServer
        addRoute server "/health" (pure (plainResponse 200 "ok"))
        port <- startServer server loopback
        bracket (connectTo port) close $ \sock -> do
          sendAll sock "GET /health HTTP/1.1\r\nHost:"
          threadDelay 50000
          stopped <- timeout 2000000 (stopServer server)
          stopped @?= Just ()
          readAll sock >>= (@?= "")
        -- Stopping again is harmless.
        stopServer server
    , testCase "a stopped server refuses connections" $ do
        server <- newHttpServer
        port <- startServer server loopback
        stopServer server
        refused <- try (bracket (connectTo port) close (const (pure ())))
        case refused of
          Left (_ :: IOException) -> pure ()
          Right () -> assertFailure "the port still accepts connections"
    , testCase "a port in use is reported, not fatal, through tryStartServer" $
        withServer (const (pure ())) $ \_ port -> do
          second <- newHttpServer
          result <- tryStartServer second (HostPort "127.0.0.1" port)
          case result of
            Left _ -> pure ()
            Right _ -> assertFailure "two servers bound the same port"
          stopServer second
    , testCase "a host that is not numeric is rejected" $ do
        server <- newHttpServer
        assertPanics "a host name" (tryStartServer server (HostPort "localhost.invalid" 0))
    , testCase "IPv6 addresses are shown in brackets" $ do
        showHostPort (HostPort "127.0.0.1" 80) @?= "127.0.0.1:80"
        showHostPort (HostPort "::1" 8080) @?= "[::1]:8080"
    , testCase "routes must start with a slash" $ do
        server <- newHttpServer
        assertPanics "a relative path" (addRoute server "health" (pure (plainResponse 200 "")))
        assertPanics "an empty path" (addRoute server "" (pure (plainResponse 200 "")))
    , testCase "many concurrent requests are all answered" $
        withServer (\s -> addRoute s "/a" (pure (plainResponse 200 "a"))) $ \_ port -> do
          done <- newEmptyMVar
          -- Fewer than the listen backlog, so no connection attempt has to
          -- be retried by the kernel.
          forM_ [1 .. 4 :: Int] $ \_ -> forkIO (try (get port "/a") >>= putMVar done)
          replies <- replicateM 4 (takeMVar done)
          forM_ replies $ \case
            Right reply -> assertContains reply "HTTP/1.1 200 OK\r\n"
            Left (e :: SomeException) -> assertFailure (show e)
    ]

--------------------------------------------------------------------------------
-- The standard routes, end to end

routeTests :: TestTree
routeTests =
  testGroup
    "Routes"
    [ healthCase "/health serves the health document" $
        withServer addHealthMetricsRoutes $ \_ port -> do
          setRole "db" ""
          response <- get port "/health"
          assertContains response "HTTP/1.1 200 OK\r\n"
          assertContains response "Content-Type: application/json\r\n"
          let body = snd (BS.breakSubstring "\r\n\r\n" response)
          assertContains body "{\"schema\":\"thruput-health-v1\",\"process_name\":\""
          assertContains body "\"status\":\"starting\""
          assertContains body "\"role\":\"db\""
          assertBool "the body is one JSON object" ("}" `BS.isSuffixOf` body)
    , healthCase "/livez answers ok" $
        withServer addHealthMetricsRoutes $ \_ port -> do
          response <- get port "/livez"
          response
            @?= "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 3\r\nConnection: close\r\n\r\nok\n"
    , healthCase "/readyz follows the status" $
        withServer addHealthMetricsRoutes $ \_ port -> do
          starting <- get port "/readyz"
          assertContains starting "HTTP/1.1 503 Service Unavailable\r\n"
          assertBool "starting" ("\r\n\r\nstarting\n" `BS.isSuffixOf` starting)
          setStatus StatusOk ""
          ready <- get port "/readyz"
          ready
            @?= "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 6\r\nConnection: close\r\n\r\nready\n"
          setStatus StatusError "lost the disk"
          notReady <- get port "/readyz"
          assertContains notReady "HTTP/1.1 503 Service Unavailable\r\n"
          assertBool "not ready" ("\r\n\r\nnot_ready\n" `BS.isSuffixOf` notReady)
    , testCase "/metrics serves the registry and samples on scrape" $ do
        registry <- newRegistry
        queueDepth <- registerGauge registry ComponentExecutor "queue_depth" "The executor queue length."
        markDoneWithInit registry ComponentExecutor
        latency <- registerHistogram registry ComponentDb "latency_ms" "Latency in milliseconds" [0, 2, 4]
        mirrored <- registerGauge registry ComponentDb "mirrored" ""
        registerResidentBytes registry ComponentDb
        markDoneWithInit registry ComponentDb
        addScrapeHook registry (gaugeRecord mirrored 99)
        withServer (\s -> addHealthMetricsRoutesFor s registry) $ \_ port -> do
          gaugeRecord queueDepth 17
          mapM_ (histogramRecord latency) [0, 1, 3, 11]
          response <- get port "/metrics"
          assertContains response "HTTP/1.1 200 OK\r\n"
          assertContains response "Content-Type: text/plain\r\n"
          let body = BS.drop 4 (snd (BS.breakSubstring "\r\n\r\n" response))
          assertDumpContains body "# HELP executor_queue_depth The executor queue length."
          assertDumpContains body "# TYPE executor_queue_depth gauge"
          assertDumpContains body "executor_queue_depth 17"
          assertDumpContains body "# TYPE db_latency_ms histogram"
          assertDumpContains body "db_latency_ms_bucket{le=\"0\"} 1"
          assertDumpContains body "db_latency_ms_bucket{le=\"2\"} 2"
          assertDumpContains body "db_latency_ms_bucket{le=\"4\"} 3"
          assertDumpContains body "db_latency_ms_bucket{le=\"+Inf\"} 4"
          assertDumpContains body "db_latency_ms_count 4"
          assertDumpContains body "db_latency_ms_sum 15"
          -- Sampled by the scrape itself.
          assertDumpContains body "db_mirrored 99"
          assertContains body "db_resident_bytes "
          assertDumpOmits body "db_resident_bytes 0"
    , testCase "the global registry is served by default" $ do
        clearRegistry globalRegistry
        g <- registerGauge globalRegistry ComponentDb "telemetry_test_global" ""
        markDoneWithInit globalRegistry ComponentDb
        gaugeRecord g 3
        withServer addHealthMetricsRoutes $ \_ port -> do
          response <- get port "/metrics"
          assertContains response "db_telemetry_test_global 3\n"
        clearRegistry globalRegistry
    , healthCase "other paths and methods are refused" $
        withServer addHealthMetricsRoutes $ \_ port -> do
          get port "/" >>= \r -> assertContains r "HTTP/1.1 404 Not Found\r\n"
          request port "PUT /metrics HTTP/1.1\r\n\r\n" >>= \r ->
            assertContains r "HTTP/1.1 405 Method Not Allowed\r\n"
    ]
