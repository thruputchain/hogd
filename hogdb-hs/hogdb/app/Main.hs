-- | @hog-db@: the Thruput state database.
module Main (main) where

import Control.Monad
import Data.Char (isDigit, isHexDigit, toLower)
import Data.Int (Int64)
import Data.Word (Word16)
import GHC.Conc (getNumProcessors)
import Hogd.Base.Log
import Hogd.Protocol.Version
import Hogdb.Debug
import Hogdb.RecoverToHeight (recoverToHeight)
import Hogdb.Server
import Numeric (readHex)
import System.Environment
import System.Exit
import System.IO
import System.Info (arch, os)
import System.Posix.Process (getProcessID)

usageLine :: String -> String
usageLine prog =
  "usage: "
    ++ prog
    ++ " --db-path <path> --ram-bytes <bytes> --bind-ip <ip> [--coordinator-addr <host:port>] "
    ++ "[--executor-port <port>] [--mempool-port <port>] [--auth-port <port>] [--gateway-port <port>] "
    ++ "[--metrics-port <port>] [--recover-to-height <height>] [-h|--help] [--version]"

usage :: IO a
usage = do
  prog <- getProgName
  putStrLn (usageLine prog)
  exitFailure

invalid :: String -> String -> IO a
invalid label value = hPutStrLn stderr ("Invalid " ++ label ++ ": " ++ value) >> usage

-- A decimal integer within bounds, as std::from_chars reads one.
decimal :: Integer -> Integer -> String -> Maybe Integer
decimal lo hi s = case s of
  '-' : digits | lo < 0, plain digits -> within (negate (read digits))
  _ | plain s -> within (read s)
  _ -> Nothing
  where
    plain d = not (null d) && all isDigit d
    within n = if n >= lo && n <= hi then Just n else Nothing

port :: String -> String -> IO Word16
port label value = maybe (invalid label value) (pure . fromInteger) (decimal 0 65535 value)

-- Decimal, or hexadecimal with a 0x prefix.
ramBytes :: String -> IO Int
ramBytes value = maybe (invalid "--ram-bytes" value) pure parsed
  where
    limit = toInteger (maxBound :: Int) * 2 + 1
    parsed = case value of
      '0' : x : digits
        | toLower x == 'x', not (null digits), all isHexDigit digits, [(n, "")] <- readHex digits, n <= limit -> Just (fromInteger n)
      _ -> fromInteger <$> decimal 0 limit value

data Args = Args
  { path :: String
  , bindIp :: String
  , coordinator :: String
  , ram :: Maybe Int
  , execPort, mempoolPort, authPort, gatewayPort, metricsPort :: Word16
  , recoverHeight :: Maybe Int64
  }

parse :: Args -> [String] -> IO Args
parse a = \case
  [] -> pure a
  "--metrics-port" : v : rest -> port "--metrics-port" v >>= \p -> parse a {metricsPort = p} rest
  "--db-path" : v : rest -> parse a {path = v} rest
  "--bind-ip" : v : rest -> parse a {bindIp = v} rest
  "--ram-bytes" : v : rest -> ramBytes v >>= \n -> parse a {ram = Just n} rest
  "--coordinator-addr" : v : rest -> parse a {coordinator = v} rest
  "--executor-port" : v : rest -> port "--executor-port" v >>= \p -> parse a {execPort = p} rest
  "--mempool-port" : v : rest -> port "--mempool-port" v >>= \p -> parse a {mempoolPort = p} rest
  "--auth-port" : v : rest -> port "--auth-port" v >>= \p -> parse a {authPort = p} rest
  "--gateway-port" : v : rest -> port "--gateway-port" v >>= \p -> parse a {gatewayPort = p} rest
  "--recover-to-height" : v : rest ->
    case decimal (toInteger (minBound :: Int64)) (toInteger (maxBound :: Int64)) v of
      Nothing -> invalid "--recover-to-height" v
      Just h
        | h < 0 -> hPutStrLn stderr "error: --recover-to-height must not be negative" >> usage
        | otherwise -> parse a {recoverHeight = Just (fromInteger h)} rest
  _ -> usage

main :: IO ()
main = do
  args <- getArgs
  prog <- getProgName
  when (any (`elem` ["--help", "-h"]) args) $ putStrLn (usageLine prog) >> exitSuccess
  when (args == ["--version"]) $ putStrLn (prog ++ " " ++ hogdVersion) >> exitSuccess

  logInitFromEnv Info
  debugEnv <- lookupEnv "HOGDB_DEBUG_CHECKS"
  setDebugChecks (debugEnv `elem` [Just "1", Just "true"])
  pid <- getProcessID
  cores <- getNumProcessors
  info ("pid:" ++ show pid ++ ", os:" ++ os ++ ", arch:" ++ arch ++ ", cores:" ++ show cores)
  info ("hogd version: " ++ hogdVersion ++ ", git commit hash: " ++ hogdCommit)
  info "hogd config: cabal (Haskell hog-db)"
  info ("hogd protocol: " ++ protocolText kHogdProtocol)
  info ("hogd command: " ++ unwords (prog : args))
  info "starting hog_db!"

  a <- parse (Args "" "" "" Nothing 0 0 0 0 0 Nothing) args
  n <- case ram a of
    Just n | not (null (path a)), not (null (bindIp a)) -> pure n
    _ -> usage

  forM_ (recoverHeight a) $ \h -> do
    ok <- recoverToHeight (path a) n h
    unless ok exitFailure

  exitWith
    =<< run
      Config
        { cfgDbPath = path a
        , cfgRamBytes = n
        , cfgCoordinatorAddr = if null (coordinator a) then Nothing else Just (coordinator a)
        , cfgBindIp = bindIp a
        , cfgExecutorPort = execPort a
        , cfgMempoolPort = mempoolPort a
        , cfgAuthPort = authPort a
        , cfgGatewayPort = gatewayPort a
        , cfgMetricsPort = metricsPort a
        }
