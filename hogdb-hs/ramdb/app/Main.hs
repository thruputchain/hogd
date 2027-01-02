-- | Command-line driver for checking this engine against the C++ one.  It
-- takes the same commands and prints the same output as
-- @crosscheck/ramdb_crosscheck.cc@; see @crosscheck/README.md@.
module Main (main) where

import Control.Monad (forM_, unless, when)
import Data.Bits (shiftL, shiftR, xor, (.&.))
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Char8 qualified as BC
import Data.IORef
import Data.Map.Strict qualified as Map
import Data.Word (Word64)
import Hogd.Base.Bytes (encodeHex)
import Hogd.Base.Log
import Ramdb qualified
import System.Environment (getArgs, lookupEnv)
import System.Exit
import System.IO

heapSize :: Int
heapSize = 1024 * 1024 * 1024

-- | Open with the log file size threshold from
-- @RAMDB_TOOL_LOG_FILE_THRESHOLD@, if set, to exercise databases with many
-- log files.
openMode :: Ramdb.OpenMode -> FilePath -> IO (Either Ramdb.DBCode Ramdb.Database)
openMode mode dir = do
  env <- lookupEnv "RAMDB_TOOL_LOG_FILE_THRESHOLD"
  let opts = case env of
        Nothing -> Ramdb.defaultOptions
        Just n -> Ramdb.defaultOptions {Ramdb.optLogFileSizeThreshold = read n}
  Ramdb.openWith opts mode dir heapSize

die' :: String -> IO a
die' msg = hPutStrLn stderr msg >> exitWith (ExitFailure 2)

orFail :: String -> IO (Either Ramdb.DBCode a) -> IO a
orFail what act = do
  r <- act
  case r of
    Right a -> pure a
    Left e -> do
      putStrLn ("error " ++ show e)
      hPutStrLn stderr (what ++ " failed: " ++ Ramdb.dbCodeMessage e)
      exitWith (ExitFailure 1)

-- | xorshift64*, as in the C++ helper.
next :: IORef Word64 -> IO Word64
next ref = do
  x0 <- readIORef ref
  let x1 = x0 `xor` (x0 `shiftR` 12)
      x2 = x1 `xor` (x1 `shiftL` 25)
      x3 = x2 `xor` (x2 `shiftR` 27)
  writeIORef ref x3
  pure (x3 * 0x2545F4914F6CDD1D)

makeKey :: Word64 -> ByteString
makeKey keyId = BC.pack ("key-" ++ show keyId ++ replicate (fromIntegral (keyId `mod` 7)) 'x')

makeValue :: Word64 -> Word64 -> Int -> ByteString
makeValue keyId salt len =
  fst (BS.unfoldrN len (\j -> Just (fromIntegral ((keyId + salt + j) .&. 0xff), j + 1)) 0)

-- | The deterministic workload both helpers run: @rounds@ commits of @count@
-- changes each, with optional snapshots.
--
-- Snapshot mode 0 takes none; 1 takes a full snapshot at the middle round; 2
-- also takes an incremental one, from the end of the first, at the last.
write :: FilePath -> Word64 -> Word64 -> Word64 -> Int -> IO ()
write dir seed count rounds snapshotMode = do
  db <- orFail "open" (openMode Ramdb.OpenLatest dir)
  rng <- newIORef (if seed == 0 then 0x9E3779B97F4A7C15 else seed)
  firstSnapshotEnd <- newIORef Nothing
  forM_ [0 .. rounds - 1] $ \round' -> do
    forM_ [1 .. count] $ \_ -> do
      r <- next rng
      let keyId = r `mod` (count * 2)
          key = makeKey keyId
      if (r `shiftR` 32) `mod` 10 == 0
        then orFail "remove" (Ramdb.remove db key)
        else do
          let len
                | r `mod` 97 == 0 = 40000
                | otherwise = fromIntegral ((r `shiftR` 40) `mod` 300)
              ty = fromIntegral ((r `shiftR` 20) .&. 0xff)
          orFail "put" (Ramdb.put db key ty (makeValue keyId round' len))
    let middle = round' == rounds `div` 2
        final = round' == rounds - 1
    begin <- readIORef firstSnapshotEnd
    case () of
      _ | snapshotMode >= 1 && middle -> do
            (end, snap) <- orFail "snapshot" (Ramdb.syncAndSnapshot db 0)
            orFail "snapshot" (Ramdb.awaitSnapshot snap)
            writeIORef firstSnapshotEnd (Just end)
        | snapshotMode == 2 && final, Just b <- begin -> do
            (_, snap) <- orFail "snapshot" (Ramdb.syncAndSnapshot db b)
            orFail "snapshot" (Ramdb.awaitSnapshot snap)
        | otherwise -> () <$ orFail "sync" (Ramdb.sync db)
  lsn <- Ramdb.currentLsn db
  Ramdb.close db
  putStrLn ("lsn " ++ show lsn)

dump :: Either Ramdb.DBCode Ramdb.Database -> IO ()
dump opened = do
  db <- orFail "open" (pure opened)
  lsn <- Ramdb.currentLsn db
  items <- newIORef Map.empty
  Ramdb.getEach db $ \k ty v -> modifyIORef' items (Map.insert k (ty, v))
  Ramdb.close db
  sorted <- readIORef items
  putStrLn ("lsn " ++ show lsn)
  putStrLn ("items " ++ show (Map.size sorted))
  forM_ (Map.toList sorted) $ \(k, (ty, v)) ->
    putStrLn (encodeHex k ++ " " ++ show ty ++ " " ++ encodeHex v)

main :: IO ()
main = do
  logInitFromEnv Warn
  hSetBuffering stdout (BlockBuffering Nothing)
  args <- getArgs
  case args of
    ["check", dir] -> do
      lsn <- orFail "check" (Ramdb.check dir heapSize)
      putStrLn ("lsn " ++ show lsn)
    ["dump", dir] -> openMode Ramdb.OpenLatest dir >>= dump
    ["dump", dir, lsn] -> openMode (Ramdb.OpenAtLsn (read lsn)) dir >>= dump
    ["truncate", dir, lsn] -> openMode (Ramdb.OpenTruncateAt (read lsn)) dir >>= dump
    ["write", dir, seed, count, rounds, mode] -> do
      let n = read count :: Word64
          m = read mode :: Int
      when (n == 0) (die' "count must be positive")
      unless (m `elem` [0, 1, 2]) (die' "snapshot mode must be 0, 1 or 2")
      write dir (read seed) n (read rounds) m
    _ ->
      die'
        "usage: ramdb-tool check DIR | dump DIR [LSN] | truncate DIR LSN | write DIR SEED COUNT ROUNDS SNAPSHOT_MODE"
  hFlush stdout
