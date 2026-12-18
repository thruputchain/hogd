-- | @HogDbDaoSnapshotTest@ of @hog_db_test.cc@: a commit that also
-- snapshots lets the engine reclaim write-ahead log that a plain commit
-- never can.
module Test.HogDb.DaoSnapshot (tests) where

import Control.Concurrent (threadDelay)
import Control.Exception (bracket)
import Control.Monad
import Data.ByteString qualified as BS
import Data.ByteString.Char8 qualified as BC
import Hogdb.Dao qualified as Dao
import Hogdb.Store
import Ramdb qualified
import System.Directory (doesFileExist)
import System.FilePath ((</>))
import Test.HogDb.Support2
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao (heapBytes, withTempDir)

tests :: TestTree
tests =
  testGroup
    "HogDbDaoSnapshotTest"
    [testCase "CommitAndSnapshotReclaimsWal" commitAndSnapshotReclaimsWal]

commitAndSnapshotReclaimsWal :: Assertion
commitAndSnapshotReclaimsWal = withTempDir $ \dir -> do
  -- Small log files, so that a snapshot is recommended after a few hundred
  -- KiB rather than after several full-size files.
  let options = Ramdb.defaultOptions {Ramdb.optLogFileSizeThreshold = 64 * 1024}
      open =
        Ramdb.openWith options Ramdb.OpenLatest dir heapBytes
          >>= either (\e -> assertFailure ("cannot open the database: " ++ Ramdb.dbCodeMessage e)) pure
  bracket open Ramdb.close $ \db -> do
    dao <- Dao.newDao (newStore db)

    Dao.snapshotRecommended dao >>= (@?= False)

    -- About 1 MiB of writes, past the floor.
    let value = BS.replicate 256 0x76
    forM_ [0 .. 4095 :: Int] $ \i ->
      ok (storePut (Dao.daoStore dao) (BC.pack ("wal-key-" ++ show i)) 0 value)
    _ <- ok (Dao.commit dao)
    Dao.snapshotRecommended dao >>= (@?= True)

    lsn <- ok (Dao.commitAndSnapshot dao)
    lsn @?= 2

    -- The snapshot completes in the background; once it is durable, the
    -- next cleanup deletes the log files it covers.
    let waitUntil predicate = go (500 :: Int)
          where
            go 0 = pure False
            go n = do
              done <- predicate
              if done then pure True else threadDelay 10000 >> go (n - 1)
    waitUntil (not <$> Dao.snapshotRecommended dao) >>= assertBool "a snapshot is still recommended"
    waitUntil (not <$> doesFileExist (dir </> "0.log")) >>= assertBool "0.log was not deleted"
