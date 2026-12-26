-- | The process's operator status: role, build, readiness, and its main
-- position.
--
-- The HTTP @/health@ document (@protocol/schemas/health-v1.json@) and the
-- operator RPC program (@protocol/operator.x@) both render this one state,
-- so they cannot disagree.  The state is process-wide:
--
-- > setRole "db" ""
-- > setCurrentBlockHeight 11
-- > setStatus StatusOk ""
module Hogd.Health
  ( -- * State
    Status (..)
  , setRole
  , setRoleOnNetwork
  , setStatus
  , setCurrentBlockHeight
  , getStatus
    -- * Build identity
  , BuildInfo (..)
  , setBuildInfo
  , protocolTokenFromCommit
    -- * Rendering
  , dumpToString
  , OperatorStatus (..)
  , OperatorPosition (..)
  , OperatorReadiness (..)
  , operatorStatus
  , operatorReadiness
  , readinessName
  , statusName
    -- * Wire limits
  , operatorShortTextMax
  , operatorTextMax
  , operatorDetailMax
    -- * Building blocks, exposed for tests
  , formatIso8601
  , jsonEscape
  ) where

import Control.Concurrent.MVar
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Builder
import Data.ByteString.Char8 qualified as BC
import Data.ByteString.Lazy qualified as BL
import Data.Int (Int64)
import Data.Time.Calendar (toGregorian)
import Data.Time.Clock (UTCTime (..), diffTimeToPicoseconds, getCurrentTime)
import GHC.Stack (HasCallStack)
import Hogd.Base.Bytes (encodeHex)
import Hogd.Base.Panic (check)
import Hogd.Metrics.Process
import System.IO.Unsafe (unsafePerformIO)

data Status
  = StatusStarting
  | StatusOk
  | StatusError -- ^ Was ready and is not.
  deriving (Eq, Show, Enum, Bounded)

-- | The status as @/health@ names it.
statusName :: Status -> ByteString
statusName = \case
  StatusStarting -> "starting"
  StatusOk -> "ok"
  StatusError -> "error"

-- | @OperatorReadiness@ of @protocol/operator.x@; the constructors are in
-- wire order (0, 1, 2).
data OperatorReadiness
  = OperatorStarting
  | OperatorReady
  | OperatorNotReady
  deriving (Eq, Show, Enum, Bounded)

-- | The operator program's readiness for a status.
operatorReadiness :: Status -> OperatorReadiness
operatorReadiness = \case
  StatusStarting -> OperatorStarting
  StatusOk -> OperatorReady
  StatusError -> OperatorNotReady

-- | The readiness name that @/health@ and @/readyz@ show.
readinessName :: OperatorReadiness -> ByteString
readinessName = \case
  OperatorStarting -> "starting"
  OperatorReady -> "ready"
  OperatorNotReady -> "not_ready"

-- | A height this process reports.  The optional block hash of the wire
-- type is never set by this state, so it is not represented.
data OperatorPosition = OperatorPosition
  { positionName :: !ByteString
  , positionHeight :: !Int64
  }
  deriving (Eq, Show)

-- | The fields of @OperatorStatus@ in @protocol/operator.x@ that this state
-- fills.
data OperatorStatus = OperatorStatus
  { statusRole :: !ByteString
  , statusProcessName :: !ByteString
  , statusBuildVersion :: !ByteString
  , statusBuildCommit :: !ByteString
  , statusProtocolToken :: !ByteString
  , statusNetworkHash :: !(Maybe ByteString)
    -- ^ The 32-byte hash of the network a process says it serves, if it
    -- says.
  , statusReadiness :: !OperatorReadiness
  , statusReadinessDetail :: !ByteString
  , statusPositions :: ![OperatorPosition]
  }
  deriving (Eq, Show)

-- | The bounds of @OperatorShortText@, @OperatorText@ and @OperatorDetail@.
operatorShortTextMax, operatorTextMax, operatorDetailMax :: Int
operatorShortTextMax = 32
operatorTextMax = 64
operatorDetailMax = 256

-- | What this build reports about itself.
data BuildInfo = BuildInfo
  { buildVersion :: !ByteString
    -- ^ Component release version.
  , buildCommit :: !ByteString
    -- ^ Source commit of this build.
  , buildProtocolToken :: !ByteString
    -- ^ The 20-byte @hogp/...@ protocol token, as text.
  }
  deriving (Eq, Show)

-- | The protocol token for a protocol commit id: @hogp/@ followed by as much
-- of the commit as fits in 20 bytes, padded with @_@.  A build that cannot
-- name its protocol commit passes @"unknown"@, as the C++ build does.
protocolTokenFromCommit :: ByteString -> ByteString
protocolTokenFromCommit commit = BS.take width (prefix <> commit <> BC.replicate width '_')
  where
    prefix = "hogp/"
    width = 20

data HealthState = HealthState
  { hsProcessName :: !ByteString
  , hsPid :: !Int64
  , hsExecutablePath :: !ByteString
  , hsBuild :: !BuildInfo
  , hsRole :: !ByteString
  , hsMainPosition :: !ByteString
  , hsNetworkHash :: !(Maybe ByteString)
  , hsStatus :: !Status
  , hsStatusDetail :: !ByteString
  , hsCurrentBlockHeight :: !Int64
  }

healthVar :: MVar HealthState
healthVar = unsafePerformIO $ do
  name <- processName
  pid <- processId
  exe <- executablePath
  check (BS.length name <= operatorTextMax) "the process name fits OperatorText"
  newMVar
    HealthState
      { hsProcessName = name
      , hsPid = pid
      , hsExecutablePath = exe
      , hsBuild =
          BuildInfo
            { buildVersion = "unknown"
            , buildCommit = "unknown"
            , buildProtocolToken = protocolTokenFromCommit "unknown"
            }
      , hsRole = ""
      , hsMainPosition = ""
      , hsNetworkHash = Nothing
      , hsStatus = StatusStarting
      , hsStatusDetail = ""
      , hsCurrentBlockHeight = -1
      }
{-# NOINLINE healthVar #-}

modifyHealth :: (HealthState -> HealthState) -> IO ()
modifyHealth f = modifyMVar_ healthVar (pure . f)

-- | Record the build's version, commit and protocol token.  Call once at
-- startup; until then all three report as unknown.
setBuildInfo :: HasCallStack => BuildInfo -> IO ()
setBuildInfo build = do
  check (BS.length (buildVersion build) <= operatorTextMax) "the build version fits OperatorText"
  check (BS.length (buildCommit build) <= operatorTextMax) "the build commit fits OperatorText"
  check (BS.length (buildProtocolToken build) <= operatorShortTextMax)
    "the protocol token fits OperatorShortText"
  modifyHealth (\s -> s {hsBuild = build})

-- | @setRole role mainPosition@ names what this process does and, when it
-- has one, the position that the current block height reports (pass @""@
-- for none).  Call once at startup.
setRole :: HasCallStack => ByteString -> ByteString -> IO ()
setRole role mainPosition = setRoleOnNetwork role mainPosition Nothing

-- | As 'setRole', for a process that also reports the hash of the network
-- it serves.
setRoleOnNetwork :: HasCallStack => ByteString -> ByteString -> Maybe ByteString -> IO ()
setRoleOnNetwork role mainPosition networkHash = do
  check (BS.length role <= operatorShortTextMax) "the role fits OperatorShortText"
  check (BS.length mainPosition <= operatorTextMax) "the main position fits OperatorText"
  modifyHealth (\s -> s {hsRole = role, hsMainPosition = mainPosition, hsNetworkHash = networkHash})

-- | @setStatus status detail@.  The detail says why the process is not
-- ready; it is replaced on every call, so pass @""@ to clear it.
setStatus :: HasCallStack => Status -> ByteString -> IO ()
setStatus status detail = do
  check (BS.length detail <= operatorDetailMax) "the status detail fits OperatorDetail"
  modifyHealth (\s -> s {hsStatus = status, hsStatusDetail = detail})

setCurrentBlockHeight :: Int64 -> IO ()
setCurrentBlockHeight height = modifyHealth (\s -> s {hsCurrentBlockHeight = height})

getStatus :: IO Status
getStatus = hsStatus <$> readMVar healthVar

-- | The operator status; @/health@ renders this same value.
operatorStatus :: IO OperatorStatus
operatorStatus = toOperatorStatus <$> readMVar healthVar

toOperatorStatus :: HealthState -> OperatorStatus
toOperatorStatus s =
  OperatorStatus
    { statusRole = hsRole s
    , statusProcessName = hsProcessName s
    , statusBuildVersion = buildVersion (hsBuild s)
    , statusBuildCommit = buildCommit (hsBuild s)
    , statusProtocolToken = buildProtocolToken (hsBuild s)
    , statusNetworkHash = hsNetworkHash s
    , statusReadiness = operatorReadiness (hsStatus s)
    , statusReadinessDetail = hsStatusDetail s
    , statusPositions =
        [ OperatorPosition (hsMainPosition s) (hsCurrentBlockHeight s)
        | not (BS.null (hsMainPosition s))
        , hsCurrentBlockHeight s >= 0
        ]
    }

-- | The @/health@ document: one compact JSON object, stamped with the time
-- of the call.
dumpToString :: IO ByteString
dumpToString = do
  s <- readMVar healthVar
  now <- getCurrentTime
  let status = toOperatorStatus s
      position p =
        object
          [ ("name", str (positionName p))
          , ("height", int64Dec (positionHeight p))
          ]
  pure . BL.toStrict . toLazyByteString . object $
      [ ("schema", str "thruput-health-v1")
      , ("process_name", str (hsProcessName s))
      , ("pid", int64Dec (hsPid s))
      , ("executable_path", str (hsExecutablePath s))
      , ("last_updated_timestamp", str (formatIso8601 now))
      , ("status", str (statusName (hsStatus s)))
      , ("current_block_height", int64Dec (hsCurrentBlockHeight s))
      , ("role", str (statusRole status))
      ,
        ( "build"
        , object
            [ ("version", str (statusBuildVersion status))
            , ("commit", str (statusBuildCommit status))
            ]
        )
      , ("protocol_token", str (statusProtocolToken status))
      ]
        ++ [("network_hash", str (BC.pack (encodeHex h))) | Just h <- [statusNetworkHash status]]
        ++ [ ("readiness", str (readinessName (statusReadiness status)))
           , ("readiness_detail", str (statusReadinessDetail status))
           , ("positions", array (map position (statusPositions status)))
           ]
  where
    str = jsonEscape

object :: [(ByteString, Builder)] -> Builder
object fields = char7 '{' <> commaSeparated [jsonEscape k <> char7 ':' <> v | (k, v) <- fields] <> char7 '}'

array :: [Builder] -> Builder
array items = char7 '[' <> commaSeparated items <> char7 ']'

commaSeparated :: [Builder] -> Builder
commaSeparated [] = mempty
commaSeparated (x : xs) = x <> mconcat [char7 ',' <> y | y <- xs]

-- | A JSON string literal, escaped per RFC 8259 as @hogd/base/json.cc@ does:
-- the two-character escapes where they exist, @\\u00XX@ for the other
-- control bytes, and every other byte passed through (so valid UTF-8 stays
-- valid UTF-8).
jsonEscape :: ByteString -> Builder
jsonEscape s = char7 '"' <> BS.foldr (\b rest -> escapeByte b <> rest) mempty s <> char7 '"'
  where
    escapeByte b = case b of
      0x22 -> "\\\""
      0x5c -> "\\\\"
      0x08 -> "\\b"
      0x0c -> "\\f"
      0x0a -> "\\n"
      0x0d -> "\\r"
      0x09 -> "\\t"
      _
        | b < 0x20 -> "\\u00" <> word8HexFixed b
        | otherwise -> word8 b

-- | ISO 8601 in UTC with nanosecond precision, e.g.
-- @2026-10-09T19:49:59.046318862Z@.
formatIso8601 :: UTCTime -> ByteString
formatIso8601 (UTCTime day dayTime) =
  BC.pack . concat $
    [ pad 4 year, "-", pad 2 (toInteger month), "-", pad 2 (toInteger dayOfMonth)
    , "T", pad 2 hours, ":", pad 2 minutes, ":", pad 2 seconds
    , ".", pad 9 nanos, "Z"
    ]
  where
    (year, month, dayOfMonth) = toGregorian day
    totalNanos = diffTimeToPicoseconds dayTime `div` 1000
    (totalSeconds, nanos) = totalNanos `divMod` 1000000000
    (totalMinutes, seconds) = totalSeconds `divMod` 60
    (hours, minutes) = totalMinutes `divMod` 60
    pad :: Int -> Integer -> String
    pad width n = let digits = show n in replicate (width - length digits) '0' ++ digits
