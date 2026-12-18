-- | Facts about the running process that the metrics and health reports
-- carry.
module Hogd.Metrics.Process
  ( processName
  , processId
  , executablePath
  , residentMemoryBytes
  ) where

import Control.Exception (IOException, try)
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Char8 qualified as BC
import Data.Int (Int64)
import Data.Word (Word64)
import Foreign.C.Types (CInt (..))
import System.Environment (getExecutablePath, getProgName)
import System.Posix.Process (getProcessID)

foreign import ccall unsafe "unistd.h getpagesize" c_getpagesize :: IO CInt

readSysFile :: FilePath -> IO (Maybe ByteString)
readSysFile path = either (\(_ :: IOException) -> Nothing) Just <$> try (BS.readFile path)

-- | The kernel's name for this process (@/proc/self/comm@), falling back to
-- the program name where there is no procfs.
processName :: IO ByteString
processName =
  readSysFile "/proc/self/comm" >>= \case
    Just name -> pure (maybe name id (BS.stripSuffix "\n" name))
    Nothing -> BC.pack <$> getProgName

processId :: IO Int64
processId = fromIntegral <$> getProcessID

-- | The path of the running executable.
executablePath :: IO ByteString
executablePath = BC.pack <$> getExecutablePath

-- | The resident set size in bytes: the rss page count from
-- @/proc/self/stat@ scaled by the page size.  Any failure yields 0, which
-- callers treat as "not reported" rather than a real size.
residentMemoryBytes :: IO Word64
residentMemoryBytes = do
  stat <- readSysFile "/proc/self/stat"
  pageSize <- c_getpagesize
  pure $ case stat >>= rssPages of
    Just pages | pageSize > 0 -> pages * fromIntegral pageSize
    _ -> 0
  where
    -- Field 24 of the stat line (index 23 when split on whitespace, as the
    -- C++ reads it).
    rssPages contents = case drop 23 (BC.words contents) of
      field : _ -> case BC.readInteger field of
        Just (n, rest) | BS.null rest && n >= 0 -> Just (fromInteger n)
        _ -> Nothing
      [] -> Nothing
