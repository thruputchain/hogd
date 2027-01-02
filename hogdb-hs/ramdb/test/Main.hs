-- | Tests for the storage engine.
--
-- Most cases follow @hogd/ramdb/db_test.cc@: they drive the public API and
-- compare the database against an oracle, across restarts, snapshots,
-- truncations and deliberately damaged files.  The cases about the C++
-- engine's memory layout (loglets, compaction, bucket expansion) have no
-- counterpart here.
--
-- The last group runs the cross-implementation scenarios of
-- @crosscheck/run.sh@ against the real C++ engine when the helper binary is
-- available (see @crosscheck/README.md@).
module Main (main) where

import Control.Concurrent
import Control.Exception
import Control.Monad
import Data.Bits (shiftR, xor)
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.ByteString.Builder qualified as B
import Data.ByteString.Char8 qualified as BC
import Data.ByteString.Lazy qualified as BL
import Data.ByteString.Short qualified as SBS
import Data.IORef
import Data.List (sort)
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as Map
import Data.Word
import Hogd.Base.Bytes (getLE32, putLE32, putLE64)
import Hogd.Base.Log
import Ramdb qualified
import Ramdb (DBCode (..), DBItem (..), OpenMode (..), Options (..))
import Ramdb.Crc32c
import Ramdb.Format
import Ramdb.Types (alignUp8, bigItemThreshold, itemHeaderSize)
import System.Directory
import System.Environment (lookupEnv)
import System.Exit (ExitCode (..))
import System.IO
import System.Posix.Temp (mkdtemp)
import System.Process (readProcessWithExitCode)
import Test.Tasty
import Test.Tasty.HUnit
import Test.Tasty.QuickCheck

--------------------------------------------------------------------------------
-- Fixture

keySize, valueSize, insertions, heap :: Int
keySize = 256
valueSize = 64
insertions = 4096
heap = 256 * 1024 * 1024

type Oracle = Map ByteString ByteString

-- | A database directory, the handle open on it (if any), the expected
-- contents, and a deterministic source of bytes.
data Fixture = Fixture
  { fxDir :: FilePath
  , fxDb :: IORef (Maybe Ramdb.Database)
  , fxOracle :: IORef Oracle
  , fxRng :: IORef Word64
  }

withFixture :: (Fixture -> IO a) -> IO a
withFixture body = do
  tmp <- getTemporaryDirectory
  dir <- mkdtemp (tmp ++ "/ramdb-test-")
  fx <- Fixture dir <$> newIORef Nothing <*> newIORef Map.empty <*> newIORef 0x243F6A8885A308D3
  (openDb fx >> body fx) `finally` (closeDb fx >> removeDirectoryRecursive dir)

db :: Fixture -> IO Ramdb.Database
db fx = readIORef (fxDb fx) >>= maybe (assertFailure "database is not open") pure

closeDb :: Fixture -> IO ()
closeDb fx = do
  readIORef (fxDb fx) >>= mapM_ Ramdb.close
  writeIORef (fxDb fx) Nothing

tryOpen :: Fixture -> Options -> OpenMode -> IO (Either DBCode ())
tryOpen fx opts mode = do
  closeDb fx
  r <- Ramdb.openWith opts mode (fxDir fx) heap
  case r of
    Left e -> pure (Left e)
    Right d -> Right () <$ writeIORef (fxDb fx) (Just d)

openDb :: Fixture -> IO ()
openDb fx = tryOpen fx Ramdb.defaultOptions OpenLatest >>= (@?= Right ())

openThreshold :: Fixture -> Int -> IO ()
openThreshold fx threshold =
  tryOpen fx Ramdb.defaultOptions {optLogFileSizeThreshold = threshold} OpenLatest >>= (@?= Right ())

ok :: (HasCallStack, Show e) => IO (Either e a) -> IO a
ok act = act >>= either (\e -> assertFailure ("unexpected error: " ++ show e)) pure

randomBytes :: Fixture -> Int -> IO ByteString
randomBytes fx n = do
  s0 <- readIORef (fxRng fx)
  let step s =
        let a = s `xor` (s `shiftR` 12)
            b = a `xor` (a * 33554432)
            c = b `xor` (b `shiftR` 27)
         in c
      (bytes, s1) = BS.unfoldrN n (\s -> let s' = step s in Just (fromIntegral (s' * 0x2545F4914F6CDD1D `shiftR` 56), s')) s0
  writeIORef (fxRng fx) (maybe s0 id s1)
  pure bytes

-- | Insert random items, concurrently, and record them in the oracle.
insertN :: Fixture -> Int -> IO ()
insertN fx count = do
  d <- db fx
  items <- replicateM count ((,) <$> randomBytes fx keySize <*> randomBytes fx valueSize)
  let groups = splitInto 4 items
  dones <- forM groups $ \grp -> do
    done <- newEmptyMVar
    _ <- forkIO (try (forM_ grp (\(k, v) -> ok (Ramdb.put d k 0 v))) >>= putMVar done)
    pure done
  forM_ dones $ takeMVar >=> either (\(e :: SomeException) -> throwIO e) pure
  modifyIORef' (fxOracle fx) (\o -> foldr (uncurry Map.insert) o (reverse items))

splitInto :: Int -> [a] -> [[a]]
splitInto n xs = go xs
  where
    per = max 1 ((length xs + n - 1) `div` n)
    go [] = []
    go ys = let (a, b) = splitAt per ys in a : go b

-- | Remove every n-th item of the oracle.
removeEveryN :: Fixture -> Int -> IO ()
removeEveryN fx n = do
  d <- db fx
  o <- readIORef (fxOracle fx)
  let victims = [k | (i, k) <- zip [0 :: Int ..] (Map.keys o), i `mod` n == 0]
  forM_ victims (ok . Ramdb.remove d)
  writeIORef (fxOracle fx) (foldr Map.delete o victims)

contents :: Ramdb.Database -> IO (Map ByteString (Word8, ByteString))
contents d = do
  ref <- newIORef Map.empty
  Ramdb.getEach d $ \k ty v -> modifyIORef' ref (Map.insertWith (\_ _ -> error "duplicate key") k (ty, v))
  readIORef ref

-- | The database holds exactly the oracle's items, each with type 0.
checkIntegrity :: HasCallStack => Fixture -> IO ()
checkIntegrity fx = do
  d <- db fx
  actual <- contents d
  expected <- readIORef (fxOracle fx)
  Map.size actual @?= Map.size expected
  assertBool "db doesn't match oracle" (actual == Map.map (\v -> (0, v)) expected)

-- | Insert one item and sync, until the database is at the given LSN.
syncTo :: HasCallStack => Fixture -> Word64 -> IO ()
syncTo fx end = do
  d <- db fx
  let loop = do
        lsn <- Ramdb.currentLsn d
        when (lsn < end) $ do
          insertN fx 1
          r <- ok (Ramdb.sync d)
          r @?= lsn + 1
          loop
  loop
  checkIntegrity fx

snapshot :: HasCallStack => Fixture -> Word64 -> IO Word64
snapshot fx begin = do
  d <- db fx
  (lsn, snap) <- ok (Ramdb.syncAndSnapshot d begin)
  ok (Ramdb.awaitSnapshot snap)
  pure lsn

path :: Fixture -> FilePath -> FilePath
path fx name = fxDir fx ++ "/" ++ name

fileSize :: Fixture -> FilePath -> IO Integer
fileSize fx name = withBinaryFile (path fx name) ReadMode hFileSize

exists :: Fixture -> FilePath -> IO Bool
exists fx name = doesFileExist (path fx name)

appendTo :: Fixture -> FilePath -> ByteString -> IO ()
appendTo fx name bytes = withBinaryFile (path fx name) AppendMode (`BS.hPut` bytes)

overwriteAt :: Fixture -> FilePath -> Integer -> ByteString -> IO ()
overwriteAt fx name off bytes = withBinaryFile (path fx name) ReadWriteMode $ \h -> do
  hSeek h AbsoluteSeek off
  BS.hPut h bytes

truncateTo :: Fixture -> FilePath -> Integer -> IO ()
truncateTo fx name size = withBinaryFile (path fx name) ReadWriteMode (`hSetFileSize` size)

listing :: Fixture -> IO [FilePath]
listing fx = sort <$> listDirectory (fxDir fx)

-- | Wait for the background cleanup to delete a file.
waitForDeletion :: HasCallStack => Fixture -> FilePath -> IO ()
waitForDeletion fx name = go (2000 :: Int)
  where
    go 0 = assertFailure ("file did not get deleted as expected: " ++ name)
    go n = do
      there <- exists fx name
      when there (threadDelay 10000 >> go (n - 1))

-- | Rewrite the LSN of a file's trailing commit record and recompute its
-- checksum, so that only the LSN is wrong.
tamperCommitLsn :: Fixture -> FilePath -> Word64 -> IO ()
tamperCommitLsn fx name lsn = do
  bytes <- BS.readFile (path fx name)
  let off = BS.length bytes - commitRecordSize
      body = BS.take off bytes
  BS.writeFile (path fx name) (body <> encodeCommit (crc32c body) lsn)

--------------------------------------------------------------------------------
-- Tests

main :: IO ()
main = do
  setMaxLogLevel Critical
  defaultMain $
    testGroup
      "ramdb"
      [ crcTests
      , formatTests
      , basicTests
      , recoveryTests
      , truncateTests
      , snapshotTests
      , propertyTests
      , crossCheckTests
      ]

crcTests :: TestTree
crcTests =
  testGroup
    "crc32c"
    [ testCase "standard vectors" $ do
        crc32c "" @?= 0
        crc32c "123456789" @?= 0xE3069283
        -- RFC 3720, appendix B.4.
        crc32c (BS.replicate 32 0) @?= 0x8A9136AA
        crc32c (BS.replicate 32 0xff) @?= 0x62A8AB43
        crc32c (BS.pack [0 .. 31]) @?= 0x46DD794E
        crc32c (BS.pack [31, 30 .. 0]) @?= 0x113FDB5C
    , testProperty "extending equals checksumming the concatenation" $ \a b ->
        let x = BS.pack a
            y = BS.pack b
         in crc32cExtend (crc32c x) y === crc32c (x <> y)
    , testProperty "accelerated and portable implementations agree" $ \seed ws ->
        let x = BS.pack ws
         in crc32cExtend seed x === crc32cExtendPortable seed x
    ]

formatTests :: TestTree
formatTests =
  testGroup
    "format"
    [ testCase "an item record" $ do
        let rec = encodeItem 7 0x0102030405060708 "abcde" "xy"
        rec
          @?= BS.concat
            [ BS.pack [0, 7, 5, 0, 2, 0, 0, 0]
            , BS.pack [8, 7, 6, 5, 4, 3, 2, 1]
            , BS.replicate 8 0
            , "abcdexy"
            , BS.pack [0]
            ]
        parseHeader (BS.take itemHeaderSize rec)
          @?= Just (Header StNormal 7 5 2 0x0102030405060708)
    , testCase "a tombstone record" $ do
        let rec = encodeTombstone 3 "key"
        BS.length rec @?= itemHeaderSize + 8
        parseHeader (BS.take itemHeaderSize rec) @?= Just (Header StTombstone 0 3 0 3)
        BS.drop itemHeaderSize rec @?= "key" <> BS.replicate 5 0
    , testCase "a commit record" $ do
        let body = encodeItem 0 9 "k" "v"
            rec = encodeCommit (crc32c body) 9
            hdr = BS.take itemHeaderSize rec
        BS.length rec @?= 28
        hdr @?= BS.pack [3, 0, 4, 0, 0, 0, 0, 0] <> putLE64 9 <> BS.replicate 8 0
        getLE32 rec itemHeaderSize @?= crc32c (body <> hdr)
        fmap payloadBytes (parseHeader hdr) @?= Just 4
    , testCase "the snapshot builder writes the same bytes as the log encoder" $ do
        let viaBuilder ty lsn k v = BL.toStrict (B.toLazyByteString (itemBuilder ty lsn (SBS.toShort k) (SBS.toShort v)))
        forM_ [("k", ""), ("abcde", "x"), ("12345678", "12345678"), ("a", BS.replicate 300 9)] $ \(k, v) ->
          viaBuilder 5 77 k v @?= encodeItem 5 77 k v
    , testCase "invalid headers are rejected" $ do
        let hdr storage keyLen valueLen next =
              BS.pack [storage, 0] <> BS.take 2 (putLE32 keyLen) <> putLE32 valueLen <> putLE64 1 <> putLE64 next
        assertBool "valid" (parseHeader (hdr 0 1 0 0) /= Nothing)
        parseHeader (hdr 4 1 0 0) @?= Nothing
        parseHeader (hdr 0 0 10 0) @?= Nothing
        parseHeader (hdr 0 1 0 1) @?= Nothing
        parseHeader (hdr 0 16 (fromIntegral (bigItemThreshold - itemHeaderSize - 16 + 1)) 0) @?= Nothing
        assertBool "largest item" (parseHeader (hdr 0 16 (fromIntegral (bigItemThreshold - itemHeaderSize - 16)) 0) /= Nothing)
        parseHeader (BS.replicate 23 0) @?= Nothing
    , testCase "only canonical file names are recognised" $ do
        parseFileName "0.log" @?= Just (False, 0, maxBound)
        parseFileName "18446744073709551615.log" @?= Just (False, maxBound, maxBound)
        parseFileName "18446744073709551616.log" @?= Nothing
        parseFileName "00.log" @?= Nothing
        parseFileName "7.log.bak" @?= Nothing
        parseFileName "+7.log" @?= Nothing
        parseFileName ".log" @?= Nothing
        parseFileName "3-10.snap" @?= Just (True, 3, 10)
        parseFileName "0-0.snap" @?= Just (True, 0, 0)
        parseFileName "00-01.snap" @?= Nothing
        parseFileName "3-10-11.snap" @?= Nothing
        parseFileName "3.snap" @?= Nothing
        parseFileName "__3-10.snap.tmp" @?= Nothing
        parseFileName "3-10.snapx" @?= Nothing
    , testCase "recovery order: snapshots first, then by start, longest first" $ do
        let f name = case parseFileName name of
              Just (s, b, e) -> FileMeta name b e s 0
              Nothing -> error name
            names = ["2.log", "0-5.snap", "0.log", "5-9.snap", "0-9.snap", "10.log"]
        map fmPath (foldr insertSorted [] (map f names))
          @?= ["0-9.snap", "0-5.snap", "5-9.snap", "0.log", "2.log", "10.log"]
    , testProperty "item limits match the header's ranges" $ \(NonNegative k) (NonNegative v) ->
        Ramdb.itemFits k v === (k <= 0xffff && itemHeaderSize + k + v <= bigItemThreshold)
    ]
  where
    insertSorted x [] = [x]
    insertSorted x (y : ys)
      | compareFiles x y == GT = y : insertSorted x ys
      | otherwise = x : y : ys

basicTests :: TestTree
basicTests =
  testGroup
    "basic operations"
    [ testCase "concurrent insertions" $ withFixture $ \fx -> do
        insertN fx insertions
        checkIntegrity fx
        d <- db fx
        Ramdb.itemCount d >>= (@?= insertions)
    , testCase "insertions and removals" $ withFixture $ \fx -> do
        insertN fx insertions
        checkIntegrity fx
        removeEveryN fx 2
        checkIntegrity fx
    , testCase "churn keeps the oracle and the heap accounting right" $ withFixture $ \fx -> do
        insertN fx insertions
        replicateM_ 4 $ do
          removeEveryN fx 2
          insertN fx (insertions `div` 2)
          checkIntegrity fx
        d <- db fx
        o <- readIORef (fxOracle fx)
        used <- Ramdb.heapBytesUsed d
        used @?= sum [alignUp8 (itemHeaderSize + BS.length k + BS.length v) | (k, v) <- Map.toList o]
    , testCase "lookups" $ withFixture $ \fx -> do
        d <- db fx
        ok (Ramdb.put d "key" 3 "value")
        Ramdb.get d "key" >>= (@?= Right (DBItem 3 "value"))
        Ramdb.get d "missing" >>= (@?= Left NotFound)
        Ramdb.getIfType d "key" 3 >>= (@?= Right "value")
        Ramdb.getIfType d "key" 4 >>= (@?= Left TypeMismatch)
        Ramdb.getIfType d "missing" 3 >>= (@?= Left NotFound)
        Ramdb.getIfTypeSized d "key" 3 5 >>= (@?= Right "value")
        Ramdb.getIfTypeSized d "key" 3 4 >>= (@?= Left TypeMismatch)
        Ramdb.getIfTypeSized d "key" 4 5 >>= (@?= Left TypeMismatch)
        Ramdb.getIfTypeSized d "missing" 3 5 >>= (@?= Left NotFound)
        Ramdb.getSize d "key" >>= (@?= Right 5)
        Ramdb.getSize d "missing" >>= (@?= Left NotFound)
        Ramdb.getType d "key" >>= (@?= Right 3)
        Ramdb.getType d "missing" >>= (@?= Left NotFound)
    , testCase "put replaces the value and the type" $ withFixture $ \fx -> do
        d <- db fx
        ok (Ramdb.put d "key" 1 "first")
        ok (Ramdb.put d "key" 2 "other")
        Ramdb.get d "key" >>= (@?= Right (DBItem 2 "other"))
        ok (Ramdb.put d "key" 3 "a longer value")
        Ramdb.get d "key" >>= (@?= Right (DBItem 3 "a longer value"))
        ok (Ramdb.put d "key" 3 "")
        Ramdb.get d "key" >>= (@?= Right (DBItem 3 ""))
        Ramdb.itemCount d >>= (@?= 1)
    , testCase "removing a missing key is not an error" $ withFixture $ \fx -> do
        d <- db fx
        Ramdb.remove d "missing" >>= (@?= Right ())
        ok (Ramdb.put d "key" 0 "value")
        Ramdb.remove d "key" >>= (@?= Right ())
        Ramdb.remove d "key" >>= (@?= Right ())
        Ramdb.get d "key" >>= (@?= Left NotFound)
    , testCase "items beyond the size limit are too big" $ withFixture $ \fx -> do
        d <- db fx
        let key = BS.replicate keySize 1
            largest = bigItemThreshold - itemHeaderSize - keySize
        Ramdb.put d key 0 (BS.replicate largest 2) >>= (@?= Right ())
        Ramdb.put d key 0 (BS.replicate (largest + 1) 2) >>= (@?= Left TooBig)
        Ramdb.put d (BS.replicate 70000 1) 0 "" >>= (@?= Left TooBig)
        Ramdb.getSize d key >>= (@?= Right largest)
        -- The largest item survives a restart.
        _ <- ok (Ramdb.sync d)
        openDb fx
        d' <- db fx
        Ramdb.get d' key >>= (@?= Right (DBItem 0 (BS.replicate largest 2)))
    , testCase "an empty key is refused" $ withFixture $ \fx -> do
        d <- db fx
        Ramdb.put d "" 0 "value" >>= (@?= Left Internal)
        Ramdb.remove d "" >>= (@?= Left Internal)
        _ <- ok (Ramdb.sync d)
        openDb fx
    , testCase "insert until out of memory" $ withFixture $ \fx -> do
        closeDb fx
        let budget = 4 * 1024 * 1024
        d <- ok (Ramdb.open (fxDir fx) budget)
        writeIORef (fxDb fx) (Just d)
        let value = BS.replicate (bigItemThreshold - itemHeaderSize - keySize) 7
            fill n = do
              key <- randomBytes fx keySize
              r <- Ramdb.put d key 0 value
              case r of
                Right () -> fill (n + 1 :: Int)
                Left e -> pure (n, e)
        (stored, err) <- fill 0
        err @?= NoMemory
        stored @?= budget `div` bigItemThreshold
        -- Removing an item makes room for another.
        o <- contents d
        ok (Ramdb.remove d (fst (Map.findMin o)))
        key <- randomBytes fx keySize
        Ramdb.put d key 0 value >>= (@?= Right ())
        -- A replacement is charged only for its growth.
        Ramdb.put d key 0 "small" >>= (@?= Right ())
    , testCase "getEachParallel visits every item once" $ withFixture $ \fx -> do
        insertN fx insertions
        d <- db fx
        seen <- newIORef Map.empty
        Ramdb.getEachParallel d $ \k _ v ->
          atomicModifyIORef' seen (\m -> (Map.insertWith (++) k [v] m, ()))
        got <- readIORef seen
        expected <- readIORef (fxOracle fx)
        got @?= Map.map (: []) expected
    , testCase "a closed database refuses writes" $ withFixture $ \fx -> do
        d <- db fx
        ok (Ramdb.put d "key" 0 "value")
        Ramdb.close d
        Ramdb.close d
        Ramdb.put d "key2" 0 "value" >>= (@?= Left Internal)
        Ramdb.remove d "key" >>= (@?= Left Internal)
        Ramdb.sync d >>= (@?= Left Internal)
        Ramdb.get d "key" >>= (@?= Right (DBItem 0 "value"))
    , testCase "large batches reach the log before the sync" $ withFixture $ \fx -> do
        let opts = Ramdb.defaultOptions {optStripeBufferBytes = 100000, optBufferBytes = 1000000}
            value = BS.replicate 60000 5
        tryOpen fx opts OpenLatest >>= (@?= Right ())
        d <- db fx
        -- One stripe fills on its own...
        forM_ [1 .. 20 :: Int] $ \i -> ok (Ramdb.put d "one key" (fromIntegral i) value)
        early <- Ramdb.diskBytesWritten d
        assertBool "a full stripe was written early" (early > 0)
        -- ...and many stripes fill together.
        keys <- replicateM 200 (randomBytes fx 32)
        forM_ keys $ \k -> ok (Ramdb.put d k 0 value)
        beforeSync <- Ramdb.diskBytesWritten d
        assertBool "the buffers were written early" (beforeSync > early + 100 * BS.length value)
        size <- fileSize fx "0.log"
        size @?= fromIntegral beforeSync
        -- Nothing is committed until the sync.
        Ramdb.check (fxDir fx) heap >>= (@?= Right 0)
        _ <- ok (Ramdb.sync d)
        Ramdb.check (fxDir fx) heap >>= (@?= Right 1)
        tryOpen fx opts OpenLatest >>= (@?= Right ())
        d' <- db fx
        Ramdb.get d' "one key" >>= (@?= Right (DBItem 20 value))
        Ramdb.itemCount d' >>= (@?= 201)
    , testCase "racing writers leave the log in the order memory saw" $ withFixture $ \fx -> do
        -- Writers fight over a few keys while buffers spill constantly; what
        -- a restart recovers must be what memory held.
        let opts =
              Options
                { optLogFileSizeThreshold = 50000
                , optStripes = 2
                , optStripeBufferBytes = 300
                , optBufferBytes = 500
                }
        tryOpen fx opts OpenLatest >>= (@?= Right ())
        forM_ [1 .. 5 :: Word64] $ \round' -> do
          d <- db fx
          dones <- forM [0 .. 3 :: Word8] $ \t -> do
            done <- newEmptyMVar
            _ <- forkIO $ flip finally (putMVar done ()) $
              forM_ [0 .. 2000 :: Int] $ \i -> do
                let key = BC.pack ("key-" ++ show ((i * 7 + fromIntegral t) `mod` 13))
                if (i + fromIntegral t) `mod` 5 == 0
                  then ok (Ramdb.remove d key)
                  else ok (Ramdb.put d key t (BC.pack (show (t, i, round'))))
            pure done
          mapM_ takeMVar dones
          ok (Ramdb.sync d) >>= (@?= round')
          inMemory <- contents d
          tryOpen fx opts OpenLatest >>= (@?= Right ())
          d' <- db fx
          contents d' >>= (@?= inMemory)
    , testCase "the log holds exactly the records and their commit" $ withFixture $ \fx -> do
        d <- db fx
        ok (Ramdb.put d "abcde" 7 "xyz")
        ok (Ramdb.remove d "gone")
        ok (Ramdb.sync d) >>= (@?= 1)
        bytes <- BS.readFile (path fx "0.log")
        let item = encodeItem 7 0 "abcde" "xyz"
            tomb = encodeTombstone 0 "gone"
            candidates = [a <> b <> encodeCommit (crc32c (a <> b)) 0 | (a, b) <- [(item, tomb), (tomb, item)]]
        assertBool "log bytes" (bytes `elem` candidates)
        Ramdb.diskBytesWritten d >>= (@?= BS.length item + BS.length tomb)
        -- An empty commit is a commit record alone.
        ok (Ramdb.sync d) >>= (@?= 2)
        bytes' <- BS.readFile (path fx "0.log")
        BS.drop (BS.length bytes) bytes' @?= encodeCommit 0 1
    ]

recoveryTests :: TestTree
recoveryTests =
  testGroup
    "recovery"
    [ testCase "sync and load" $ withFixture $ \fx -> do
        insertN fx insertions
        removeEveryN fx 3
        d <- db fx
        ok (Ramdb.sync d) >>= (@?= 1)
        openDb fx
        checkIntegrity fx
        d' <- db fx
        Ramdb.currentLsn d' >>= (@?= 1)
        closeDb fx
        -- Damage the start of the log; the database must refuse to load.
        garbage <- randomBytes fx keySize
        overwriteAt fx "0.log" 0 garbage
        tryOpen fx Ramdb.defaultOptions OpenLatest >>= (@?= Left Corruption)
        Ramdb.check (fxDir fx) heap >>= (@?= Left Corruption)
    , testCase "unsynced changes are not recovered" $ withFixture $ \fx -> do
        syncTo fx 1
        kept <- readIORef (fxOracle fx)
        insertN fx 100
        removeEveryN fx 2
        writeIORef (fxOracle fx) kept
        openDb fx
        checkIntegrity fx
    , testCase "a new directory checks as LSN 0" $ withFixture $ \fx -> do
        let fresh = path fx "sub"
        Ramdb.check fresh heap >>= (@?= Right 0)
        doesDirectoryExist fresh >>= (@?= True)
        listDirectory fresh >>= (@?= [])
    , testCase "reads during sync" $ withFixture $ \fx -> do
        forM_ [1 .. 4 :: Word64] $ \round' -> do
          insertN fx (insertions `div` 4)
          d <- db fx
          o <- readIORef (fxOracle fx)
          stop <- newIORef False
          errors <- newIORef (0 :: Int)
          dones <- forM [0 .. 3 :: Int] $ \r -> do
            done <- newEmptyMVar
            _ <- forkIO $ flip finally (putMVar done ()) $ do
              let loop = do
                    if r == 0
                      then do
                        seen <- contents d
                        when (Map.map snd seen /= o) (atomicModifyIORef' errors (\n -> (n + 1, ())))
                      else forM_ (Map.toList o) $ \(k, v) -> do
                        got <- Ramdb.get d k
                        when (fmap itemValue got /= Right v) (atomicModifyIORef' errors (\n -> (n + 1, ())))
                    stopped <- readIORef stop
                    unless stopped loop
              loop
            pure done
          lsn <- ok (Ramdb.sync d)
          writeIORef stop True
          mapM_ takeMVar dones
          lsn @?= round'
          readIORef errors >>= (@?= 0)
        openDb fx
        checkIntegrity fx
    , testCase "recovery truncates a zero-filled tail" $ withFixture $ \fx -> do
        insertN fx insertions
        d <- db fx
        _ <- ok (Ramdb.sync d)
        closeDb fx
        committed <- fileSize fx "0.log"
        appendTo fx "0.log" (BS.replicate (2 * itemHeaderSize) 0)
        openDb fx
        checkIntegrity fx
        fileSize fx "0.log" >>= (@?= committed)
    , testCase "recovery rejects interior zeros" $ withFixture $ \fx -> do
        syncTo fx 1
        firstCommitEnd <- fileSize fx "0.log"
        syncTo fx 2
        closeDb fx
        overwriteAt fx "0.log" firstCommitEnd (BS.replicate itemHeaderSize 0)
        tryOpen fx Ramdb.defaultOptions OpenLatest >>= (@?= Left Corruption)
    , testCase "recovery rejects a garbage tail" $ withFixture $ \fx -> do
        insertN fx insertions
        d <- db fx
        _ <- ok (Ramdb.sync d)
        closeDb fx
        appendTo fx "0.log" (BS.replicate itemHeaderSize 0xff)
        tryOpen fx Ramdb.defaultOptions OpenLatest >>= (@?= Left Corruption)
    , testCase "check leaves an uncommitted tail in place" $ withFixture $ \fx -> do
        insertN fx insertions
        d <- db fx
        lsn <- ok (Ramdb.sync d)
        closeDb fx
        committed <- fileSize fx "0.log"
        appendTo fx "0.log" (BS.replicate (2 * itemHeaderSize) 0)
        Ramdb.check (fxDir fx) heap >>= (@?= Right lsn)
        fileSize fx "0.log" >>= (@?= committed + fromIntegral (2 * itemHeaderSize))
        openDb fx
        checkIntegrity fx
        fileSize fx "0.log" >>= (@?= committed)
    , testCase "recovery rejects a skipped log commit marker" $ withFixture $ \fx -> do
        d <- db fx
        ok (Ramdb.put d "rollback-key" 0 "snapshot-value")
        snapshot fx 0 >>= (@?= 1)
        ok (Ramdb.put d "rollback-key" 0 "later-wal-value")
        ok (Ramdb.sync d) >>= (@?= 2)
        closeDb fx
        -- Rewrite only the final commit marker's LSN to one the snapshot
        -- covers, leaving its stored checksum alone.
        size <- fileSize fx "0.log"
        overwriteAt fx "0.log" (size - fromIntegral commitRecordSize) (encodeCommitHeader 0)
        Ramdb.check (fxDir fx) heap >>= (@?= Left Corruption)
    , testCase "restore to an LSN inside a snapshot's range" $ withFixture $ \fx -> do
        d <- db fx
        ok (Ramdb.put d "key-a" 0 "value-a")
        ok (Ramdb.sync d) >>= (@?= 1)
        ok (Ramdb.put d "key-b" 0 "value-b")
        snapshot fx 0 >>= (@?= 2)
        exists fx "0-2.snap" >>= (@?= True)
        tryOpen fx Ramdb.defaultOptions (OpenAtLsn 1) >>= (@?= Right ())
        d' <- db fx
        Ramdb.get d' "key-a" >>= (@?= Right (DBItem 0 "value-a"))
        Ramdb.get d' "key-b" >>= (@?= Left NotFound)
    , testCase "restoring past the last commit fails" $ withFixture $ \fx -> do
        syncTo fx 2
        tryOpen fx Ramdb.defaultOptions (OpenAtLsn 3) >>= (@?= Left NotFound)
        tryOpen fx Ramdb.defaultOptions (OpenAtLsn 2) >>= (@?= Right ())
        checkIntegrity fx
    , testCase "recovery skips uncommitted LSNs" $ withFixture $ \fx -> do
        syncTo fx 3
        kept <- readIORef (fxOracle fx)
        syncTo fx 4
        exists fx "0.log" >>= (@?= True)
        forM_ ["1.log", "2.log", "3.log"] $ \f -> exists fx f >>= (@?= False)
        closeDb fx
        -- Cut the commit record for LSN 3, and part of its item, off the log.
        size <- fileSize fx "0.log"
        truncateTo fx "0.log" (size - fromIntegral (2 * itemHeaderSize))
        openDb fx
        writeIORef (fxOracle fx) kept
        checkIntegrity fx
        -- LSN 3 is committed again, to a new file named for it.
        syncTo fx 4
        exists fx "3.log" >>= (@?= True)
        forM_ ["1.log", "2.log"] $ \f -> exists fx f >>= (@?= False)
        openDb fx
        checkIntegrity fx
    , testCase "an uncommitted tail on an earlier log is corruption" $ withFixture $ \fx -> do
        openThreshold fx 1
        syncTo fx 3
        closeDb fx
        listing fx >>= (@?= ["0.log", "1.log", "2.log", "3.log"])
        size <- fileSize fx "1.log"
        truncateTo fx "1.log" (size - 4)
        tryOpen fx Ramdb.defaultOptions OpenLatest >>= (@?= Left Corruption)
    , testCase "a skipped record's padding is skipped with it" $ withFixture $ \fx -> do
        openThreshold fx 31
        d <- db fx
        ok (Ramdb.put d "abcde" 0 "")
        snapshot fx 0 >>= (@?= 1)
        forM_ ["0-1.snap", "0.log"] $ \f -> exists fx f >>= (@?= True)
        ok (Ramdb.put d "next-key" 0 "still reachable")
        ok (Ramdb.sync d) >>= (@?= 2)
        exists fx "1.log" >>= (@?= True)
        openThreshold fx 31
        d' <- db fx
        Ramdb.get d' "abcde" >>= (@?= Right (DBItem 0 ""))
        Ramdb.get d' "next-key" >>= (@?= Right (DBItem 0 "still reachable"))
    , testCase "a database larger than the heap does not load" $ withFixture $ \fx -> do
        insertN fx (2 * insertions)
        d <- db fx
        _ <- ok (Ramdb.sync d)
        closeDb fx
        Ramdb.open (fxDir fx) 1 >>= \case
          Left e -> e @?= Corruption
          Right _ -> assertFailure "opened a database that exceeds its heap"
    , testCase "log files roll over at the threshold" $ withFixture $ \fx -> do
        openThreshold fx 1
        syncTo fx 3
        listing fx >>= (@?= ["0.log", "1.log", "2.log", "3.log"])
        fileSize fx "3.log" >>= (@?= 0)
        openThreshold fx 1
        checkIntegrity fx
        d <- db fx
        Ramdb.currentLsn d >>= (@?= 3)
    ]

truncateTests :: TestTree
truncateTests =
  testGroup
    "open and truncate"
    [ testCase "truncate, then commit, in one log file" $ withFixture $ \fx ->
        truncateThenCommit fx Ramdb.defaultOptions
    , testCase "truncate, then commit, across log files" $ withFixture $ \fx ->
        truncateThenCommit fx Ramdb.defaultOptions {optLogFileSizeThreshold = 1}
    , testCase "truncate at a snapshot's end" $ withFixture $ \fx -> do
        history <- commitSnapshotHistory fx
        tryOpen fx Ramdb.defaultOptions (OpenTruncateAt 2) >>= (@?= Right ())
        writeIORef (fxOracle fx) (history !! 2)
        checkIntegrity fx
        exists fx "0-2.snap" >>= (@?= True)
        exists fx "2-3.snap" >>= (@?= False)
        openDb fx
        checkIntegrity fx
    , testCase "truncate below the snapshots" $ withFixture $ \fx -> do
        history <- commitSnapshotHistory fx
        tryOpen fx Ramdb.defaultOptions (OpenTruncateAt 1) >>= (@?= Right ())
        writeIORef (fxOracle fx) (history !! 1)
        checkIntegrity fx
        exists fx "0-2.snap" >>= (@?= False)
        exists fx "2-3.snap" >>= (@?= False)
        openDb fx
        checkIntegrity fx
    , testCase "truncate fails, deleting nothing, without a log for the target" $ withFixture $ \fx -> do
        history <- commitSnapshotHistory fx
        closeDb fx
        -- As cleanup may once the snapshots cover it.
        removeFile (path fx "0.log")
        before <- listing fx
        tryOpen fx Ramdb.defaultOptions (OpenTruncateAt 1) >>= (@?= Left NotFound)
        listing fx >>= (@?= before)
        openDb fx
        writeIORef (fxOracle fx) (history !! 3)
        checkIntegrity fx
    ]
  where
    -- Commit LSNs 0-3, truncate to LSN 2, and commit new LSNs 2-3.  A later
    -- open must recover the new ones.
    truncateThenCommit fx opts = do
      tryOpen fx opts OpenLatest >>= (@?= Right ())
      syncTo fx 2
      kept <- readIORef (fxOracle fx)
      syncTo fx 4
      tryOpen fx opts (OpenTruncateAt 2) >>= (@?= Right ())
      writeIORef (fxOracle fx) kept
      checkIntegrity fx
      -- Checked before the new commits recreate them.
      forM_ ["3.log", "4.log"] $ \f -> exists fx f >>= (@?= False)
      d <- db fx
      Ramdb.currentLsn d >>= (@?= 2)
      syncTo fx 4
      tryOpen fx opts OpenLatest >>= (@?= Right ())
      checkIntegrity fx

    -- Commit LSNs 0-4 to 0.log, with 0-2.snap and 2-3.snap along the way.
    -- Element n of the result is the oracle after the first n commits.
    commitSnapshotHistory fx = do
      o0 <- readIORef (fxOracle fx)
      syncTo fx 1
      o1 <- readIORef (fxOracle fx)
      insertN fx 1
      snapshot fx 0 >>= (@?= 2)
      o2 <- readIORef (fxOracle fx)
      insertN fx 1
      snapshot fx 2 >>= (@?= 3)
      o3 <- readIORef (fxOracle fx)
      forM_ ["0-2.snap", "2-3.snap"] $ \f -> exists fx f >>= (@?= True)
      syncTo fx 4
      o4 <- readIORef (fxOracle fx)
      syncTo fx 5
      o5 <- readIORef (fxOracle fx)
      pure [o0, o1, o2, o3, o4, o5]

snapshotTests :: TestTree
snapshotTests =
  testGroup
    "snapshots"
    [ testCase "a snapshot alone recovers the database" $ withFixture $ \fx -> do
        insertN fx insertions
        removeEveryN fx 3
        snapshot fx 0 >>= (@?= 1)
        checkIntegrity fx
        size <- fileSize fx "0-1.snap"
        assertBool "snapshot has content" (size > 10000)
        exists fx "__0-1.snap.tmp" >>= (@?= False)
        d <- db fx
        Ramdb.snapshotBytesWritten d >>= (@?= fromIntegral size - commitRecordSize)
        closeDb fx
        -- Replace the log with the snapshot: it is a valid log of one commit.
        renameFile (path fx "0-1.snap") (path fx "0.log")
        openDb fx
        checkIntegrity fx
    , testCase "non-canonical snapshot names are ignored" $ withFixture $ \fx -> do
        insertN fx insertions
        snapshot fx 0 >>= (@?= 1)
        closeDb fx
        renameFile (path fx "0-1.snap") (path fx "00-01.snap")
        removeFile (path fx "0.log")
        openDb fx
        d <- db fx
        Ramdb.itemCount d >>= (@?= 0)
    , testCase "repeated full snapshots" $ withFixture $ \fx -> do
        insertN fx insertions
        removeEveryN fx 3
        snapshot fx 0 >>= (@?= 1)
        checkIntegrity fx
        removeEveryN fx 1
        insertN fx insertions
        snapshot fx 0 >>= (@?= 2)
        checkIntegrity fx
        closeDb fx
        removeFile (path fx "0.log")
        tryOpen fx Ramdb.defaultOptions (OpenAtLsn 2) >>= (@?= Right ())
        checkIntegrity fx
        openDb fx
        checkIntegrity fx
    , testCase "an incremental snapshot extends a full one" $ withFixture $ \fx -> do
        insertN fx insertions
        removeEveryN fx 3
        snapshot fx 0 >>= (@?= 1)
        insertN fx (insertions `div` 2)
        snapshot fx 1 >>= (@?= 2)
        checkIntegrity fx
        exists fx "1-2.snap" >>= (@?= True)
        closeDb fx
        removeFile (path fx "0.log")
        openDb fx
        checkIntegrity fx
    , testCase "closing awaits an in-flight snapshot" $ withFixture $ \fx -> do
        insertN fx insertions
        d <- db fx
        _ <- ok (Ramdb.syncAndSnapshot d 0)
        closeDb fx
        exists fx "0-1.snap" >>= (@?= True)
        openDb fx
        checkIntegrity fx
    , testCase "overlapping snapshots are rejected" $ withFixture $ \fx -> do
        insertN fx insertions
        d <- db fx
        (_, first) <- ok (Ramdb.syncAndSnapshot d 0)
        second <- Ramdb.syncAndSnapshot d 0
        case second of
          Left e -> e @?= Busy
          Right (_, snap) -> do
            -- Only admissible if the first had already finished.
            Ramdb.pollSnapshot first >>= (@?= Just (Right ()))
            ok (Ramdb.awaitSnapshot snap)
        ok (Ramdb.awaitSnapshot first)
        (_, third) <- ok (Ramdb.syncAndSnapshot d 0)
        ok (Ramdb.awaitSnapshot third)
        checkIntegrity fx
    , testCase "racing snapshot requests admit one at a time" $ withFixture $ \fx -> do
        insertN fx insertions
        d <- db fx
        results <- forM [1 .. 8 :: Int] $ \_ -> do
          done <- newEmptyMVar
          _ <- forkIO (Ramdb.syncAndSnapshot d 0 >>= putMVar done)
          pure done
        outcomes <- mapM takeMVar results
        let admitted = [snap | Right (_, snap) <- outcomes]
        [e | Left e <- outcomes] @?= replicate (8 - length admitted) Busy
        assertBool "at least one admitted" (not (null admitted))
        forM_ admitted (ok . Ramdb.awaitSnapshot)
        checkIntegrity fx
    , testCase "snapshot recommendation tracks coverage" $ withFixture $ \fx -> do
        let threshold = 64 * 1024
        openThreshold fx threshold
        d <- db fx
        Ramdb.snapshotRecommended d >>= (@?= False)
        insertN fx insertions
        _ <- ok (Ramdb.sync d)
        Ramdb.snapshotRecommended d >>= (@?= True)
        (_, snap) <- ok (Ramdb.syncAndSnapshot d 0)
        ok (Ramdb.awaitSnapshot snap)
        Ramdb.snapshotRecommended d >>= (@?= False)
        -- The threshold is now the snapshot's size: overwrite the live set
        -- twice for a clear margin.
        o <- readIORef (fxOracle fx)
        replicateM_ 2 (forM_ (Map.toList o) (\(k, v) -> ok (Ramdb.put d k 0 v)))
        _ <- ok (Ramdb.sync d)
        Ramdb.snapshotRecommended d >>= (@?= True)
    , testCase "snapshot recommendation counts the recovered log" $ withFixture $ \fx -> do
        let threshold = 64 * 1024
        openThreshold fx threshold
        insertN fx insertions
        d <- db fx
        _ <- ok (Ramdb.sync d)
        openThreshold fx threshold
        d' <- db fx
        Ramdb.snapshotRecommended d' >>= (@?= True)
        _ <- snapshot fx 0
        Ramdb.snapshotRecommended d' >>= (@?= False)
        checkIntegrity fx
    , testCase "puts during a snapshot do not leak into it" $ withFixture $ \fx -> do
        rng <- readIORef (fxRng fx)
        insertN fx insertions
        backup <- readIORef (fxOracle fx)
        d <- db fx
        (_, snap) <- ok (Ramdb.syncAndSnapshot d 0)
        -- Overwrite the snapshot's items while it is being written, first
        -- with other values and then by replaying the same insertions.
        forM_ (Map.keys backup) $ \k -> ok (Ramdb.put d k 0 "overwritten")
        writeIORef (fxRng fx) rng
        insertN fx insertions
        ok (Ramdb.awaitSnapshot snap)
        closeDb fx
        removeFile (path fx "0.log")
        openDb fx
        writeIORef (fxOracle fx) backup
        checkIntegrity fx
    , testCase "removes during a snapshot do not leak into it" $ withFixture $ \fx -> do
        insertN fx insertions
        backup <- readIORef (fxOracle fx)
        d <- db fx
        (_, snap) <- ok (Ramdb.syncAndSnapshot d 0)
        removeEveryN fx 1
        ok (Ramdb.awaitSnapshot snap)
        checkIntegrity fx
        closeDb fx
        removeFile (path fx "0.log")
        openDb fx
        writeIORef (fxOracle fx) backup
        checkIntegrity fx
    , testCase "recover from a snapshot and the log after it" $ withFixture $ \fx -> do
        syncTo fx 2
        insertN fx 1
        snapshot fx 0 >>= (@?= 3)
        checkIntegrity fx
        syncTo fx 4
        openDb fx
        checkIntegrity fx
        d <- db fx
        Ramdb.currentLsn d >>= (@?= 4)
    , testCase "recover from incremental snapshots" $ withFixture $ \fx -> do
        syncTo fx 2
        snapshot fx 0 >>= (@?= 3)
        snapshot fx 3 >>= (@?= 4)
        syncTo fx 5
        openDb fx
        checkIntegrity fx
    , testCase "an incremental snapshot may not leave a gap" $ withFixture $ \fx -> do
        d <- db fx
        _ <- snapshot fx 0
        lastLsn <- ok (Ramdb.sync d)
        openDb fx
        d' <- db fx
        ok (Ramdb.put d' (BS.replicate keySize 65) 0 (BS.replicate valueSize 66))
        modifyIORef' (fxOracle fx) (Map.insert (BS.replicate keySize 65) (BS.replicate valueSize 66))
        -- lastLsn is past the coverage of the only snapshot (0-1).
        Ramdb.syncAndSnapshot d' lastLsn >>= \case
          Left e -> e @?= TooBig
          Right _ -> assertFailure "admitted a snapshot that leaves a gap"
        -- The claim was released: a full snapshot is admitted.
        _ <- snapshot fx 0
        _ <- ok (Ramdb.sync d')
        openDb fx
        checkIntegrity fx
    , testCase "a snapshot start beyond the end is rejected" $ withFixture $ \fx -> do
        d <- db fx
        Ramdb.syncAndSnapshot d 5 >>= \case
          Left e -> e @?= TooBig
          Right _ -> assertFailure "admitted a snapshot that starts past its end"
    , testCase "disk cleanup removes the logs a snapshot covers" $ withFixture $ \fx -> do
        let threshold = 256 * 1024
        openThreshold fx threshold
        d <- db fx
        -- Each round writes well over a log file's worth and commits it.
        forM_ [1, 2 :: Word64] $ \lsn -> do
          replicateM_ 3 (insertN fx 512 >> removeEveryN fx 1)
          ok (Ramdb.sync d) >>= (@?= lsn)
        forM_ ["0.log", "1.log"] $ \f -> exists fx f >>= (@?= True)
        snapshot fx 0 >>= (@?= 3)
        waitForDeletion fx "0.log"
        waitForDeletion fx "1.log"
        exists fx "2.log" >>= (@?= True)
        openThreshold fx threshold
        checkIntegrity fx
    , testCase "recovery rejects a snapshot commit outside its range" $ withFixture $ \fx -> do
        d <- db fx
        ok (Ramdb.put d "existing-key" 0 "existing-value")
        snapshot fx 0 >>= (@?= 1)
        closeDb fx
        removeFile (path fx "0.log")
        tamperCommitLsn fx "0-1.snap" maxBound
        Ramdb.check (fxDir fx) heap >>= (@?= Left Corruption)
    , testCase "recovery rejects a snapshot that ends at LSN 0" $ withFixture $ \fx -> do
        d <- db fx
        ok (Ramdb.put d "existing-key" 0 "existing-value")
        _ <- snapshot fx 0
        closeDb fx
        removeFile (path fx "0.log")
        renameFile (path fx "0-1.snap") (path fx "0-0.snap")
        tamperCommitLsn fx "0-0.snap" maxBound
        Ramdb.check (fxDir fx) heap >>= (@?= Left Corruption)
    , testCase "a gap between snapshots fails recovery" $ withFixture $ \fx -> do
        syncTo fx 1
        _ <- snapshot fx 0
        syncTo fx 3
        closeDb fx
        removeFile (path fx "0.log")
        renameFile (path fx "0-2.snap") (path fx "5-7.snap")
        Ramdb.check (fxDir fx) heap >>= (@?= Left NotFound)
    ]

--------------------------------------------------------------------------------
-- Properties

-- | A step of a random history.
data Op
  = OpPut !Word8 !Word8 !Int
  | OpRemove !Word8
  | OpSync
  | OpSnapshot
  | OpReopen
  deriving (Show)

instance Arbitrary Op where
  arbitrary =
    frequency
      [ (12, OpPut <$> choose (0, 40) <*> arbitrary <*> choose (0, 200))
      , (4, OpRemove <$> choose (0, 40))
      , (3, pure OpSync)
      , (1, pure OpSnapshot)
      , (1, pure OpReopen)
      ]

opKey :: Word8 -> ByteString
opKey k = BC.pack ("key-" ++ show k)

opValue :: Word8 -> Int -> ByteString
opValue ty len = BS.replicate len ty

type Model = Map ByteString (Word8, ByteString)

applyOp :: Model -> Op -> Model
applyOp m = \case
  OpPut k ty len -> Map.insert (opKey k) (ty, opValue ty len) m
  OpRemove k -> Map.delete (opKey k) m
  _ -> m

propertyTests :: TestTree
propertyTests =
  testGroup
    "properties"
    [ localOption (QuickCheckTests 200) $
        testProperty "a random history matches its model, and reopening keeps what was synced" $
          \ops (Positive threshold) (NonNegative stripeBuffer) (NonNegative buffer) -> ioProperty $ withFixture $ \fx -> do
            -- Small buffers and few stripes, so that records reach the log
            -- by every route: at sync, when a stripe fills, when all do.
            let opts =
                  Options
                    { optLogFileSizeThreshold = threshold * 97
                    , optStripes = 4
                    , optStripeBufferBytes = stripeBuffer * 53
                    , optBufferBytes = buffer * 211
                    }
                -- (live model, model as of the last sync, sync count)
                step (live, synced, lsn) op = do
                  d <- db fx
                  case op of
                    OpPut k ty len -> ok (Ramdb.put d (opKey k) ty (opValue ty len)) >> pure (applyOp live op, synced, lsn)
                    OpRemove k -> ok (Ramdb.remove d (opKey k)) >> pure (applyOp live op, synced, lsn)
                    OpSync -> do
                      r <- ok (Ramdb.sync d)
                      r @?= lsn + 1
                      pure (live, live, lsn + 1)
                    OpSnapshot -> do
                      r <- snapshot fx 0
                      r @?= lsn + 1
                      pure (live, live, lsn + 1)
                    OpReopen -> do
                      tryOpen fx opts OpenLatest >>= (@?= Right ())
                      d' <- db fx
                      Ramdb.currentLsn d' >>= (@?= lsn)
                      contents d' >>= (@?= synced)
                      pure (synced, synced, lsn)
            tryOpen fx opts OpenLatest >>= (@?= Right ())
            (live, synced, lsn) <- foldM step (Map.empty, Map.empty, 0) (ops :: [Op])
            d <- db fx
            contents d >>= (@?= live)
            closeDb fx
            Ramdb.check (fxDir fx) heap >>= (@?= Right lsn)
            tryOpen fx opts OpenLatest >>= (@?= Right ())
            d' <- db fx
            contents d' >>= (@?= synced)
    , localOption (QuickCheckTests 60) $
        testProperty "every restore point returns the state synced there" $
          \batches -> ioProperty $ withFixture $ \fx -> do
            d <- db fx
            let commit (model, history) batch = do
                  forM_ batch $ \case
                    OpPut k ty len -> ok (Ramdb.put d (opKey k) ty (opValue ty len))
                    OpRemove k -> ok (Ramdb.remove d (opKey k))
                    _ -> pure ()
                  _ <- ok (Ramdb.sync d)
                  let model' = foldl applyOp model batch
                  pure (model', history ++ [model'])
            (_, history) <- foldM commit (Map.empty, [Map.empty]) (take 6 (batches :: [[Op]]))
            closeDb fx
            -- Opening at an LSN starts a log file named for it, emptying any
            -- file of that name, so go from the newest restore point back.
            forM_ (reverse (zip [0 ..] history)) $ \(lsn, expected) -> do
              tryOpen fx Ramdb.defaultOptions (OpenAtLsn lsn) >>= (@?= Right ())
              d' <- db fx
              contents d' >>= (@?= expected)
    , localOption (QuickCheckTests 100) $
        testProperty "a log cut at any point recovers to its last whole commit" $
          \(NonNegative cut) -> ioProperty $ withFixture $ \fx -> do
            -- Four commits; remember the log's size and the oracle after each.
            points <- forM [1 .. 4 :: Word64] $ \lsn -> do
              syncTo fx lsn
              (,) <$> fileSize fx "0.log" <*> readIORef (fxOracle fx)
            closeDb fx
            let full = fst (last points)
                size = full - (fromIntegral (cut :: Int) `mod` (full + 1))
                kept = [(lsn, o) | (lsn, (end, o)) <- zip [1 ..] points, end <= size]
                (expectedLsn, expected) = if null kept then (0, Map.empty) else last kept
            truncateTo fx "0.log" size
            Ramdb.check (fxDir fx) heap >>= (@?= Right expectedLsn)
            fileSize fx "0.log" >>= (@?= size)
            openDb fx
            writeIORef (fxOracle fx) expected
            checkIntegrity fx
            d <- db fx
            Ramdb.currentLsn d >>= (@?= expectedLsn)
    ]

--------------------------------------------------------------------------------
-- Cross-implementation checks

-- | Runs @crosscheck/run.sh@ against the C++ engine.  The helper binary is
-- named by @RAMDB_CROSSCHECK_BIN@; without it the check is skipped.
crossCheckTests :: TestTree
crossCheckTests =
  testGroup
    "against the C++ engine"
    [ testCase "crosscheck/run.sh" $ do
        helper <- lookupEnv "RAMDB_CROSSCHECK_BIN"
        tool <- findExecutable "ramdb-tool"
        script <- doesFileExist "crosscheck/run.sh"
        case (helper, tool) of
          (Nothing, _) ->
            hPutStrLn stderr "\n    SKIPPED: set RAMDB_CROSSCHECK_BIN to the helper built by crosscheck/build.sh"
          (_, Nothing) -> assertFailure "ramdb-tool is not on the PATH"
          (Just h, Just t)
            | not script -> assertFailure "crosscheck/run.sh not found; run the tests from the package directory"
            | otherwise -> do
                (code, out, err) <- readProcessWithExitCode "bash" ["crosscheck/run.sh", h, t] ""
                unless (code == ExitSuccess) $
                  assertFailure (unlines (filter ((/= "PASS") . take 4) (lines out)) ++ err)
    ]
