-- | Backing a database out to an earlier block
-- (@hog_db/recover_to_height.h@).
module Hogdb.RecoverToHeight
  ( recoverToHeight
  ) where

import Hogd.Base.Log
import Hogd.Protocol
import Hogdb.Dao
import Hogdb.Status
import Hogdb.Store
import Ramdb qualified

-- The height of the last block a database holds, or -1 if it holds none.
-- Closes the database.
committedHeight :: Ramdb.Database -> IO (Maybe BlockHeight)
committedHeight db = do
  dao <- newDao (newStore db)
  tip <- readDbTip dao
  Ramdb.close db
  case tip of
    Right t -> pure (Just t.value.proposal_header.block_height)
    Left ENotFound -> pure (Just (-1))
    Left e -> do
      critical ("failed to read DbTip: " ++ hogDbMessage e)
      pure Nothing

-- | Delete from the database at a path the commits of every block above a
-- height.  If the database cannot recover to that height, returns 'False'
-- before deleting anything.  A database cannot recover below its newest
-- snapshot, because ramdb deletes the log files a snapshot covers.
recoverToHeight :: FilePath -> Int -> BlockHeight -> IO Bool
recoverToHeight path ramBytes height
  | height < 0 = do
      critical ("cannot recover to negative height " ++ show height)
      pure False
  | otherwise =
      Ramdb.check path ramBytes >>= \case
        Left e -> do
          critical ("database check failed: path '" ++ path ++ "', " ++ Ramdb.dbCodeMessage e)
          pure False
        Right nextLsn ->
          Ramdb.openLsn path nextLsn ramBytes >>= \case
            Left e -> do
              critical ("could not open database: path '" ++ path ++ "', " ++ Ramdb.dbCodeMessage e)
              pure False
            Right db ->
              committedHeight db >>= \case
                Nothing -> pure False
                Just tip -> recoverFrom nextLsn tip
  where
    recoverFrom nextLsn tip
      | tip < height = do
          critical ("cannot recover to height " ++ show height ++ ": the database is at height " ++ show tip)
          pure False
      | tip == height = do
          info ("database is already at height " ++ show height ++ "; nothing to recover")
          pure True
      -- Block h is the commit with LSN h: each block, starting with genesis
      -- at height 0, makes exactly one commit.
      | nextLsn /= fromIntegral tip + 1 = do
          critical $
            "cannot recover to height "
              ++ show height
              ++ ": the database holds "
              ++ show nextLsn
              ++ " commits but is at height "
              ++ show tip
          pure False
      | otherwise = do
          info ("recovering database from height " ++ show tip ++ " to height " ++ show height)
          Ramdb.openTruncate path (fromIntegral height + 1) ramBytes >>= \case
            Left e -> do
              critical $
                "could not recover database to height "
                  ++ show height
                  ++ ": "
                  ++ Ramdb.dbCodeMessage e
                  ++ ". A database cannot recover below its newest snapshot; resync the node instead."
              pure False
            Right db ->
              committedHeight db >>= \case
                Nothing -> pure False
                Just recovered
                  | recovered /= height -> do
                      critical $
                        "recovered database is at height "
                          ++ show recovered
                          ++ ", not height "
                          ++ show height
                      pure False
                  | otherwise -> do
                      info ("recovered database to height " ++ show height)
                      pure True
