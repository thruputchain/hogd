-- | A debugging aid that follows the life of each block id and logs calls
-- that arrive out of order (@hog_db/block_id_manager.h@).  It changes no
-- behaviour: the scheduler-facing handlers consult it only in debug mode.
module Hogdb.BlockIdManager
  ( BlockIdManager
  , newBlockIdManager
  , logBlockIdTip
  , logBlockOpen
  , logBlockClose
  , logBlockCommit
  , logBlockAbandon
  ) where

import Control.Concurrent.MVar
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as M
import Hogd.Base.Log
import Hogd.Protocol (BlockID)

data BlockIdState = Opened | Closed | Abandoned
  deriving (Eq, Show)

data State = State
  { states :: !(Map BlockID BlockIdState)
  , lastCommitted :: !(Maybe BlockID)
    -- ^ Once a block has committed, every later block id is expected to be
    -- strictly larger.
  }

newtype BlockIdManager = BlockIdManager (MVar State)

newBlockIdManager :: IO BlockIdManager
newBlockIdManager = BlockIdManager <$> newMVar (State M.empty Nothing)

report :: String -> IO ()
report = logError . ("BlockIDStateManager: " ++)

-- | The genesis block, or the last committed block id, set when initialising
-- from the database.
logBlockIdTip :: BlockIdManager -> BlockID -> IO ()
logBlockIdTip (BlockIdManager var) bid = modifyMVar_ var $ \s -> case lastCommitted s of
  Just _ -> s <$ report "last_committed_block_id_ is already set (double initialization)"
  Nothing -> pure s {lastCommitted = Just bid}

logBlockOpen :: BlockIdManager -> BlockID -> BlockID -> IO ()
logBlockOpen (BlockIdManager var) parent bid = modifyMVar_ var $ \s -> case lastCommitted s of
  Nothing -> s <$ report "last_committed_block_id_ is not set (block open before initialization)"
  Just lc
    | parent /= lc ->
        s <$ report ("parent id " ++ show parent ++ " is not the last committed block id " ++ show lc)
    | M.member bid (states s) -> s <$ report ("block id " ++ show bid ++ " is already open (double open)")
    -- Uniqueness is all that is needed, but banning reuse makes debugging
    -- easier.
    | bid <= lc ->
        s <$ report ("block id " ++ show bid ++ " is not strictly greater than the last committed block id " ++ show lc)
    | otherwise -> pure s {states = M.insert bid Opened (states s)}

logBlockClose :: BlockIdManager -> BlockID -> IO ()
logBlockClose (BlockIdManager var) bid = modifyMVar_ var $ \s -> case M.lookup bid (states s) of
  Nothing -> s <$ report ("closing a block id " ++ show bid ++ " that does not exist")
  Just Opened -> pure s {states = M.insert bid Closed (states s)}
  Just _ -> s <$ report ("closing a block id " ++ show bid ++ " that is not open")

logBlockCommit :: BlockIdManager -> BlockID -> IO ()
logBlockCommit (BlockIdManager var) bid = modifyMVar_ var $ \s -> case M.lookup bid (states s) of
  Nothing -> s <$ report ("committing a block id " ++ show bid ++ " that does not exist")
  Just Closed -> pure s {lastCommitted = Just bid, states = M.filterWithKey (\k _ -> k >= bid) (states s)}
  Just _ -> s <$ report ("committing a block id " ++ show bid ++ " that is not closed")

logBlockAbandon :: BlockIdManager -> BlockID -> IO ()
logBlockAbandon (BlockIdManager var) bid = modifyMVar_ var $ \s -> case M.lookup bid (states s) of
  Nothing -> s <$ report ("abandoning a block id " ++ show bid ++ " that does not exist")
  Just Abandoned -> s <$ report ("abandoning a block id " ++ show bid ++ " that is already abandoned")
  Just _ -> pure s {states = M.insert bid Abandoned (states s)}
