-- | Gating a recovered tip (@startup_validation_test.cc@).
module Test.StartupValidation (tests) where

import Control.Monad (forM_)
import Data.ByteString qualified as BS
import Data.Vector qualified as V
import Hogd.Protocol
import Hogdb.ChangeSet (emptyDbHash)
import Hogdb.Dao
import Hogdb.Genesis
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.StartupValidation
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.StorageCost qualified as Cost
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao

tests :: TestTree
tests =
  testGroup
    "StartupValidation"
    [ testCase "accepts the tip its header commits to" $
        recovered $ \dir -> withDaoAt dir $ \dao -> do
          tip <- ok (readDbTip dao)
          tip.default_wallet @?= nativeDefaultWalletHash
          tipIsServable dao tip costModel >>= (@?= True)
    , -- The tip row is global metadata, so rewriting the wallet selector there
      -- leaves the state hash untouched.  The config hash is what notices.
      testCase "rejects a rewritten default wallet" $
        recovered $ \dir -> withDaoAt dir $ \dao -> do
          tip <- ok (readDbTip dao)
          stateHash <- computeFullDbHash dao
          ok (writeDbTip dao (set @"default_wallet" absentWallet tip))
          _ <- ok (commit dao)
          -- Unchanged, which is why nothing else catches this.
          computeFullDbHash dao >>= (@?= stateHash)
          tampered <- ok (readDbTip dao)
          tampered.default_wallet @?= absentWallet
          tipIsServable dao tampered costModel >>= (@?= False)
    , -- The cost model row is the other unhashed row; startup reads the model
      -- it passes here straight off it, so a rewrite arrives as a differing
      -- model.
      testCase "rejects a rewritten cost model" $
        recovered $ \dir -> withDaoAt dir $ \dao -> do
          tip <- ok (readDbTip dao)
          let xdr = Cost.toXdr costModel
              bumped = Cost.fromXdr (set @"balance_cost" (xdr.balance_cost + 1) xdr)
          tipIsServable dao tip bumped >>= (@?= False)
    , -- A wallet the header commits to but whose row is absent.  Nothing
      -- before execution reads it, so otherwise the first root call finds
      -- out.
      testCase "rejects a default wallet with no contract row" $
        recovered $ \dir -> withDaoAt dir $ \dao -> do
          tip <- ok (readDbTip dao)
          assertBool "past genesis" (tip.value.proposal_header.block_height > 0)
          let renamed = rehash (set @"default_wallet" absentWallet tip)
          readContractCode dao absentWallet.hash >>= (@?= Left ENotFound)
          tipIsServable dao renamed costModel >>= (@?= False)
    , -- The same tip at height 0 is served: the genesis ceremony attaches that
      -- code in the height-1 block, so the row is legitimately absent.
      testCase "accepts a default wallet the ceremony has yet to deploy" $
        recovered $ \dir -> withDaoAt dir $ \dao -> do
          tip <- ok (readDbTip dao)
          let atGenesis = rehash (set @"default_wallet" absentWallet (withHeight 0 tip))
          readContractCode dao absentWallet.hash >>= (@?= Left ENotFound)
          tipIsServable dao atGenesis costModel >>= (@?= True)
    , -- Refused before the hash is computed, rather than aborting inside it.
      testCase "rejects a non-canonical network config" $
        recovered $ \dir -> withDaoAt dir $ \dao -> do
          tip <- ok (readDbTip dao)
          let gapped =
                NetworkConfig'0
                  NetworkConfigV0 {params = V.singleton (Params.makeParam ConfigParamID'kConfigParamMaxCrossInvokeDepth 256)}
          assertBool "not canonical" (not (configHashable gapped))
          tipIsServable dao (set @"network_config" gapped tip) costModel >>= (@?= False)
    , testCase "rejects persisted negative heights" $
        recovered $ \dir -> withDaoAt dir $ \dao -> do
          tip <- ok (readDbTip dao)
          forM_ [-1, -2, minBound] $ \height -> do
            ok (writeDbTip dao (withHeight height tip))
            _ <- ok (commit dao)
            reread <- ok (readDbTip dao)
            tipIsServable dao reread costModel >>= (@?= False)
    , -- The successor height would overflow, so the maximum committed height
      -- is refused even though it is nonnegative.
      testCase "rejects the persisted maximum height" $
        recovered $ \dir -> withDaoAt dir $ \dao -> do
          tip <- ok (readDbTip dao)
          ok (writeDbTip dao (withHeight maxBound tip))
          _ <- ok (commit dao)
          reread <- ok (readDbTip dao)
          tipIsServable dao reread costModel >>= (@?= False)
    , -- A tampered default-wallet type must not survive the recovery round
      -- trip into a servable tip.
      testCase "rejects a default wallet with an unregistered contract type" $
        recovered $ \dir -> do
          rewriteTip dir $ \tip ->
            -- Rehashed so the config hash check passes and the type check is
            -- what bites.
            rehash (set @"default_wallet" (set @"contract_type" (ContractType (-1)) tip.default_wallet) tip)
          withDaoAt dir $ \dao -> do
            tip <- ok (readDbTip dao)
            tipIsServable dao tip costModel >>= (@?= False)
    , testCase "rejects the test-only mock contract type as a default wallet" $
        recovered $ \dir -> do
          rewriteTip dir $ \tip ->
            rehash (set @"default_wallet" (set @"contract_type" ContractType'kMockTest tip.default_wallet) tip)
          withDaoAt dir $ \dao -> do
            tip <- ok (readDbTip dao)
            tipIsServable dao tip costModel >>= (@?= False)
    , -- A retained code hash with a rewritten type and a recomputed config
      -- hash passes the earlier checks, so startup must still refuse the
      -- mismatch against the decoded code row.
      testCase "rejects a default wallet type that mismatches the contract row" $
        recovered $ \dir -> do
          rewriteTip dir $ \tip ->
            rehash (set @"default_wallet" (set @"contract_type" ContractType'kRv32 tip.default_wallet) tip)
          withDaoAt dir $ \dao -> do
            tip <- ok (readDbTip dao)
            -- The native wallet's code row is still there under the retained
            -- hash, so the rejection is the mismatch, not a missing row.
            _ <- ok (readContractCode dao tip.default_wallet.hash)
            tipIsServable dao tip costModel >>= (@?= False)
    , -- A wallet code row that does not decode as a contract is corrupt
      -- recovered state.
      testCase "rejects a default wallet with an undecodable contract row" $
        recovered $ \dir -> withDaoAt dir $ \dao -> do
          tip <- ok (readDbTip dao)
          ok (writeContractCode dao nativeDefaultWalletHash.hash (BS.pack [0, 0, 0]))
          _ <- ok (commit dao)
          tipIsServable dao tip costModel >>= (@?= False)
    , -- A valid rewrite of the tip can set the savepoint depth outside the
      -- genesis bounds, and recovery must reapply them.
      testCase "rejects a max_savepoint_depth outside the genesis bounds" $
        forM_ [0, kSavepointDepthCeiling + 1] $ \depth ->
          recovered $ \dir -> do
            rewriteTip dir $ \tip ->
              rehash
                ( set
                    @"network_config"
                    (Params.setParam tip.network_config ConfigParamID'kConfigParamMaxSavepointDepth depth)
                    tip
                )
            withDaoAt dir $ \dao -> do
              tip <- ok (readDbTip dao)
              tipIsServable dao tip costModel >>= (@?= False)
    , -- Genesis load refuses a configuration admitting an artifact format the
      -- build does not read or a syscall API minor it does not implement.  A
      -- recovered tip can still carry one, and recovery must refuse it too.
      testCase "rejects admission ranges the build cannot serve" $
        forM_
          [ (ConfigParamID'kConfigParamMaxRv32ArtifactVersion, kMaxRv32ArtifactVersion + 1)
          , (ConfigParamID'kConfigParamMinRv32ArtifactVersion, kMinRv32ArtifactVersion - 1)
          , (ConfigParamID'kConfigParamMinRv32ArtifactVersion, kMaxRv32ArtifactVersion + 1)
          , (ConfigParamID'kConfigParamMaxSyscallApiMinor, kSyscallApiMinor + 1)
          , (ConfigParamID'kConfigParamMinSyscallApiMinor, kSyscallApiMinor + 1)
          ]
          $ \(param, value) ->
            recovered $ \dir -> do
              rewriteTip dir $ \tip ->
                rehash (set @"network_config" (stateDirectly Params.statedDefaults param value) tip)
              withDaoAt dir $ \dao -> do
                tip <- ok (readDbTip dao)
                served <- tipIsServable dao tip costModel
                assertBool (Params.configParamName param ++ "=" ++ show value) (not served)
    ]

costModel :: StorageCostModel
costModel = Cost.defaultCostModel

ok :: IO (HogDbStatus a) -> IO a
ok act = act >>= either (\e -> assertFailure ("unexpected error: " ++ hogDbMessage e)) pure

-- Past the height-1 ceremony, so the wallet-row rule is in force.
tipHeight :: BlockHeight
tipHeight = 4

nativeDefaultWalletContract :: Contract
nativeDefaultWalletContract = Contract'kNative HogexecPrecompiledNativeContracts'kNativeContractDefaultWallet

-- A wallet no contract row exists for.
absentWallet :: DeployedContractHash
absentWallet = set @"hash" (BS.replicate 32 0xe7) nativeDefaultWalletHash

withHeight :: BlockHeight -> DbTip -> DbTip
withHeight height tip =
  set @"value" (set @"proposal_header" (set @"block_height" height tip.value.proposal_header) tip.value) tip

-- Restate the config hash for the tip's configuration, so that a check past
-- the hash is the one a test exercises.
rehash :: DbTip -> DbTip
rehash tip =
  set
    @"value"
    ( set
        @"proposal_header"
        ( set
            @"config_hash"
            (computeConfigHash (makeConfigHashPreimage costModel tip.network_config tip.default_wallet))
            tip.value.proposal_header
        )
        tip.value
    )
    tip

-- State a value by assigning the arm directly: the named setter would
-- refuse a value outside what the build may state.
stateDirectly :: NetworkConfig -> ConfigParamID -> Word64 -> NetworkConfig
stateDirectly (NetworkConfig'0 c) i v =
  NetworkConfig'0 NetworkConfigV0 {params = c.params V.// [(fromIntegral (discToInteger i), Params.makeParam i v)]}

-- Rewrite the persisted tip, commit, and close, as a tamper would leave it.
rewriteTip :: FilePath -> (DbTip -> DbTip) -> IO ()
rewriteTip dir f = withDaoAt dir $ \dao -> do
  tip <- ok (readDbTip dao)
  ok (writeDbTip dao (f tip))
  _ <- ok (commit dao)
  pure ()

-- | Run a test on what an honest node leaves behind: the wallet's contract
-- row, the cost model, and a tip whose header states the config hash its
-- configuration hashes to.
recovered :: (FilePath -> IO a) -> IO a
recovered act = withTempDir $ \dir -> do
  withDaoAt dir $ \dao -> do
    ok (writeCostModel dao costModel)
    -- Writing the row under a hash the genesis helper does not name would
    -- make every case pass for the wrong reason.
    sha256Xdr nativeDefaultWalletContract @?= nativeDefaultWalletHash.hash
    ok (writeContractCode dao (sha256Xdr nativeDefaultWalletContract) (encode nativeDefaultWalletContract))
    stateHash <- computeFullDbHash dao
    assertBool "the state is not empty" (stateHash /= emptyDbHash)
    let zero = zeroValue :: DbTip
        tip =
          rehash . withHeight tipHeight $
            set @"network_config" stockNetworkConfig $
              set @"default_wallet" nativeDefaultWalletHash $
                set @"storage_long_hash" stateHash $
                  set @"id" 7 zero
    ok (writeDbTip dao tip)
    _ <- ok (commit dao)
    pure ()
  act dir
