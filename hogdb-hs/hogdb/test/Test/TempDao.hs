-- | Databases in temporary directories, for tests.
module Test.TempDao
  ( withTempDir
  , openDao
  , closeDao
  , withDaoAt
  , withDao
  , zeroValue
  , heapBytes
  ) where

import Control.Exception (bracket)
import Data.ByteString qualified as BS
import Hogd.Base.Panic
import Hogd.Protocol (Xdr, decodePrefix)
import Hogdb.Dao
import Hogdb.Store
import Ramdb qualified
import System.Directory (getTemporaryDirectory, removePathForcibly)
import System.FilePath ((</>))
import System.Posix.Temp (mkdtemp)

-- | Ample for any test here.
heapBytes :: Int
heapBytes = 64 * 1024 * 1024

withTempDir :: (FilePath -> IO a) -> IO a
withTempDir = bracket create removePathForcibly
  where
    create = do
      tmp <- getTemporaryDirectory
      mkdtemp (tmp </> "hogdb-test-")

-- | Open (creating if absent) the database in a directory.
openDao :: FilePath -> IO Dao
openDao dir =
  Ramdb.open dir heapBytes >>= \case
    Left e -> panicIO ("cannot open test database: " ++ Ramdb.dbCodeMessage e)
    Right db -> newDao (newStore db)

-- | Close the database under a 'Dao', as its destructor does in the C++.
closeDao :: Dao -> IO ()
closeDao = Ramdb.close . storeDatabase . daoStore

withDaoAt :: FilePath -> (Dao -> IO a) -> IO a
withDaoAt dir = bracket (openDao dir) closeDao

-- | A fresh database that lives as long as the action.
withDao :: (Dao -> IO a) -> IO a
withDao act = withTempDir (`withDaoAt` act)

-- | The value an all-zero encoding decodes to: what value-initialising the
-- corresponding C++ struct gives.
zeroValue :: Xdr a => a
zeroValue = case decodePrefix (BS.replicate 65536 0) of
  Right (v, _) -> v
  Left e -> panic ("type has no all-zero value: " ++ show e)
