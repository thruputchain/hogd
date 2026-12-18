-- | The staged outcome of a block: every row to put or remove when the block
-- commits, and the change those rows make to the state hash
-- (@hog_db/change_set.h@, @db_hash.h@).
--
-- Block close stages rows from many threads at once.  Each thread stages
-- through a 'Writer' of its own, which owns a list of changes and a partial
-- hash delta, so staging takes no lock; 'close' merges the deltas.
module Hogdb.ChangeSet
  ( ChangeSet
  , Writer
  , MaterializedChange (..)
  , changeKey
  , newChangeSet
  , newWriter
  , put
  , remove
  , close
  , stagedChanges
    -- * State hash
  , dbHashFromLtHash
  , ltHashFromDbHash
  , emptyDbHash
  ) where

import Control.Monad (when)
import Data.ByteString (ByteString)
import Data.IORef
import Data.Word (Word8)
import Hogd.Base.Panic
import Hogd.Crypto.LtHash16 (LtHash16, MLtHash16)
import Hogd.Crypto.LtHash16 qualified as LtHash
import Hogd.Protocol (StorageLongHash)
import Hogdb.Status
import Hogdb.Store

-- | One row mutation.
data MaterializedChange
  = MPut !ByteString !Word8 !ByteString
  | MRemove !ByteString
  deriving (Eq, Show)

changeKey :: MaterializedChange -> ByteString
changeKey = \case
  MPut k _ _ -> k
  MRemove k -> k

data ChangeSet = ChangeSet
  { csStore :: !Store
  , csComputeHash :: !Bool
  , csWriters :: !(IORef [Writer])
  }

data Writer = Writer
  { wSet :: !ChangeSet
  , wChanges :: !(IORef [MaterializedChange])
  , wHash :: !MLtHash16
  }

-- | With hashing off, staging skips the hash delta entirely; only tests and
-- benchmarks may do that, since consensus needs the hash.
newChangeSet :: Store -> Bool -> IO ChangeSet
newChangeSet store computeHash = ChangeSet store computeHash <$> newIORef []

-- | A staging handle for one thread.
newWriter :: ChangeSet -> IO Writer
newWriter cs = do
  w <- Writer cs <$> newIORef [] <*> LtHash.newM
  atomicModifyIORef' (csWriters cs) (\ws -> (w : ws, ()))
  pure w

-- | Stage a row.  The hash delta adds the new row and removes the row it
-- replaces, read from the store as it stands.
put :: Writer -> ByteString -> Word8 -> ByteString -> IO ()
put w key ty value = do
  let cs = wSet w
  when (csComputeHash cs && isStateItem key) $ do
    LtHash.addItemM (wHash w) key ty value
    old <- storeGet (csStore cs) key
    case old of
      Right item -> LtHash.removeItemM (wHash w) key (itemType item) (itemValue item)
      Left _ -> pure ()
  modifyIORef' (wChanges w) (MPut key ty value :)

-- | Stage a removal.  Removing a row that does not exist stages nothing.
remove :: Writer -> ByteString -> IO ()
remove w key = do
  let cs = wSet w
  old <- storeGet (csStore cs) key
  case old of
    Left ENotFound -> pure ()
    Left e -> panicIO ("ChangeSet.remove: reading the row to remove failed: " ++ hogDbMessage e)
    Right item -> do
      when (csComputeHash cs && isStateItem key) $
        LtHash.removeItemM (wHash w) key (itemType item) (itemValue item)
      modifyIORef' (wChanges w) (MRemove key :)

-- | The combined hash delta of everything staged.
close :: ChangeSet -> IO LtHash16
close cs = do
  writers <- readIORef (csWriters cs)
  deltas <- mapM (LtHash.freeze . wHash) writers
  pure (mconcat deltas)

-- | The staged changes, one list per writer, each in staging order.
stagedChanges :: ChangeSet -> IO [[MaterializedChange]]
stagedChanges cs = do
  writers <- readIORef (csWriters cs)
  filter (not . null) <$> mapM (fmap reverse . readIORef . wChanges) writers

dbHashFromLtHash :: LtHash16 -> StorageLongHash
dbHashFromLtHash = LtHash.toBytes

ltHashFromDbHash :: StorageLongHash -> LtHash16
ltHashFromDbHash h = case LtHash.fromBytes h of
  Just lt -> lt
  Nothing -> panic "state hash is not 2048 bytes"

-- | The hash of a database with no state items: all zero.
emptyDbHash :: StorageLongHash
emptyDbHash = dbHashFromLtHash mempty
