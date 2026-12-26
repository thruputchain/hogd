-- | Backing a database out to an earlier block (@recover_to_height_test.cc@).
module Test.RecoverToHeight (tests) where

import Control.Monad (forM_, void)
import Hogd.Protocol
import Hogdb.Dao
import Hogdb.RecoverToHeight
import Hogdb.Status
import Hogdb.Types (BlockTXID)
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao

-- The tip ids of blocks committed before and after a recovery, so a test can
-- tell the two blocks at one height apart.
beforeRecovery, afterRecovery :: BlockTXID
beforeRecovery = 100
afterRecovery = 200

ok :: IO (HogDbStatus a) -> IO a
ok act = act >>= either (\e -> assertFailure ("unexpected error: " ++ hogDbMessage e)) pure

-- Commit the blocks at heights first to last in one ramdb commit each, as
-- block commit does.  The commit of the block at the snapshot height, if
-- any, also starts a snapshot.
commitBlocks :: FilePath -> BlockHeight -> BlockHeight -> BlockTXID -> Maybe BlockHeight -> IO ()
commitBlocks dir first lastHeight idBase snapshotHeight = withDaoAt dir $ \dao ->
  forM_ [first .. lastHeight] $ \h -> do
    let zero = zeroValue :: DbTip
        tip =
          set @"id" (idBase + fromIntegral h) $
            set @"value" (set @"proposal_header" (set @"block_height" h zero.value.proposal_header) zero.value) zero
    ok (writeDbTip dao tip)
    void (ok (if Just h == snapshotHeight then commitAndSnapshot dao else commit dao))

-- The id of the tip a normal open recovers.
tipId :: FilePath -> IO BlockTXID
tipId dir = withDaoAt dir $ \dao -> (.id) <$> ok (readDbTip dao)

recover :: FilePath -> BlockHeight -> IO Bool
recover dir = recoverToHeight dir heapBytes

tests :: TestTree
tests =
  testGroup
    "RecoverToHeight"
    [ testCase "new blocks replace the recovered ones" $
        withTempDir $ \dir -> do
          commitBlocks dir 0 3 beforeRecovery Nothing
          recover dir 1 >>= (@?= True)
          tipId dir >>= (@?= beforeRecovery + 1)
          commitBlocks dir 2 3 afterRecovery Nothing
          tipId dir >>= (@?= afterRecovery + 3)
    , testCase "recover below a snapshot whose log files remain" $
        withTempDir $ \dir -> do
          commitBlocks dir 0 3 beforeRecovery (Just 2)
          recover dir 1 >>= (@?= True)
          tipId dir >>= (@?= beforeRecovery + 1)
          commitBlocks dir 2 3 afterRecovery Nothing
          tipId dir >>= (@?= afterRecovery + 3)
    , testCase "recover to genesis" $
        withTempDir $ \dir -> do
          commitBlocks dir 0 3 beforeRecovery Nothing
          recover dir 0 >>= (@?= True)
          tipId dir >>= (@?= beforeRecovery)
    , testCase "recover to the tip changes nothing" $
        withTempDir $ \dir -> do
          commitBlocks dir 0 3 beforeRecovery Nothing
          recover dir 3 >>= (@?= True)
          tipId dir >>= (@?= beforeRecovery + 3)
    , testCase "fails above the tip" $
        withTempDir $ \dir -> do
          commitBlocks dir 0 3 beforeRecovery Nothing
          recover dir 4 >>= (@?= False)
          tipId dir >>= (@?= beforeRecovery + 3)
    , testCase "fails on a fresh database" $
        withTempDir $ \dir -> recover dir 0 >>= (@?= False)
    , testCase "fails for a negative height" $
        withTempDir $ \dir -> do
          commitBlocks dir 0 1 beforeRecovery Nothing
          recover dir (-1) >>= (@?= False)
          tipId dir >>= (@?= beforeRecovery + 1)
    , -- A commit that is not a block breaks the map from height to LSN, so
      -- the recovery must refuse before it deletes anything.
      testCase "fails without deleting if commits do not match heights" $
        withTempDir $ \dir -> do
          commitBlocks dir 0 3 beforeRecovery Nothing
          withDaoAt dir $ \dao -> void (ok (commit dao))
          recover dir 1 >>= (@?= False)
          tipId dir >>= (@?= beforeRecovery + 3)
    ]
