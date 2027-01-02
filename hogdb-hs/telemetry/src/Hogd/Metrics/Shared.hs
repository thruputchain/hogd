-- | The pieces every hogd service shares when it exposes telemetry: the
-- resident-memory gauge and the standard health and metrics routes.
--
-- A service's startup is typically
--
-- > setRole "db" ""
-- > server <- newHttpServer
-- > addHealthMetricsRoutes server
-- > port <- startServer server (HostPort bindIp metricsPort)
-- > ...
-- > setStatus StatusOk ""
module Hogd.Metrics.Shared
  ( addHealthMetricsRoutes
  , addHealthMetricsRoutesFor
  , saturatingGaugeValue
  , registerResidentBytes
  , sampleResidentBytes
  ) where

import Control.Monad (forM_, when)
import Data.ByteString (ByteString)
import GHC.Stack (HasCallStack)
import Hogd.Health
import Hogd.Http
import Hogd.Metrics
import Hogd.Metrics.Process (residentMemoryBytes)

-- | Clamp a byte or item count to the signed range a gauge records.
saturatingGaugeValue :: Integral a => a -> Int
saturatingGaugeValue value
  | wide > toInteger (maxBound :: Int) = maxBound
  | wide < toInteger (minBound :: Int) = minBound
  | otherwise = fromInteger wide
  where
    wide = toInteger value

residentBytesName :: ByteString
residentBytesName = "resident_bytes"

-- | Register @{component}_resident_bytes@.  Call before 'markDoneWithInit'.
registerResidentBytes :: HasCallStack => Registry -> ComponentName -> IO ()
registerResidentBytes registry name = do
  _ <- registerGauge registry name residentBytesName "Resident set size of this process, in bytes."
  pure ()

-- | Fill every registered @{component}_resident_bytes@ gauge from this
-- process's resident set size.  The @/metrics@ route calls it at scrape
-- time.  Components that are still initialising are skipped, and nothing is
-- recorded when the size cannot be read.
sampleResidentBytes :: Registry -> IO ()
sampleResidentBytes registry = do
  bytes <- residentMemoryBytes
  when (bytes /= 0) $
    forM_ [minBound .. maxBound] $ \name -> do
      done <- doneWithInit registry name
      when done $
        findGauge registry name residentBytesName >>= \case
          Just g -> gaugeRecord g (saturatingGaugeValue bytes)
          Nothing -> pure ()

-- | Add the standard routes, serving the process-wide health state and
-- 'globalRegistry':
--
-- [@/health@]  200, @application/json@: the health document.
-- [@/livez@]   200, @text/plain@: @ok@.
-- [@/readyz@]  200 when ready and 503 otherwise, @text/plain@: the readiness
--              name.
-- [@/metrics@] 200, @text/plain@: the Prometheus text, after sampling
--              resident memory and running the registry's scrape hooks.
addHealthMetricsRoutes :: HttpServer -> IO ()
addHealthMetricsRoutes server = addHealthMetricsRoutesFor server globalRegistry

-- | 'addHealthMetricsRoutes' for a registry other than the global one.
addHealthMetricsRoutesFor :: HttpServer -> Registry -> IO ()
addHealthMetricsRoutesFor server registry = do
  addRoute server "/health" $ HttpResponse 200 "application/json" <$> dumpToString
  addRoute server "/livez" $ pure (plainResponse 200 "ok\n")
  addRoute server "/readyz" $ do
    readiness <- operatorReadiness <$> getStatus
    pure $
      plainResponse
        (if readiness == OperatorReady then 200 else 503)
        (readinessName readiness <> "\n")
  addRoute server "/metrics" $ do
    sampleResidentBytes registry
    runScrapeHooks registry
    plainResponse 200 <$> dumpToPrometheus registry
