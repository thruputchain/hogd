-- | The file-system operations ramdb needs, with errors reported as 'Errno'
-- values rather than exceptions so that each caller can map them the way the
-- C++ engine does ('errnoToDBCode'), plus a buffered sequential reader for
-- log files.
--
-- Blocking calls go through @safe@ foreign imports so a slow disk never
-- holds up a GHC capability.
module Ramdb.Posix
  ( -- * Files
    Fd
  , OpenFlag (..)
  , openFile
  , closeFd
  , writeAll
  , fsyncFd
  , truncateFd
  , fileSize
  , fileExists
  , unlinkFile
  , renameFile
    -- * Directories
  , ensureDirectory
  , fsyncDirectory
  , listDirectoryNames
    -- * Errors
  , Errno
  , errnoToDBCode
  , showErrno
    -- * Buffered reading
  , Reader
  , ReadResult (..)
  , newReader
  , readerOffset
  , readFull
  , skipBytes
  , restIsZero
  ) where

import Control.Exception (try)
import Data.Bits ((.|.))
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Internal qualified as BSI
import Data.ByteString.Unsafe (unsafeUseAsCStringLen)
import Data.IORef
import Data.Int (Int64)
import Data.Word (Word64, Word8)
import Foreign.C.Error
import Foreign.C.String (CString)
import Foreign.C.Types (CInt (..))
import Foreign.ForeignPtr (withForeignPtr)
import Foreign.Marshal.Alloc (alloca)
import Foreign.Ptr (Ptr, castPtr, plusPtr)
import Foreign.Storable (peek)
import GHC.IO.Exception (IOException (..))
import Ramdb.Types (DBCode (..))
import System.Directory (listDirectory)
import System.IO.Error (ioeGetErrorString)
import System.Posix.Internals (withFilePath)

newtype Fd = Fd CInt

data OpenFlag
  = WriteOnly
  | ReadWrite
  | Create
  | Truncate
  deriving (Eq, Show)

flagBits :: OpenFlag -> CInt
flagBits = \case
  WriteOnly -> 1
  ReadWrite -> 2
  Create -> 4
  Truncate -> 8

directoryFlag :: CInt
directoryFlag = 16

foreign import ccall safe "ramdb_open" c_open :: CString -> CInt -> CInt -> IO CInt
foreign import ccall safe "ramdb_close" c_close :: CInt -> IO CInt
foreign import ccall safe "ramdb_read" c_read :: CInt -> Ptr Word8 -> Word64 -> IO Int64
foreign import ccall safe "ramdb_write" c_write :: CInt -> Ptr Word8 -> Word64 -> IO Int64
foreign import ccall safe "ramdb_fsync" c_fsync :: CInt -> IO CInt
foreign import ccall safe "ramdb_ftruncate" c_ftruncate :: CInt -> Int64 -> IO CInt
foreign import ccall safe "ramdb_mkdir" c_mkdir :: CString -> CInt -> IO CInt
foreign import ccall safe "ramdb_exists" c_exists :: CString -> IO CInt
foreign import ccall safe "ramdb_unlink" c_unlink :: CString -> IO CInt
foreign import ccall safe "ramdb_rename" c_rename :: CString -> CString -> IO CInt
foreign import ccall safe "ramdb_file_size" c_file_size :: CString -> Ptr Int64 -> IO CInt

-- | Run a call that returns -1 on failure.
checked :: IO CInt -> IO (Either Errno CInt)
checked act = do
  r <- act
  if r == -1 then Left <$> getErrno else pure (Right r)

unit :: IO CInt -> IO (Either Errno ())
unit act = fmap (const ()) <$> checked act

-- | Open a file read-only unless a flag says otherwise.  New files get the
-- mode the C++ engine uses (@rw-r--r--@).
openFile :: FilePath -> [OpenFlag] -> IO (Either Errno Fd)
openFile path flags =
  withFilePath path $ \p ->
    fmap Fd <$> checked (c_open p (foldr ((.|.) . flagBits) 0 flags) 0o644)

closeFd :: Fd -> IO ()
closeFd (Fd fd) = () <$ c_close fd

-- | Write the whole buffer, retrying short writes.
writeAll :: Fd -> ByteString -> IO (Either Errno ())
writeAll (Fd fd) bs = unsafeUseAsCStringLen bs $ \(p, n) -> go (castPtr p) n
  where
    go :: Ptr Word8 -> Int -> IO (Either Errno ())
    go _ 0 = pure (Right ())
    go p n = do
      w <- c_write fd p (fromIntegral n)
      if w < 0
        then Left <$> getErrno
        else go (p `plusPtr` fromIntegral w) (n - fromIntegral w)

-- | Flush a file's data and metadata to the storage device.
fsyncFd :: Fd -> IO (Either Errno ())
fsyncFd (Fd fd) = unit (c_fsync fd)

truncateFd :: Fd -> Int64 -> IO (Either Errno ())
truncateFd (Fd fd) len = unit (c_ftruncate fd len)

fileSize :: FilePath -> IO (Either Errno Int64)
fileSize path =
  withFilePath path $ \p -> alloca $ \out -> do
    r <- checked (c_file_size p out)
    case r of
      Left e -> pure (Left e)
      Right _ -> Right <$> peek out

fileExists :: FilePath -> IO Bool
fileExists path = withFilePath path $ \p -> (== 0) <$> c_exists p

unlinkFile :: FilePath -> IO (Either Errno ())
unlinkFile path = withFilePath path $ \p -> unit (c_unlink p)

renameFile :: FilePath -> FilePath -> IO (Either Errno ())
renameFile from to =
  withFilePath from $ \pf -> withFilePath to $ \pt -> unit (c_rename pf pt)

-- | Check that the directory exists, creating it (mode @rwx------@) if it
-- does not.
ensureDirectory :: FilePath -> IO (Either Errno ())
ensureDirectory path = withFilePath path $ \p -> do
  r <- checked (c_exists p)
  case r of
    Right _ -> pure (Right ())
    Left e
      | e == eNOENT -> unit (c_mkdir p 0o700)
      | otherwise -> pure (Left e)

-- | Flush a directory's entries to the storage device, so that a created,
-- renamed or deleted file survives a crash.
fsyncDirectory :: FilePath -> IO (Either Errno ())
fsyncDirectory path = withFilePath path $ \p -> do
  r <- checked (c_open p directoryFlag 0)
  case r of
    Left e -> pure (Left e)
    Right fd -> do
      s <- unit (c_fsync fd)
      _ <- c_close fd
      pure s

-- | The names in a directory, without @.@ and @..@.
listDirectoryNames :: FilePath -> IO (Either Errno [FilePath])
listDirectoryNames path = do
  r <- try (listDirectory path)
  pure $ case r of
    Right names -> Right names
    Left (e :: IOException) -> Left (maybe eIO Errno (ioe_errno e))

-- | The mapping of @to_db_error@ in @hogd/ramdb/db_status.cc@.
errnoToDBCode :: Errno -> DBCode
errnoToDBCode e
  | e == eNOENT || e == eISDIR || e == eNOTDIR = NotFound
  | e == eNOMEM = NoMemory
  | e == eIO = IO
  | otherwise = Internal

showErrno :: Errno -> String
showErrno e = ioeGetErrorString (errnoToIOError "" e Nothing Nothing)

--------------------------------------------------------------------------------
-- Buffered reading

-- | A sequential reader over a file descriptor.  It tracks how many bytes
-- have been consumed, which recovery uses to find where the committed part
-- of a log ends.
data Reader = Reader
  { rdFd :: !Fd
  , rdBuf :: !(IORef ByteString)
  , rdOff :: !(IORef Int64)
  }

data ReadResult
  = ReadOk !ByteString
  | -- | The file ended before the requested bytes were available.
    ReadEof
  | ReadErr !Errno

readChunkSize :: Int
readChunkSize = 1024 * 1024

newReader :: Fd -> IO Reader
newReader fd = Reader fd <$> newIORef BS.empty <*> newIORef 0

-- | Bytes read and skipped so far.
readerOffset :: Reader -> IO Int64
readerOffset = readIORef . rdOff

advance :: Reader -> Int -> IO ()
advance r n = modifyIORef' (rdOff r) (+ fromIntegral n)

-- | One @read()@ of up to @n@ bytes; an empty result means end of file.
readSome :: Fd -> Int -> IO (Either Errno ByteString)
readSome (Fd fd) n = do
  fp <- BSI.mallocByteString n
  got <- withForeignPtr fp $ \p -> c_read fd p (fromIntegral n)
  if got < 0
    then Left <$> getErrno
    else pure (Right (BSI.BS fp (fromIntegral got)))

-- | Read exactly @n@ bytes.
readFull :: Reader -> Int -> IO ReadResult
readFull r n = do
  buf <- readIORef (rdBuf r)
  if BS.length buf >= n
    then do
      let (out, rest) = BS.splitAt n buf
      writeIORef (rdBuf r) rest
      advance r n
      pure (ReadOk out)
    else gather [buf] (BS.length buf)
  where
    gather acc have = do
      e <- readSome (rdFd r) (max (n - have) readChunkSize)
      case e of
        Left errno -> pure (ReadErr errno)
        Right chunk
          | BS.null chunk -> do
              writeIORef (rdBuf r) BS.empty
              advance r have
              pure ReadEof
          | have + BS.length chunk >= n -> do
              let (out, rest) = BS.splitAt (n - have) chunk
              writeIORef (rdBuf r) rest
              advance r n
              pure (ReadOk (BS.concat (reverse (out : acc))))
          | otherwise -> gather (chunk : acc) (have + BS.length chunk)

-- | Discard the next @n@ bytes; returns how many were discarded, which is
-- fewer than @n@ only at end of file.
skipBytes :: Reader -> Int -> IO (Either Errno Int)
skipBytes r n = do
  buf <- readIORef (rdBuf r)
  let fromBuf = min n (BS.length buf)
  writeIORef (rdBuf r) (BS.drop fromBuf buf)
  advance r fromBuf
  go fromBuf
  where
    go skipped
      | skipped >= n = pure (Right skipped)
      | otherwise = do
          e <- readSome (rdFd r) readChunkSize
          case e of
            Left errno -> pure (Left errno)
            Right chunk
              | BS.null chunk -> pure (Right skipped)
              | otherwise -> do
                  let k = min (n - skipped) (BS.length chunk)
                  writeIORef (rdBuf r) (BS.drop k chunk)
                  advance r k
                  go (skipped + k)

-- | Whether every byte from the current position to the end of the file is
-- zero.  A read error counts as not zero.
restIsZero :: Reader -> IO Bool
restIsZero r = do
  buf <- readIORef (rdBuf r)
  writeIORef (rdBuf r) BS.empty
  advance r (BS.length buf)
  if BS.any (/= 0) buf then pure False else go
  where
    go = do
      e <- readSome (rdFd r) readChunkSize
      case e of
        Left _ -> pure False
        Right chunk
          | BS.null chunk -> pure True
          | BS.any (/= 0) chunk -> pure False
          | otherwise -> advance r (BS.length chunk) >> go
