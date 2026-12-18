-- | The read path for persistent storage: recovery, verification, and the
-- maintenance of the files in a database directory.
--
-- = Recovery
--
-- Files are replayed in the order of 'compareFiles': snapshots first, then
-- logs, each by first LSN.  A cursor, the next LSN to recover, starts at 0.
--
-- * A snapshot is read if it starts at or before the cursor and does not end
--   before it; one that starts past the cursor exposes a gap and fails the
--   recovery ('NotFound').  When recovering to a target LSN, snapshots that
--   end past the target are passed over, since the log may still reach it.
-- * In any file, records whose LSN is below the cursor (or, with a target, at
--   or past it) are skipped.  The others are held back until their commit
--   record arrives and its checksum matches, and only then applied.  A log's
--   commit must be for exactly the cursor's LSN, a snapshot's for the last
--   LSN of its range; the cursor then moves just past the commit.
-- * Recovery is all or nothing.  A bad header, a checksum mismatch or an
--   out-of-order commit anywhere fails it with 'Corruption'.
-- * The one tolerated defect is an uncommitted tail on the last file, left by
--   a crash between appending records and committing them: records without a
--   commit, a partial record, or zero bytes to the end of the file.  'load'
--   cuts the tail off so the next run can append safely; 'verify' leaves the
--   file untouched.  The same tail on any earlier file is 'Corruption'.
module Ramdb.Reader
  ( Record (..)
  , load
  , verify
  , findFiles
  , logBytes
  , cleanup
  , discardFrom
  ) where

import Control.Exception (finally)
import Control.Monad (foldM, forM_, when)
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.IORef
import Data.Int (Int64)
import Data.List (sortBy)
import Data.Maybe (catMaybes)
import Data.Set qualified as Set
import Data.Word (Word64, Word8)
import Hogd.Base.Bytes (getLE32)
import Hogd.Base.Log
import Ramdb.Crc32c (crc32cExtend)
import Ramdb.Format
import Ramdb.Posix
import Ramdb.Types

-- | A change read back from a log or snapshot.
data Record = Record
  { recTombstone :: !Bool
  , recType :: !Word8
  , recLsn :: !Word64
  , recKey :: !ByteString
  , recValue :: !ByteString
  }

(</>) :: FilePath -> FilePath -> FilePath
dir </> name = dir ++ "/" ++ name

-- | The log and snapshot files of a directory, in recovery order.
findFiles :: FilePath -> IO (Either DBCode [FileMeta])
findFiles dir = do
  names <- listDirectoryNames dir
  case names of
    Left e -> pure (Left (errnoToDBCode e))
    Right ns -> Right . sortBy compareFiles . catMaybes <$> mapM meta ns
  where
    meta name = case parseFileName name of
      Nothing -> pure Nothing
      Just (isSnapshot, begin, end) -> do
        size <- fileSize (dir </> name)
        case size of
          Left _ -> do
            info ("couldn't stat filename " ++ name ++ "; ignoring")
            pure Nothing
          Right bytes ->
            pure (Just (FileMeta name begin end isSnapshot bytes))

-- | How replaying one file ended.
data Outcome
  = -- | The end of the useful part of the file was reached.
    ReachedEnd
  | Failed !DBCode

-- | Replay one file.  @apply@ receives each committed batch in file order;
-- when it is 'Nothing' the records are checked but not retained.
--
-- On success the file is known to contribute only committed records: an
-- uncommitted tail on the last file is cut off when @truncateTail@ is set and
-- merely tolerated otherwise.
loadLogFile
  :: FilePath
  -> FileMeta
  -> IORef Word64
  -> Maybe Word64
  -> Bool
  -> Bool
  -> Maybe ([Record] -> IO (Either DBCode ()))
  -> IO (Either DBCode ())
loadLogFile dir file curLsn target isLastFile truncateTail apply = do
  opened <- openFile (dir </> fmPath file) [ReadWrite | truncateTail]
  case opened of
    Left e -> do
      warn ("couldn't open logfile `" ++ fmPath file ++ "`: " ++ showErrno e)
      pure (Left Corruption)
    Right fd -> replay fd `finally` closeFd fd
  where
    replay fd = do
      r <- newReader fd
      pending <- newIORef ([] :: [Record])
      pendingBytes <- newIORef (0 :: Int)
      crc <- newIORef 0
      uncommitted <- newIORef False
      uncommittedOff <- newIORef (0 :: Int64)

      let takeBuffer = do
            recs <- readIORef pending
            writeIORef pending []
            writeIORef pendingBytes 0
            writeIORef crc 0
            pure (reverse recs)

          push hdr hdrBytes payload = do
            modifyIORef' crc (\c -> crc32cExtend (crc32cExtend c hdrBytes) payload)
            modifyIORef' pendingBytes (+ (itemHeaderSize + BS.length payload))
            case apply of
              Nothing -> pure ()
              Just _ ->
                let key = BS.take (hKeyLen hdr) payload
                    value = BS.take (hValueLen hdr) (BS.drop (hKeyLen hdr) payload)
                    rec =
                      Record
                        { recTombstone = hStorage hdr == StTombstone
                        , recType = hType hdr
                        , recLsn = hLsn hdr
                        , recKey = key
                        , recValue = value
                        }
                 in modifyIORef' pending (rec :)

          committed = do
            writeIORef uncommitted False
            readerOffset r >>= writeIORef uncommittedOff

          loop = do
            cur <- readIORef curLsn
            if maybe False (cur >=) target
              then pure ReachedEnd
              else do
                h <- readFull r itemHeaderSize
                case h of
                  ReadEof -> pure ReachedEnd
                  ReadErr e -> do
                    logError ("error reading log file: " ++ showErrno e)
                    pure (Failed Corruption)
                  ReadOk hdrBytes -> do
                    writeIORef uncommitted True
                    header cur hdrBytes

          header cur hdrBytes
            -- A zero header is never valid.  In the last file it is the torn
            -- tail of a crash mid-append, but only if nothing but zeros
            -- follows; a zeroed header ahead of live records is corruption.
            | isLastFile && BS.all (== 0) hdrBytes = do
                zeros <- restIsZero r
                if zeros
                  then pure ReachedEnd
                  else do
                    logError ("zeroed record ahead of later records in " ++ fmPath file)
                    pure (Failed Corruption)
            | otherwise = case parseHeader hdrBytes of
                Nothing -> do
                  logError "error validating item header"
                  pure (Failed Corruption)
                Just hdr
                  | hLsn hdr < cur || maybe False (hLsn hdr >=) target -> skip cur hdr
                  | otherwise -> record cur hdr hdrBytes

          -- The record's LSN is already recovered, or lies past the target.
          skip cur hdr = do
            ok <-
              if hStorage hdr /= StCommit
                then pure True
                else do
                  buffered <- readIORef pendingBytes
                  -- A commit below the cursor belongs to a batch whose
                  -- records were skipped too, so nothing can be pending; if
                  -- something is, the commit's LSN was altered to drop
                  -- durable rows without validating them.
                  if hLsn hdr < cur && buffered /= 0
                    then do
                      logError
                        ( "skipped commit marker in " ++ fmPath file ++ " precedes cur_lsn "
                            ++ show cur ++ " with " ++ show buffered
                            ++ " buffered bytes; treating as corruption"
                        )
                      pure False
                    else do
                      _ <- takeBuffer
                      -- The offset is taken before the commit's checksum is
                      -- skipped, as the C++ reader does.
                      committed
                      pure True
            if not ok
              then pure (Failed Corruption)
              else do
                let toSkip = payloadBytes hdr
                skipped <- skipBytes r toSkip
                case skipped of
                  Left _ -> do
                    info ("failure while skipping " ++ show toSkip ++ " bytes in " ++ fmPath file)
                    pure (Failed Corruption)
                  Right n
                    | n < toSkip -> pure ReachedEnd
                    | otherwise -> loop

          record cur hdr hdrBytes = case hStorage hdr of
            StCommit -> do
              c <- readFull r 4
              case c of
                ReadEof -> pure ReachedEnd
                ReadErr _ -> do
                  debug "couldn't read commit record crc"
                  pure (Failed Corruption)
                ReadOk crcBytes -> commit cur hdr hdrBytes (getLE32 crcBytes 0)
            StBig -> do
              -- The C++ reader has no out-of-line items either and stops the
              -- process here; no writer produces this record.
              logError "record with unsupported storage type (big item)"
              pure (Failed Corruption)
            _ -> do
              p <- readFull r (payloadBytes hdr)
              case p of
                ReadEof -> pure ReachedEnd
                ReadErr e -> do
                  info ("couldn't read item: " ++ showErrno e)
                  pure (Failed Corruption)
                ReadOk payload -> push hdr hdrBytes payload >> loop

          commit cur hdr hdrBytes stored = do
            running <- readIORef crc
            let actual = crc32cExtend running hdrBytes
            if stored /= actual
              then do
                logError ("CRC check failed! Expected " ++ show stored ++ ", got " ++ show actual ++ ".")
                info ("crc check failure checking commit for lsn " ++ show (hLsn hdr))
                pure (Failed Corruption)
              else do
                recs <- takeBuffer
                applied <- maybe (pure (Right ())) ($ recs) apply
                case applied of
                  Left e -> do
                    logError ("failed applying callback to recovery buffer: " ++ dbCodeMessage e)
                    pure (Failed Corruption)
                  Right () -> do
                    committed
                    if fmSnapshot file
                      then
                        -- A snapshot commits at end - 1; reject anything
                        -- else, including an end of 0, whose predecessor
                        -- would wrap around.
                        if fmEndExclusive file == 0 || hLsn hdr /= fmEndExclusive file - 1
                          then do
                            logError
                              ( "snapshot " ++ fmPath file ++ " has commit for lsn " ++ show (hLsn hdr)
                                  ++ " but its filename range ends at lsn " ++ show (fmEndExclusive file)
                              )
                            pure (Failed Corruption)
                          else advanceTo hdr
                      else
                        if cur /= hLsn hdr
                          then do
                            logError
                              ( "replaying log file " ++ fmPath file ++ ", saw commit for lsn "
                                  ++ show (hLsn hdr) ++ " while expecting lsn " ++ show cur
                              )
                            pure (Failed Corruption)
                          else advanceTo hdr

          advanceTo hdr = do
            writeIORef curLsn (hLsn hdr + 1)
            info ("replayed lsn " ++ show (hLsn hdr) ++ ", cur_lsn now " ++ show (hLsn hdr + 1))
            loop

      outcome <- loop
      case outcome of
        Failed e -> pure (Left e)
        ReachedEnd -> do
          dirty <- readIORef uncommitted
          off <- readIORef uncommittedOff
          finish fd dirty off

    finish fd dirty off
      | not dirty = pure (Right ())
      | isLastFile && not truncateTail = do
          info (fmPath file ++ " has uncommitted records from offset " ++ show off ++ "; open() truncates them")
          pure (Right ())
      | isLastFile = do
          info ("truncating uncommitted records from " ++ fmPath file ++ " starting at offset " ++ show off)
          t <- truncateFd fd off
          s <- fsyncFd fd
          case (t, s) of
            (Right (), Right ()) -> pure (Right ())
            _ -> do
              logError
                ( "failed to truncate " ++ fmPath file ++ " which has uncommitted records starting at offset "
                    ++ show off ++ "; cannot guarantee future recoveries will succeed so terminating recovery; "
                    ++ "inspect and trim this file and manually retry recovery to continue"
                )
              pure (Left Corruption)
      | otherwise = do
          -- An uncommitted tail anywhere but the last file cannot come from a
          -- crash, because recovery trims the last file before a newer one is
          -- started.
          logError ("file " ++ fmPath file ++ " ended with uncommitted records but isn't the last wal file")
          pure (Left Corruption)

-- | Replay a whole directory.  Returns the LSN reached and the highest end
-- LSN among the snapshots that contributed.
loadDatabase
  :: FilePath
  -> Maybe ([Record] -> IO (Either DBCode ()))
  -> Maybe Word64
  -> Bool
  -> IO (Either DBCode (Word64, Word64))
loadDatabase dir apply target truncateTail = do
  found <- findFiles dir
  case found of
    Left e -> do
      warn ("couldn't list files in " ++ dir)
      pure (Left e)
    Right files -> do
      curLsn <- newIORef 0
      maxSnapEnd <- newIORef 0
      let total = length files
          go [] = pure (Right ())
          go ((idx, file) : rest) = do
            cur <- readIORef curLsn
            decision <- consider cur file
            case decision of
              Left e -> pure (Left e)
              Right False -> go rest
              Right True -> do
                info ("loading file " ++ fmPath file)
                r <- loadLogFile dir file curLsn target (idx == total - 1) truncateTail apply
                case r of
                  Left e -> do
                    reached <- readIORef curLsn
                    warn
                      ( "couldn't load logfile " ++ fmPath file ++ " (recovered through LSN "
                          ++ show reached ++ "): " ++ dbCodeMessage e
                      )
                    pure (Left e)
                  Right () -> do
                    after <- readIORef curLsn
                    when (after /= cur && fmSnapshot file) $
                      modifyIORef' maxSnapEnd (max (fmEndExclusive file))
                    go rest
          -- Whether to read a file at all; 'Left' aborts the recovery.
          consider cur file
            | not (fmSnapshot file) = pure (Right True)
            | fmEndExclusive file < cur = do
                info ("skipping unneeded snapshot file " ++ fmPath file)
                pure (Right False)
            | Just t <- target, fmEndExclusive file > t = do
                info ("skipping snapshot file " ++ fmPath file ++ ", which ends past target LSN " ++ show t)
                pure (Right False)
            | fmBegin file > cur = do
                warn ("missing data detected: gap at LSN " ++ show cur)
                pure (Left NotFound)
            | otherwise = pure (Right True)
      r <- go (zip [0 :: Int ..] files)
      case r of
        Left e -> pure (Left e)
        Right () -> do
          cur <- readIORef curLsn
          case target of
            Just t | cur /= t -> do
              warn ("missing data detected: loaded LSN " ++ show cur ++ " < target LSN " ++ show t)
              pure (Left NotFound)
            _ -> do
              snapEnd <- readIORef maxSnapEnd
              pure (Right (cur, snapEnd))

-- | Recover a database, applying every committed batch through @apply@.  It
-- loads up to the target LSN if one is given, and everything otherwise.
-- Returns the LSN loaded and the highest end LSN among the snapshots used.
load
  :: FilePath
  -> Maybe Word64
  -> ([Record] -> IO (Either DBCode ()))
  -> IO (Either DBCode (Word64, Word64))
load dir target apply = loadDatabase dir (Just apply) target True

-- | Check the integrity of a database without changing it; returns the
-- highest valid LSN.
verify :: FilePath -> IO (Either DBCode Word64)
verify dir = fmap fst <$> loadDatabase dir Nothing Nothing False

-- | The total size of the log files in a directory.
logBytes :: FilePath -> IO Int
logBytes dir = do
  found <- findFiles dir
  case found of
    Left _ -> do
      warn ("couldn't find files for cleanup in " ++ dir)
      pure 0
    Right files -> pure (sum [fromIntegral (fmBytes f) | f <- files, not (fmSnapshot f)])

-- | Among the snapshots that cover @lsn@, the one recovery would read first.
longestSnapshot :: [FileMeta] -> Word64 -> Maybe FileMeta
longestSnapshot files lsn =
  case [f | f <- files, fmSnapshot f, fmBegin f <= lsn, fmEndExclusive f > lsn] of
    [] -> Nothing
    candidates -> Just (foldr1 (\a b -> if compareFiles a b == GT then b else a) candidates)

-- | Delete the files recovery no longer needs: snapshots off the chain that
-- recovery follows from LSN 0, and log files that hold only LSNs the chain
-- covers.
cleanup :: FilePath -> IO ()
cleanup dir = do
  info "cleaning up log files"
  found <- findFiles dir
  case found of
    Left _ -> warn ("couldn't find files for cleanup in " ++ dir)
    Right files -> do
      let chain lsn = case longestSnapshot files lsn of
            Nothing -> ([], lsn)
            Just s -> let (more, end) = chain (fmEndExclusive s) in (s : more, end)
          (snapshots, missingLsn) = chain 0
          -- A log file is not needed if a later one starts at or before the
          -- first LSN the snapshots lack: everything in it is older.
          neededLogs = dropCovered [f | f <- files, not (fmSnapshot f)]
          dropCovered (_ : next : rest) | fmBegin next <= missingLsn = dropCovered (next : rest)
          dropCovered logs = logs
          needed = Set.fromList (map fmPath (snapshots ++ neededLogs))
      forM_ snapshots $ \s -> info ("snapshot retained " ++ fmPath s)
      forM_ files $ \f ->
        if fmPath f `Set.member` needed
          then debug ("file " ++ fmPath f ++ " needed for recovery; retaining")
          else do
            info ("file " ++ fmPath f ++ " not needed for recovery; cleaning up")
            r <- unlinkFile (dir </> fmPath f)
            case r of
              Left _ -> warn ("failed to remove " ++ fmPath f ++ " during cleanup")
              Right () -> pure ()

-- | The length of the longest prefix of a log file that holds only whole
-- records with an LSN below @lsn@.  The prefix ends at the first record at or
-- after @lsn@, at a zeroed header, or at a record cut short by the end of the
-- file.
bytesBelowLsn :: Fd -> Word64 -> IO (Either DBCode Int64)
bytesBelowLsn fd lsn = do
  r <- newReader fd
  let loop = do
        recordOff <- readerOffset r
        h <- readFull r itemHeaderSize
        case h of
          ReadEof -> pure (Right recordOff)
          ReadErr e -> do
            logError ("error reading log file: " ++ showErrno e)
            pure (Left Corruption)
          ReadOk hdrBytes
            | BS.all (== 0) hdrBytes -> pure (Right recordOff)
            | otherwise -> case parseHeader hdrBytes of
                Nothing -> do
                  logError ("invalid item header at offset " ++ show recordOff)
                  pure (Left Corruption)
                Just hdr
                  | hLsn hdr >= lsn -> pure (Right recordOff)
                  | otherwise -> do
                      let toSkip = payloadBytes hdr
                      skipped <- skipBytes r toSkip
                      case skipped of
                        Left e -> do
                          logError ("error skipping a record in log file: " ++ showErrno e)
                          pure (Left Corruption)
                        Right n
                          | n < toSkip -> pure (Right recordOff)
                          | otherwise -> loop
  loop

-- | Remove every commit at or after @lsn@ from the files of a directory:
-- delete the snapshots that end past @lsn@ and the log files that start at or
-- after it, and cut the remaining log files before their first record at or
-- after @lsn@.
--
-- Call it only after 'load' recovered exactly up to @lsn@, which proves that
-- the files left still recover the database to that point.
discardFrom :: FilePath -> Word64 -> IO (Either DBCode ())
discardFrom dir lsn = do
  found <- findFiles dir
  case found of
    Left e -> pure (Left e)
    Right files -> do
      -- Newest first, each deletion made durable before the next: after a
      -- crash here the files left are the oldest part of the history, which
      -- a normal open recovers and a repeated truncation finishes.
      deleted <- foldM deleteIfPast (Right ()) (reverse files)
      case deleted of
        Left e -> pure (Left e)
        Right () -> foldM trim (Right ()) [f | f <- files, not (fmSnapshot f), fmBegin f < lsn]
  where
    pastLsn f
      | fmSnapshot f = fmEndExclusive f > lsn
      | otherwise = fmBegin f >= lsn

    deleteIfPast (Left e) _ = pure (Left e)
    deleteIfPast (Right ()) f
      | not (pastLsn f) = pure (Right ())
      | otherwise = do
          info ("deleting " ++ fmPath f ++ ", which holds commits at or after LSN " ++ show lsn)
          u <- unlinkFile (dir </> fmPath f)
          s <- either (pure . Left) (const (fsyncDirectory dir)) u
          case s of
            Right () -> pure (Right ())
            Left e -> do
              logError ("failed to delete " ++ fmPath f ++ ": " ++ showErrno e)
              pure (Left (errnoToDBCode e))

    trim (Left e) _ = pure (Left e)
    trim (Right ()) f = do
      opened <- openFile (dir </> fmPath f) [ReadWrite]
      case opened of
        Left e -> do
          logError ("couldn't open " ++ fmPath f ++ ": " ++ showErrno e)
          pure (Left (errnoToDBCode e))
        Right fd -> flip finally (closeFd fd) $ do
          keep <- bytesBelowLsn fd lsn
          case keep of
            Left e -> pure (Left e)
            Right n
              | n == fmBytes f -> pure (Right ())
              | otherwise -> do
                  info ("truncating " ++ fmPath f ++ " to " ++ show n ++ " bytes, before LSN " ++ show lsn)
                  t <- truncateFd fd n
                  s <- either (pure . Left) (const (fsyncFd fd)) t
                  case s of
                    Right () -> pure (Right ())
                    Left e -> do
                      logError ("failed to truncate " ++ fmPath f ++ ": " ++ showErrno e)
                      pure (Left (errnoToDBCode e))
