-- | The database: an in-memory key-value store made durable by a write-ahead
-- log and snapshots.
--
-- = In memory
--
-- Items live in a fixed number of /stripes/, chosen by a hash of the key.
-- Each stripe is an immutable map behind a mutable reference.  Readers take
-- the current map without locking; writers of a stripe are serialised by its
-- lock and install a new map.  Keys and values are stored unpinned, so
-- millions of small items do not fragment the heap.
--
-- Because a stripe's map is never mutated in place, collecting the current
-- map of every stripe yields a consistent image of the whole database for
-- free.  That image is what a snapshot writes, while the database goes on
-- accepting changes.
--
-- = On disk
--
-- 'put' and 'remove' append a record to their stripe's pending buffer.
-- Buffers are written out to the log early once one of them, or all of them
-- together, grow large, so a big batch does not have to fit in memory twice.
-- 'sync' writes the rest, ends the batch with a commit record, and @fsync@s;
-- the changes are durable once it returns.  The file format is described in "Ramdb.Format"
-- and the recovery rules in "Ramdb.Reader".
--
-- = Concurrency
--
-- 'get' and its variants, 'getEach', 'put' and 'remove' may run concurrently
-- with one another.  'get' and 'getEach' may also run during 'sync'.  A 'put'
-- or 'remove' must never overlap a 'sync' or 'syncAndSnapshot': it would be
-- unclear which commit holds the change.  The C++ engine stops the process
-- when it detects such an overlap, and so does this one (see
-- 'Hogd.Base.Panic.panic').
--
-- = Memory limit
--
-- The heap size given at open is a budget for the items themselves: each is
-- charged its record size, @align8 (24 + key + value)@, and a 'put' that
-- would exceed the budget fails with 'NoMemory'.  This is the quantity the
-- C++ engine bump-allocates, but that engine also loses part of its heap to
-- loglets reserved for compaction, to loglets buffering disk writes, to
-- fragmentation, and during recovery to the replay buffer.  A given heap size
-- therefore holds somewhat more here than it does there, and the process's
-- real footprint is larger than the budget by the garbage collector's
-- per-object overhead (on the order of 130 bytes an item).
module Ramdb.Database
  ( Database
    -- * Opening
  , Options (..)
  , defaultOptions
  , OpenMode (..)
  , check
  , open
  , openLsn
  , openTruncate
  , openWith
  , close
    -- * Reading
  , get
  , getIfType
  , getIfTypeSized
  , getSize
  , getType
  , getEach
  , getEachParallel
    -- * Writing
  , put
  , remove
  , sync
    -- * Snapshots
  , Snapshot
  , syncAndSnapshot
  , awaitSnapshot
  , pollSnapshot
  , snapshotRecommended
    -- * Statistics
  , currentLsn
  , itemCount
  , heapBytesUsed
  , diskBytesWritten
  , snapshotBytesWritten
  , uncoveredWalBytes
  , lastSnapshotBytes
  , snapshotInProgress
  ) where

import Control.Concurrent
import Control.Exception
import Control.Monad
import Data.Array (Array, bounds, elems, listArray, (!))
import Data.Bits (popCount, (.&.))
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Builder.Extra qualified as B
import Data.ByteString.Lazy qualified as BL
import Data.ByteString.Short (ShortByteString)
import Data.ByteString.Short qualified as SBS
import Data.IORef
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as Map
import Data.Word (Word32, Word64, Word8)
import Hogd.Base.Log
import Hogd.Base.Panic (panicIO)
import Ramdb.Crc32c (crc32c, crc32cExtend)
import Ramdb.Format
import Ramdb.Posix
import Ramdb.Reader qualified as Reader
import Ramdb.Types

-- | A stored item.  The LSN is that of the commit that holds (or will hold)
-- its latest write, which is what selects the items of a snapshot.
data Entry = Entry
  { enType :: !Word8
  , enLsn :: !Word64
  , enValue :: !ShortByteString
  }

type ItemMap = Map ShortByteString Entry

-- | Log records of one stripe that have not been written to the log yet,
-- newest first.
data Pending = Pending
  { pdRecords :: [ByteString]
  , pdBytes :: !Int
  }

noPending :: Pending
noPending = Pending [] 0

data Stripe = Stripe
  { stLock :: !(MVar Pending)
    -- ^ Held while changing the stripe, so that the order of its log records
    -- is the order its map changed in.
  , stMap :: !(IORef ItemMap)
  }

-- | The state of the log file being appended to.
data Wal = Wal
  { walFd :: !Fd
  , walCrc :: !Word32
    -- ^ Checksum of the records written since the last commit record.
  , walBytesInFile :: !Int
    -- ^ Record bytes written to this file, which decides when to start the
    -- next one.
  , walFailed :: !Bool
    -- ^ A write failed.  The log's tail is then unknown, so every later sync
    -- fails too.
  }

data Database = Database
  { dbDir :: !FilePath
  , dbStripes :: !(Array Int Stripe)
  , dbBudget :: !Int
  , dbUsed :: !(IORef Int)
  , dbCurLsn :: !(IORef Word64)
    -- ^ The LSN given to changes made now: the number of commits so far.
  , dbSyncLock :: !(MVar ())
  , dbSyncActive :: !(IORef Bool)
  , dbWal :: !(MVar Wal)
  , dbPendingBytes :: !(IORef Int)
    -- ^ Record bytes buffered in the stripes, not yet written to the log.
  , dbSweepLock :: !(MVar ())
  , dbBytesOut :: !(IORef Int)
  , dbFileThreshold :: !Int
  , dbStripeBufferBytes :: !Int
  , dbBufferBytes :: !Int
  , dbSnapshotRunning :: !(IORef Bool)
  , dbLastSnapshot :: !(IORef (Maybe Snapshot))
  , dbMaxSnapshotEnd :: !(IORef Word64)
    -- ^ The highest end LSN of any snapshot loaded during recovery or
    -- completed since.
  , dbWalBytesAtOpen :: !Int
  , dbCoveredWalBytes :: !(IORef Int)
  , dbLastSnapshotBytes :: !(IORef Int)
  , dbSnapBytesOut :: !(IORef Int)
  , dbCleanupSignal :: !(MVar ())
  , dbCleanupDone :: !(MVar ())
  , dbClosed :: !(IORef Bool)
  }

data Options = Options
  { optLogFileSizeThreshold :: !Int
    -- ^ Once a log file holds more record bytes than this, the next commit
    -- starts a new file.
  , optStripes :: !Int
    -- ^ Number of stripes; a power of two.
  , optStripeBufferBytes :: !Int
    -- ^ A stripe whose unwritten log records exceed this many bytes writes
    -- them to the log without waiting for the next sync.
  , optBufferBytes :: !Int
    -- ^ When the unwritten log records of all stripes together exceed this
    -- many bytes, every stripe writes its records to the log.
  }
  deriving (Eq, Show)

defaultOptions :: Options
defaultOptions =
  Options
    { optLogFileSizeThreshold = diskLogFileThreshold
    , optStripes = 4096
    , optStripeBufferBytes = 256 * 1024
    , optBufferBytes = 64 * 1024 * 1024
    }

data OpenMode
  = -- | Recover everything on disk.
    OpenLatest
  | -- | Recover up to an LSN and leave the later commits on disk.
    OpenAtLsn !Word64
  | -- | Recover up to an LSN and delete the later commits from disk.
    OpenTruncateAt !Word64
  deriving (Eq, Show)

-- | Records are gathered into writes of about this size.
writeBatchSize :: Int
writeBatchSize = 1024 * 1024

(</>) :: FilePath -> FilePath -> FilePath
dir </> name = dir ++ "/" ++ name

--------------------------------------------------------------------------------
-- Opening and closing

-- | Check the integrity of the database at a path without changing its
-- files.  Returns the highest valid LSN; 0 for a new or empty directory,
-- which is created if it does not exist.
check :: FilePath -> Int -> IO (Either DBCode Word64)
check path _heapSize = do
  d <- ensureDirectory path
  case d of
    Left e -> do
      logError ("couldn't create directory: " ++ showErrno e)
      pure (Left (errnoToDBCode e))
    Right () -> do
      r <- Reader.verify path
      case r of
        Left e -> logError ("failed to check database: " ++ dbCodeMessage e) >> pure (Left e)
        Right lsn -> pure (Right lsn)

-- | Open the database at a path with a heap budget in bytes, recovering
-- everything on disk.  The directory is created if it does not exist.
--
-- Recovery is all or nothing: 'Corruption' if any file fails validation,
-- 'NotFound' if the files leave a gap.  An uncommitted tail on the newest
-- log, as a crash leaves behind, is cut off.
open :: FilePath -> Int -> IO (Either DBCode Database)
open = openWith defaultOptions OpenLatest

-- | Open the database and load only up to an LSN.  The later commits are
-- left on disk, apart from any in a log file named for that LSN, which this
-- run starts afresh; a later 'open' recovers them again and skips whatever
-- was committed in their place.  Use 'openTruncate' to write from an earlier
-- LSN onwards.
openLsn :: FilePath -> Word64 -> Int -> IO (Either DBCode Database)
openLsn path lsn = openWith defaultOptions (OpenAtLsn lsn) path

-- | Open the database, load it up to an LSN, and delete every later commit
-- from disk before accepting writes.  It fails, deleting nothing, if the
-- files on disk cannot recover the database up to that LSN.
openTruncate :: FilePath -> Word64 -> Int -> IO (Either DBCode Database)
openTruncate path lsn = openWith defaultOptions (OpenTruncateAt lsn) path

openWith :: Options -> OpenMode -> FilePath -> Int -> IO (Either DBCode Database)
openWith opts mode path heapSize
  | optStripes opts < 1 || popCount (optStripes opts) /= 1 =
      panicIO "ramdb: the number of stripes must be a power of two"
  | otherwise = do
      d <- ensureDirectory path
      case d of
        Left e -> do
          logError ("couldn't create directory: " ++ showErrno e)
          pure (Left (errnoToDBCode e))
        Right () -> recover
  where
    budget = (max 0 heapSize + logletRegionSize - 1) `div` logletRegionSize * logletRegionSize
    target = case mode of
      OpenLatest -> Nothing
      OpenAtLsn lsn -> Just lsn
      OpenTruncateAt lsn -> Just lsn

    recover = do
      let n = optStripes opts
      stripes <- listArray (0, n - 1) <$> replicateM n (Stripe <$> newMVar noPending <*> newIORef Map.empty)
      used <- newIORef 0
      loaded <- Reader.load path target (applyRecovered stripes budget used)
      case loaded of
        Left e -> do
          logError ("failed to load database: " ++ dbCodeMessage e)
          pure (Left e)
        Right (lsn, snapEnd) -> do
          -- Without this, the next open would replay the commits after the
          -- target and then skip the new commits that reuse their LSNs.  It
          -- must happen before the first log file of this run is created.
          truncated <- case mode of
            OpenTruncateAt _ -> Reader.discardFrom path lsn
            _ -> pure (Right ())
          case truncated of
            Left e -> do
              logError
                ( "failed to delete commits at or after LSN " ++ show lsn ++ ": "
                    ++ dbCodeMessage e
                )
              pure (Left e)
            Right () -> start stripes used lsn snapEnd

    start stripes used lsn snapEnd = do
      created <- createLogFile path lsn
      case created of
        Left e -> do
          warn ("couldn't create initial file: " ++ showErrno e)
          pure (Left (errnoToDBCode e))
        Right fd -> do
          if lsn == 0
            then info "no existing database found; creating a new database."
            else do
              count <- sum <$> mapM (fmap Map.size . readIORef . stMap) (elems stripes)
              info ("loaded up to LSN " ++ show lsn ++ ", " ++ show count ++ " items")
          walBytes <- Reader.logBytes path
          db <-
            Database path stripes budget used
              <$> newIORef lsn
              <*> newMVar ()
              <*> newIORef False
              <*> newMVar (Wal fd 0 0 False)
              <*> newIORef 0
              <*> newMVar ()
              <*> newIORef 0
              <*> pure (optLogFileSizeThreshold opts)
              <*> pure (optStripeBufferBytes opts)
              <*> pure (optBufferBytes opts)
              <*> newIORef False
              <*> newIORef Nothing
              <*> newIORef snapEnd
              <*> pure walBytes
              <*> newIORef 0
              <*> newIORef 0
              <*> newIORef 0
              <*> newEmptyMVar
              <*> newEmptyMVar
              <*> newIORef False
          _ <- forkIO (cleanupWorker db `finally` putMVar (dbCleanupDone db) ())
          signalCleanup db
          pure (Right db)

-- | Create (or empty) the log file that starts at an LSN and make its
-- directory entry durable.
createLogFile :: FilePath -> Word64 -> IO (Either Errno Fd)
createLogFile dir lsn = do
  opened <- openFile (dir </> logFileName lsn) [WriteOnly, Create, Truncate]
  case opened of
    Left e -> pure (Left e)
    Right fd -> do
      -- Without this the file could disappear after a crash.
      synced <- fsyncDirectory dir
      case synced of
        Left e -> closeFd fd >> pure (Left e)
        Right () -> do
          debug ("created log file " ++ logFileName lsn)
          pure (Right fd)

-- | Install one committed batch during recovery.
applyRecovered :: Array Int Stripe -> Int -> IORef Int -> [Reader.Record] -> IO (Either DBCode ())
applyRecovered stripes budget used = go
  where
    go [] = pure (Right ())
    go (rec : rest) = do
      let key = Reader.recKey rec
          ref = stMap (stripeOf stripes key)
          skey = SBS.toShort key
      m <- readIORef ref
      let oldCost = maybe 0 (entryCost skey) (Map.lookup skey m)
      if Reader.recTombstone rec
        then do
          writeIORef ref $! Map.delete skey m
          modifyIORef' used (subtract oldCost)
          go rest
        else do
          let value = SBS.toShort (Reader.recValue rec)
              cost = itemCost (SBS.length skey) (SBS.length value)
          u <- readIORef used
          if u + cost - oldCost > budget
            then do
              logError "couldn't apply change: out of memory"
              pure (Left NoMemory)
            else do
              writeIORef ref $! Map.insert skey (Entry (Reader.recType rec) (Reader.recLsn rec) value) m
              writeIORef used $! u + cost - oldCost
              go rest

-- | Stop the database.  An in-flight snapshot is awaited, so it is durable
-- when this returns.  Changes made since the last 'sync' are not written:
-- like a crash, closing keeps exactly what was committed.
--
-- Reads still work on a closed database; writes and syncs fail with
-- 'Internal'.
close :: Database -> IO ()
close db = do
  already <- atomicModifyIORef' (dbClosed db) (\c -> (True, c))
  unless already $ do
    readIORef (dbLastSnapshot db) >>= mapM_ awaitSnapshot
    signalCleanup db
    readMVar (dbCleanupDone db)
    wal <- takeMVar (dbWal db)
    closeFd (walFd wal)
    putMVar (dbWal db) wal {walFailed = True}

--------------------------------------------------------------------------------
-- Stripes

stripeOf :: Array Int Stripe -> ByteString -> Stripe
stripeOf stripes key = stripes ! (fromIntegral (crc32c key) .&. snd (bounds stripes))
{-# INLINE stripeOf #-}

entryCost :: ShortByteString -> Entry -> Int
entryCost key e = itemCost (SBS.length key) (SBS.length (enValue e))

lookupEntry :: Database -> ByteString -> IO (Maybe Entry)
lookupEntry db key = Map.lookup (SBS.toShort key) <$> readIORef (stMap (stripeOf (dbStripes db) key))

-- | Charge (or refund) bytes against the heap budget; 'False' if the budget
-- does not allow it.
reserve :: Database -> Int -> IO Bool
reserve db delta = atomicModifyIORef' (dbUsed db) $ \u ->
  if delta > 0 && u + delta > dbBudget db then (u, False) else (u + delta, True)

--------------------------------------------------------------------------------
-- Reading

-- | Find the item for a key.
get :: Database -> ByteString -> IO (Either DBCode DBItem)
get db key =
  maybe (Left NotFound) (\e -> Right (DBItem (enType e) (SBS.fromShort (enValue e))))
    <$> lookupEntry db key

-- | Find the value for a key if its item has the given type; 'TypeMismatch'
-- if it has another.
getIfType :: Database -> ByteString -> Word8 -> IO (Either DBCode ByteString)
getIfType db key ty = do
  found <- lookupEntry db key
  pure $ case found of
    Nothing -> Left NotFound
    Just e
      | enType e /= ty -> Left TypeMismatch
      | otherwise -> Right (SBS.fromShort (enValue e))

-- | Like 'getIfType', but the value must also be exactly the given size;
-- 'TypeMismatch' otherwise.
getIfTypeSized :: Database -> ByteString -> Word8 -> Int -> IO (Either DBCode ByteString)
getIfTypeSized db key ty size = do
  found <- lookupEntry db key
  pure $ case found of
    Nothing -> Left NotFound
    Just e
      | enType e /= ty || SBS.length (enValue e) /= size -> Left TypeMismatch
      | otherwise -> Right (SBS.fromShort (enValue e))

-- | The size of an item's value.
getSize :: Database -> ByteString -> IO (Either DBCode Int)
getSize db key = maybe (Left NotFound) (Right . SBS.length . enValue) <$> lookupEntry db key

-- | An item's type byte.
getType :: Database -> ByteString -> IO (Either DBCode Word8)
getType db key = maybe (Left NotFound) (Right . enType) <$> lookupEntry db key

visitStripe :: (ByteString -> Word8 -> ByteString -> IO ()) -> Stripe -> IO ()
visitStripe fn stripe = do
  m <- readIORef (stMap stripe)
  void (Map.traverseWithKey (\k e -> fn (SBS.fromShort k) (enType e) (SBS.fromShort (enValue e))) m)

-- | Call a function with the key, type and value of every item.  Each stripe
-- is visited as it stood at one instant; changes made while the walk is in
-- progress may or may not be seen.
getEach :: Database -> (ByteString -> Word8 -> ByteString -> IO ()) -> IO ()
getEach db fn = mapM_ (visitStripe fn) (elems (dbStripes db))

-- | 'getEach' spread over the runtime's capabilities.  The function is
-- called from several threads at once.
getEachParallel :: Database -> (ByteString -> Word8 -> ByteString -> IO ()) -> IO ()
getEachParallel db fn = do
  workers <- getNumCapabilities
  let stripes = elems (dbStripes db)
      per = max 1 ((length stripes + workers - 1) `div` workers)
      groups = chunksOf per stripes
  results <- forM groups $ \grp -> do
    done <- newEmptyMVar
    _ <- forkIO (try (mapM_ (visitStripe fn) grp) >>= putMVar done)
    pure done
  outcomes <- mapM takeMVar results
  forM_ outcomes $ \case
    Left (e :: SomeException) -> throwIO e
    Right () -> pure ()

chunksOf :: Int -> [a] -> [[a]]
chunksOf _ [] = []
chunksOf n xs = let (a, b) = splitAt n xs in a : chunksOf n b

--------------------------------------------------------------------------------
-- Writing

-- | Change one stripe: append a log record and install a new map.
--
-- Runs with asynchronous exceptions masked.  The record and the map change
-- are made together or not at all, so an interrupted writer cannot leave an
-- item in memory that the log does not have.
withStripe
  :: Database
  -> ByteString
  -> (ItemMap -> Word64 -> IO (Either DBCode (ByteString, ItemMap)))
  -> IO (Either DBCode ())
withStripe db key change = do
  closed <- readIORef (dbClosed db)
  if closed
    then pure (Left Internal)
    else do
      result <- mask_ $ do
        let stripe = stripeOf (dbStripes db) key
        pending <- takeMVar (stLock stripe)
        -- Checked under the stripe lock: a sync that already drained this
        -- stripe released the lock before this acquisition, so the flag is
        -- seen here.  See 'sync'.
        active <- readIORef (dbSyncActive db)
        when active $ do
          putMVar (stLock stripe) pending
          panicIO "ramdb: put() or remove() overlapped sync()"
        m <- readIORef (stMap stripe)
        lsn <- readIORef (dbCurLsn db)
        -- Build the record and the new map in full before touching anything,
        -- so that a failure here leaves the stripe as it was.
        changed <-
          (change m lsn >>= traverse (\(r, m') -> (,) <$> evaluate r <*> evaluate m'))
            `onException` putMVar (stLock stripe) pending
        case changed of
          Left e -> putMVar (stLock stripe) pending >> pure (Left e)
          Right (record, m') -> do
            writeIORef (stMap stripe) m'
            let size = BS.length record
                pending' = Pending (record : pdRecords pending) (pdBytes pending + size)
            total <- atomicModifyIORef' (dbPendingBytes db) (\n -> (n + size, n + size))
            if pdBytes pending' <= dbStripeBufferBytes db
              then putMVar (stLock stripe) pending'
              else flushStripe db stripe pending'
            pure (Right total)
      case result of
        Left e -> pure (Left e)
        Right total -> Right () <$ when (total > dbBufferBytes db) (flushAll db)

-- | Write a stripe's buffer to the log early, so that a large batch does not
-- sit in memory until the next sync.  The caller holds the stripe's lock,
-- which this releases; holding it across the write keeps the stripe's records
-- in order in the log.  If the write is interrupted the records simply stay
-- buffered.
flushStripe :: Database -> Stripe -> Pending -> IO ()
flushStripe db stripe pending = do
  flushed <- try (modifyMVar_ (dbWal db) (\wal -> appendRecords db wal (reverse (pdRecords pending))))
  case flushed of
    Right () -> do
      atomicModifyIORef' (dbPendingBytes db) (\n -> (n - pdBytes pending, ()))
      putMVar (stLock stripe) noPending
    Left (e :: SomeException) -> putMVar (stLock stripe) pending >> throwIO e

-- | Write every stripe's buffer to the log.  One thread does this at a time;
-- a second one that finds it in progress leaves it to the first.
flushAll :: Database -> IO ()
flushAll db = do
  mine <- tryTakeMVar (dbSweepLock db)
  forM_ mine $ \() ->
    flip finally (putMVar (dbSweepLock db) ()) $
      forM_ (elems (dbStripes db)) $ \stripe -> mask_ $ do
        pending <- takeMVar (stLock stripe)
        if null (pdRecords pending)
          then putMVar (stLock stripe) pending
          else flushStripe db stripe pending

-- | Insert an item, replacing any item with the same key.
--
-- 'TooBig' if the item exceeds the limits of 'itemFits'; 'NoMemory' if the
-- heap budget is exhausted.
put :: Database -> ByteString -> Word8 -> ByteString -> IO (Either DBCode ())
put db key ty value
  | not (itemFits (BS.length key) (BS.length value)) = pure (Left TooBig)
  -- The log format has no record for an empty key: recovery rejects one.
  | BS.null key = pure (Left Internal)
  | otherwise = withStripe db key $ \m lsn -> do
      let skey = SBS.toShort key
          oldCost = maybe 0 (entryCost skey) (Map.lookup skey m)
          cost = itemCost (BS.length key) (BS.length value)
      admitted <- reserve db (cost - oldCost)
      pure $
        if admitted
          then Right (encodeItem ty lsn key value, Map.insert skey (Entry ty lsn (SBS.toShort value)) m)
          else Left NoMemory

-- | Delete an item.  It is not an error if the item does not exist.
remove :: Database -> ByteString -> IO (Either DBCode ())
remove db key
  | BS.null key = pure (Left Internal)
  -- No such key can be stored, and its tombstone would not be a valid record.
  | not (itemFits (BS.length key) 0) = pure (Right ())
  | otherwise = withStripe db key $ \m lsn -> do
      let skey = SBS.toShort key
      forM_ (Map.lookup skey m) $ \old -> reserve db (negate (entryCost skey old))
      pure (Right (encodeTombstone lsn key, Map.delete skey m))

-- | Write records to the log, in batches.  A failed write marks the log as
-- failed; the caller's records are then dropped, as nothing after the failure
-- can be committed anyway.
appendRecords :: Database -> Wal -> [ByteString] -> IO Wal
appendRecords db = go
  where
    go wal [] = pure wal
    go wal records
      | walFailed wal = pure wal
      | otherwise = do
          let (batch, rest) = takeBatch 0 records
              bytes = BS.concat batch
          written <- writeAll (walFd wal) bytes
          case written of
            Left e -> do
              warn ("couldn't write change record to disk: " ++ showErrno e)
              pure wal {walFailed = True}
            Right () -> do
              atomicModifyIORef' (dbBytesOut db) (\n -> (n + BS.length bytes, ()))
              go
                wal
                  { walCrc = crc32cExtend (walCrc wal) bytes
                  , walBytesInFile = walBytesInFile wal + BS.length bytes
                  }
                rest
    takeBatch _ [] = ([], [])
    takeBatch size (r : rs)
      | size > 0 && size + BS.length r > writeBatchSize = ([], r : rs)
      | otherwise = let (b, rest) = takeBatch (size + BS.length r) rs in (r : b, rest)

-- | Make every change so far durable.  Returns the database's new LSN, which
-- identifies this sync point: 'openLsn' with it restores exactly the state
-- synced here.
--
-- No 'put' or 'remove' may overlap this call; see the module description.
sync :: Database -> IO (Either DBCode Word64)
sync db = fmap fst <$> syncThen db (pure ())

-- | 'sync', then run an action at the sync point: after the commit is
-- durable and while writers are still excluded.
syncThen :: Database -> IO a -> IO (Either DBCode (Word64, a))
syncThen db atSyncPoint = do
  closed <- readIORef (dbClosed db)
  if closed
    then pure (Left Internal)
    else withMVar (dbSyncLock db) $ \_ ->
      -- Uninterruptible: once the stripes are drained, their records exist
      -- only here until they are written.
      uninterruptibleMask_ $
        (writeIORef (dbSyncActive db) True >> commit)
          `finally` writeIORef (dbSyncActive db) False
  where
    commit = do
      -- A writer that passed its check of the flag before this sync began
      -- still holds its stripe lock; that is the overlap the flag alone
      -- cannot see, so stop on it here.
      drained <- forM (elems (dbStripes db)) $ \stripe -> do
        taken <- tryTakeMVar (stLock stripe)
        case taken of
          Nothing -> panicIO "ramdb: put() or remove() overlapped sync()"
          Just pending -> do
            putMVar (stLock stripe) noPending
            pure (reverse (pdRecords pending))
      writeIORef (dbPendingBytes db) 0
      modifyMVar (dbWal db) $ \wal0 ->
        if walFailed wal0
          then pure (wal0, Left IO)
          else do
            wal1 <- appendRecords db wal0 (concat drained)
            if walFailed wal1
              then pure (wal1, Left IO)
              else do
                lsn <- readIORef (dbCurLsn db)
                written <- writeAll (walFd wal1) (encodeCommit (walCrc wal1) lsn)
                synced <- either (pure . Left) (const (fsyncFd (walFd wal1))) written
                case synced of
                  Left e -> do
                    warn ("couldn't sync commit record to disk: " ++ showErrno e)
                    pure (wal1 {walFailed = True}, Left IO)
                  Right () -> do
                    writeIORef (dbCurLsn db) (lsn + 1)
                    extra <- atSyncPoint
                    wal2 <- rollOver (wal1 {walCrc = 0}) (lsn + 1)
                    pure (wal2, Right (lsn + 1, extra))

    -- Start a new log file once the current one is large enough.
    rollOver wal lsn
      | walBytesInFile wal <= dbFileThreshold db = pure wal
      | otherwise = do
          created <- createLogFile (dbDir db) lsn
          case created of
            Left e -> do
              warn ("couldn't create next file: " ++ showErrno e)
              pure wal {walFailed = True}
            Right fd -> do
              closeFd (walFd wal)
              signalCleanup db
              pure (Wal fd 0 0 False)

--------------------------------------------------------------------------------
-- Snapshots

-- | A snapshot that was started by 'syncAndSnapshot'.
newtype Snapshot = Snapshot (MVar (Either DBCode ()))

-- | Wait for a snapshot to finish.  It succeeded only if this returns
-- @Right ()@; until then its end LSN must not be used as the start of an
-- incremental snapshot.
awaitSnapshot :: Snapshot -> IO (Either DBCode ())
awaitSnapshot (Snapshot done) = readMVar done

-- | The snapshot's result, if it has finished.
pollSnapshot :: Snapshot -> IO (Maybe (Either DBCode ()))
pollSnapshot (Snapshot done) = tryReadMVar done

-- | 'sync', then write a snapshot of every item last written at an LSN in
-- @[beginLsn, end)@, where @end@ is the LSN the sync returns.  The snapshot
-- is written in the background; this returns once it has captured its image
-- of the database, after which writes may resume.
--
-- @beginLsn@ must be 0 (a full snapshot) or at most the end LSN of a snapshot
-- that already completed or was loaded at open; anything later would leave a
-- gap that recovery cannot bridge and is rejected with 'TooBig'.
--
-- At most one snapshot runs at a time.  While one is in flight this returns
-- 'Busy' without syncing.  The precondition of 'sync' applies.
syncAndSnapshot :: Database -> Word64 -> IO (Either DBCode (Word64, Snapshot))
syncAndSnapshot db beginLsn = mask $ \restore -> do
  claimed <- atomicModifyIORef' (dbSnapshotRunning db) (\running -> (True, not running))
  if not claimed
    then do
      warn ("rejecting snapshot from lsn " ++ show beginLsn ++ ": a snapshot is already in flight")
      pure (Left Busy)
    else do
      let release = writeIORef (dbSnapshotRunning db) False
          -- The image: every stripe's map as of the sync point.
          capture = mapM (readIORef . stMap) (elems (dbStripes db))
      synced <- restore (syncThen db capture) `onException` release
      case synced of
        Left e -> release >> pure (Left e)
        Right (endLsn, image) -> do
          signalCleanup db
          let path = snapshotFileName beginLsn endLsn
          info ("begin snapshot from lsn " ++ show beginLsn ++ " -> lsn " ++ show endLsn ++ " to " ++ path)
          covered <- readIORef (dbMaxSnapshotEnd db)
          if beginLsn > endLsn
            then do
              warn ("bad snapshot begin and end lsns " ++ show beginLsn ++ " to " ++ show endLsn)
              release
              pure (Left TooBig)
            else
              if beginLsn /= 0 && beginLsn > covered
                then do
                  logError
                    ( "snapshot begin_lsn " ++ show beginLsn ++ " exceeds max snapshot coverage "
                        ++ show covered ++ "; this would create an unrecoverable gap"
                    )
                  release
                  pure (Left TooBig)
                else do
                  -- Everything written so far is durable after the sync, so
                  -- a completed snapshot covers exactly this many log bytes.
                  walBytesAtSync <- (dbWalBytesAtOpen db +) <$> readIORef (dbBytesOut db)
                  done <- newEmptyMVar
                  writeIORef (dbLastSnapshot db) (Just (Snapshot done))
                  _ <- forkIOWithUnmask $ \unmask -> do
                    result <-
                      unmask (writeSnapshot db beginLsn endLsn walBytesAtSync image)
                        `catch` \(e :: SomeException) -> do
                          warn ("snapshot failed: " ++ show e)
                          pure (Left Internal)
                    -- Clear the claim before publishing the result: a caller
                    -- waiting on it may start the next snapshot at once.
                    release
                    putMVar done result
                  pure (Right (endLsn, Snapshot done))

-- | Write the items of an image whose LSN is in @[beginLsn, endLsn)@ to a
-- snapshot file, and make it durable under its final name.
writeSnapshot :: Database -> Word64 -> Word64 -> Int -> [ItemMap] -> IO (Either DBCode ())
writeSnapshot db beginLsn endLsn walBytesAtSync image = do
  debug "snapshot starting in background"
  opened <- openFile (dir </> tmp) [WriteOnly, Create, Truncate]
  case opened of
    Left e -> failed "couldn't create snapshot file" e
    Right fd -> do
      r <- (fsyncDirectory dir >>= either (pure . Left) (const (stream fd))) `finally` closeFd fd
      case r of
        Left e -> failed "snapshot sync failed" e
        Right bytes -> do
          -- Rename only once the file is durable, so that recovery never
          -- sees a partially written snapshot.
          renamed <- renameFile (dir </> tmp) (dir </> path)
          published <- either (pure . Left) (const (fsyncDirectory dir)) renamed
          case published of
            Left e -> failed ("snapshot atomic rename from " ++ tmp ++ " to " ++ path ++ " failed") e
            Right () -> do
              info ("snapshot wrote " ++ show bytes ++ " bytes to storage")
              atomicModifyIORef' (dbSnapBytesOut db) (\n -> (n + bytes, ()))
              -- Coverage moves only now that the snapshot is durable.
              atomicModifyIORef' (dbMaxSnapshotEnd db) (\m -> (max m endLsn, ()))
              writeIORef (dbCoveredWalBytes db) walBytesAtSync
              writeIORef (dbLastSnapshotBytes db) bytes
              -- A completed snapshot may make some files redundant.
              signalCleanup db
              pure (Right ())
  where
    dir = dbDir db
    path = snapshotFileName beginLsn endLsn
    tmp = snapshotTempName beginLsn endLsn

    failed what e = do
      warn (what ++ ": " ++ showErrno e)
      pure (Left (errnoToDBCode e))

    inRange e = enLsn e >= beginLsn && enLsn e < endLsn

    records =
      foldMap
        (Map.foldMapWithKey (\k e -> if inRange e then itemBuilder (enType e) (enLsn e) k (enValue e) else mempty))
        image

    -- Write the records, then the commit record for the last LSN of the
    -- range, and sync.  Returns the record bytes written.
    stream fd = go 0 0 (BL.toChunks (B.toLazyByteStringWith strategy BL.empty records))
      where
        strategy = B.untrimmedStrategy writeBatchSize writeBatchSize
        go !crc !bytes [] = do
          written <- writeAll fd (encodeCommit crc (endLsn - 1))
          synced <- either (pure . Left) (const (fsyncFd fd)) written
          pure (bytes <$ synced)
        go !crc !bytes (chunk : rest) = do
          written <- writeAll fd chunk
          case written of
            Left e -> pure (Left e)
            Right () -> go (crc32cExtend crc chunk) (bytes + BS.length chunk) rest

-- | Whether enough log has accumulated beyond snapshot coverage that a full
-- snapshot would let cleanup reclaim it; 'False' while a snapshot is in
-- flight.
--
-- The threshold scales with the live set, estimated by the size of the last
-- completed snapshot: one snapshot per live-set's-worth of log bounds both
-- snapshot write amplification and recovery reads at about twice the live
-- set.  A floor of 'diskLogCleanupRatio' log files keeps small databases from
-- snapshotting continually.
snapshotRecommended :: Database -> IO Bool
snapshotRecommended db = do
  running <- readIORef (dbSnapshotRunning db)
  if running
    then pure False
    else do
      written <- readIORef (dbBytesOut db)
      covered <- readIORef (dbCoveredWalBytes db)
      lastSize <- readIORef (dbLastSnapshotBytes db)
      let uncovered = dbWalBytesAtOpen db + written - covered
      pure (uncovered >= max (diskLogCleanupRatio * dbFileThreshold db) lastSize)

--------------------------------------------------------------------------------
-- Disk cleanup

signalCleanup :: Database -> IO ()
signalCleanup db = void (tryPutMVar (dbCleanupSignal db) ())

-- | Runs for the life of the database.  Whenever the log grows by a file or
-- a snapshot completes, it checks whether the log files have become large
-- enough to be worth looking for redundant ones.
cleanupWorker :: Database -> IO ()
cleanupWorker db = loop
  where
    loop = do
      takeMVar (dbCleanupSignal db)
      closed <- readIORef (dbClosed db)
      unless closed $ do
        pass `catch` \(e :: SomeException) -> warn ("disk cleanup failed: " ++ show e)
        loop
    pass = do
      bytes <- Reader.logBytes (dbDir db)
      let needed = bytes >= diskLogCleanupRatio * dbFileThreshold db
      debug ("disk logs occupy " ++ show bytes ++ " bytes; cleanup " ++ (if needed then "" else "not ") ++ "needed")
      when needed (Reader.cleanup (dbDir db))

--------------------------------------------------------------------------------
-- Statistics

-- | The LSN the next 'sync' will commit; equivalently, the number of commits
-- the database holds.
currentLsn :: Database -> IO Word64
currentLsn = readIORef . dbCurLsn

-- | The number of items.
itemCount :: Database -> IO Int
itemCount db = sum <$> mapM (fmap Map.size . readIORef . stMap) (elems (dbStripes db))

-- | Bytes charged against the heap budget.
heapBytesUsed :: Database -> IO Int
heapBytesUsed = readIORef . dbUsed

-- | Record bytes written to log files since the database was opened.
diskBytesWritten :: Database -> IO Int
diskBytesWritten = readIORef . dbBytesOut

-- | Record bytes written to snapshot files since the database was opened.
snapshotBytesWritten :: Database -> IO Int
snapshotBytesWritten = readIORef . dbSnapBytesOut

-- | Log bytes that no completed snapshot covers yet.
uncoveredWalBytes :: Database -> IO Int
uncoveredWalBytes db = do
  written <- readIORef (dbBytesOut db)
  covered <- readIORef (dbCoveredWalBytes db)
  pure (dbWalBytesAtOpen db + written - covered)

-- | The size on disk of the last completed snapshot; zero before the first.
lastSnapshotBytes :: Database -> IO Int
lastSnapshotBytes = readIORef . dbLastSnapshotBytes

-- | Whether a snapshot is being written.
snapshotInProgress :: Database -> IO Bool
snapshotInProgress = readIORef . dbSnapshotRunning
