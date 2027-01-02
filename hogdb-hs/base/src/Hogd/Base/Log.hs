-- | Process-wide logging, in the two formats the C++ services emit
-- (@hogd/base/log.cc@): a coloured console line, or one JSON object per line
-- when @HOGD_LOG_FORMAT=json@.  Operators and scripts read these lines (for
-- example the @PORT hog_db.exec=...@ announcements), so the layout is kept
-- byte-for-byte where it does not name a source file.
module Hogd.Base.Log
  ( LogLevel (..)
  , LogFormat (..)
  , logInit
  , logInitFromEnv
  , setMaxLogLevel
  , getMaxLogLevel
  , logAt
  , critical
  , logError
  , warn
  , info
  , debug
  , trace
  , logFlush
    -- * Rendering, exposed for tests
  , renderConsole
  , renderJson
  , jsonString
  ) where

import Control.Concurrent.MVar
import Data.Char (ord)
import Data.IORef
import Data.Time.Calendar (toGregorian)
import Data.Time.Clock (UTCTime (..), getCurrentTime)
import Data.Time.Clock.POSIX (utcTimeToPOSIXSeconds)
import Data.Time.LocalTime (TimeOfDay (..), timeToTimeOfDay)
import GHC.Stack
import Numeric (showHex)
import System.Environment (lookupEnv)
import System.IO
import System.IO.Unsafe (unsafePerformIO)

-- | Severities, most severe first; a message is printed when its level is at
-- most the configured maximum.
data LogLevel
  = Critical -- ^ Serious errors that are not recoverable.
  | Error    -- ^ Serious errors that are recoverable.
  | Warn     -- ^ Warning messages.
  | Info     -- ^ Informational messages.
  | Debug    -- ^ Extra messages to help with debugging.
  | Trace    -- ^ Exact steps performed (might flood the log).
  deriving (Eq, Ord, Show, Enum, Bounded)

data LogFormat = ConsoleFormat | JsonFormat
  deriving (Eq, Show)

data Logger = Logger !LogLevel !LogFormat

{-# NOINLINE loggerRef #-}
loggerRef :: IORef Logger
loggerRef = unsafePerformIO (newIORef (Logger Info ConsoleFormat))

-- Serialises whole lines onto stderr, as std::osyncstream does.
{-# NOINLINE writeLock #-}
writeLock :: MVar ()
writeLock = unsafePerformIO (newMVar ())

logInit :: LogLevel -> LogFormat -> IO ()
logInit lvl fmt = writeIORef loggerRef (Logger lvl fmt)

-- | Pick the format from @HOGD_LOG_FORMAT@, as @hogd_init@ does.
logInitFromEnv :: LogLevel -> IO ()
logInitFromEnv lvl = do
  fmt <- lookupEnv "HOGD_LOG_FORMAT"
  logInit lvl (if fmt == Just "json" then JsonFormat else ConsoleFormat)

setMaxLogLevel :: LogLevel -> IO ()
setMaxLogLevel lvl = modifyIORef' loggerRef (\(Logger _ fmt) -> Logger lvl fmt)

getMaxLogLevel :: IO LogLevel
getMaxLogLevel = (\(Logger lvl _) -> lvl) <$> readIORef loggerRef

levelChar :: LogLevel -> Char
levelChar = \case
  Critical -> 'C'
  Error -> 'E'
  Warn -> 'W'
  Info -> 'I'
  Debug -> 'D'
  Trace -> 'T'

levelName :: LogLevel -> String
levelName = \case
  Critical -> "critical"
  Error -> "error"
  Warn -> "warn"
  Info -> "info"
  Debug -> "debug"
  Trace -> "trace"

-- | The file and line of the caller of the logging function.
callSite :: CallStack -> (String, Int)
callSite cs = case getCallStack cs of
  (_, loc) : _ -> (srcLocFile loc, srcLocStartLine loc)
  [] -> ("?", 0)

basename :: String -> String
basename = reverse . takeWhile (/= '/') . reverse

-- | The subsystem a source path belongs to: the directory under @src/@ for
-- the Haskell tree (e.g. @Hogdb@, @Ramdb@), lower-cased so it lines up with
-- the C++ targets (@hog_db@ is reported as @hogdb@).
sourceTarget :: String -> String
sourceTarget path = case dropPrefix (splitOn '/' path) of
  (t : _ : _) -> map lower t
  _ -> "hogd"
  where
    dropPrefix xs = case break (== "src") xs of
      (_, _ : rest) -> rest
      (_, []) -> []
    lower c = if c >= 'A' && c <= 'Z' then toEnum (fromEnum c + 32) else c

splitOn :: Char -> String -> [String]
splitOn c s = case break (== c) s of
  (a, []) -> [a]
  (a, _ : rest) -> a : splitOn c rest

pad2 :: Int -> String
pad2 n = let s = show n in if length s < 2 then '0' : s else s

renderConsole :: LogLevel -> UTCTime -> String -> Int -> String -> String
renderConsole lvl now file line msg =
  concat
    [ "\ESC[1m"
    , [levelChar lvl]
    , "\ESC[0;34m["
    , pad2 month
    , pad2 day
    , " "
    , pad2 (todHour tod)
    , ":"
    , pad2 (todMin tod)
    , ":"
    , pad2 (floor (todSec tod))
    , " "
    , basename file
    , ":"
    , show line
    , "]\ESC[0m "
    , msg
    , "\n"
    ]
  where
    (_, month, day) = toGregorian (utctDay now)
    tod = timeToTimeOfDay (utctDayTime now)

-- | A JSON string literal, escaped as @hogd/base/json.cc@ escapes it.
jsonString :: String -> String
jsonString s = '"' : concatMap esc s ++ "\""
  where
    esc '"' = "\\\""
    esc '\\' = "\\\\"
    esc '\n' = "\\n"
    esc '\r' = "\\r"
    esc '\t' = "\\t"
    esc '\b' = "\\b"
    esc '\f' = "\\f"
    esc c
      | ord c < 0x20 = "\\u" ++ replicate (4 - length h) '0' ++ h
      | otherwise = [c]
      where
        h = showHex (ord c) ""

renderJson :: LogLevel -> UTCTime -> String -> Int -> String -> String
renderJson lvl now file line msg =
  concat
    [ "{\"timestamp_ms\":"
    , show ms
    , ",\"level\":"
    , jsonString (levelName lvl)
    , ",\"target\":"
    , jsonString (sourceTarget file)
    , ",\"message\":"
    , jsonString msg
    , ",\"fields\":{\"file\":"
    , jsonString (basename file)
    , ",\"line\":"
    , show line
    , "}}\n"
    ]
  where
    ms = floor (utcTimeToPOSIXSeconds now * 1000) :: Integer

-- | Log a message at a level.  The message is attributed to the call site of
-- the outermost function in this module that the caller used: 'logAt' itself,
-- or one of the level wrappers below, which freeze the stack at their caller.
logAt :: HasCallStack => LogLevel -> String -> IO ()
logAt lvl msg = do
  Logger maxLvl fmt <- readIORef loggerRef
  if lvl > maxLvl
    then pure ()
    else do
      now <- getCurrentTime
      let (file, line) = callSite callStack
          render = case fmt of
            ConsoleFormat -> renderConsole
            JsonFormat -> renderJson
          out = render lvl now file line msg
      withMVar writeLock $ \_ -> hPutStr stderr out

critical, logError, warn, info, debug, trace :: HasCallStack => String -> IO ()
critical msg = withFrozenCallStack (logAt Critical msg)
logError msg = withFrozenCallStack (logAt Error msg)
warn msg = withFrozenCallStack (logAt Warn msg)
info msg = withFrozenCallStack (logAt Info msg)
debug msg = withFrozenCallStack (logAt Debug msg)
trace msg = withFrozenCallStack (logAt Trace msg)

logFlush :: IO ()
logFlush = hFlush stderr
