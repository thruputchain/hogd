-- | Loading a genesis configuration through the scheduler service, ported
-- from the @GenesisConfigValidationTest@ cases of
-- @genesis_config_validation_test.cc@.
--
-- A genesis states limits (the longest bytestring, the largest contract, the
-- savepoint depth, ...) that this build has ceilings for.  Loading is the one
-- place those bounds are checked, so a chain naming more has to be refused
-- there rather than aborting later.
--
-- "Test.Genesis" checks the same bounds on the function that holds them.
-- Here each case runs the whole procedure the scheduler calls, on a context
-- over a fresh database: a refused genesis leaves the database able to load
-- another, and an accepted one is installed, committed as block 0 and hashed.
--
-- The C++ fixture loads the stock genesis root contract from the built
-- contract artifacts; the database stores that contract without looking
-- inside, so a fixed blob stands in for it here.
module Test.GenesisConfigValidation (tests) where

import Control.Exception (bracket, try)
import Control.Monad (void)
import Data.ByteString qualified as BS
import Data.List (isInfixOf)
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Base.Panic (PanicException (..))
import Hogd.Protocol
import Hogdb.Dao qualified as Dao
import Hogdb.Genesis
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Rpc.Sched
import Hogdb.RpcContext
import Hogdb.StorageCost qualified as Cost
import Test.AcctSupport
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao (withDao)
import X23.Rpc.Types (Service)

-- A context over a fresh database with no scheduler connection, and the
-- scheduler-facing service on it.
withScheduler :: (RpcContext -> Service -> IO a) -> IO a
withScheduler act = withDao $ \dao ->
  bracket (newRpcContext dao Nothing) closeRpcContext $ \ctx -> do
    service <- schedService <$> newSchedRpc ctx
    act ctx service

rootContract :: Contract
rootContract = Contract'kRv32 ContractBlob {data_ = BS.pack [1, 2, 3, 4, 5]}

-- Loads a genesis built from a configuration, overriding the default wallet
-- where one is given.  The header is always built to match, so anything other
-- than OK comes from a check past the canonicity and hash gates.
load :: Service -> NetworkConfig -> Maybe DeployedContractHash -> IO DbSchedResult
load service config wallet =
  callService service dbSched1'dbsched_load_genesis_configuration (genesis, value)
  where
    genesis = buildGenesisConfiguration (BS.replicate 32 0) Cost.defaultCostModel rootContract config wallet
    value =
      set
        @"proposal_header"
        ( set @"block_height" 0
            . set @"network_hash" genesis.network_hash
            . set @"config_hash" (computeGenesisConfigHash genesis)
            $ def_ProposalHeader
        )
        def_ConsensusValue

loadWith :: Service -> [(ConfigParamID, Word64)] -> IO DbSchedResult
loadWith service settings =
  load service (foldl (\config (param, value) -> Params.setParam config param value) stockNetworkConfig settings) Nothing

-- Loads a genesis stating the contract size limit and the number of new
-- contracts per transaction.  Both, because the commit-batch bound is on the
-- pair.
loadWithContractLimits :: Service -> Word64 -> Word64 -> IO DbSchedResult
loadWithContractLimits service size count =
  loadWith
    service
    [ (ConfigParamID'kConfigParamMaxContractSizeBytes, size)
    , (ConfigParamID'kConfigParamMaxNewContractsPerTx, count)
    ]

-- State a value by assigning the arm directly, for values the named setter
-- would refuse.
stateDirectly :: NetworkConfig -> ConfigParamID -> Word64 -> NetworkConfig
stateDirectly (NetworkConfig'0 config) param value =
  NetworkConfig'0
    NetworkConfigV0 {params = config.params V.// [(fromIntegral (discToInteger param), Params.makeParam param value)]}

accepted, refused :: HasCallStack => IO DbSchedResult -> Assertion
accepted act = act >>= (@?= DbSchedResult'DbSchedResultOK)
refused act = act >>= (@?= DbSchedResult'DbSchedResultError)

kBatchOverhead :: Word64
kBatchOverhead = 1024

fill :: Word8 -> BS.ByteString
fill = BS.replicate 32

tests :: TestTree
tests =
  testGroup
    "GenesisConfigValidationTest"
    [ -- Recovery to a height finds the block at height h as the commit with
      -- LSN h, so genesis must be the first commit in the database.
      testCase "DiesIfGenesisIsNotTheFirstCommit" $ withScheduler $ \ctx service -> do
        void (expectOk "an earlier commit" (Dao.commit (getDao ctx)))
        try (load service stockNetworkConfig Nothing) >>= \case
          Left (PanicException why) ->
            assertBool ("stopped by another check: " ++ why) ("one commit per block" `isInfixOf` why)
          Right result -> assertFailure ("the load returned " ++ show result)
    , -- The ceiling itself is admissible: it is the largest bytestring the
      -- wire format carries, so a chain may configure exactly it.
      testCase "AcceptsBytestringLimitAtCeiling" $ withScheduler $ \_ service ->
        accepted (loadWith service [(ConfigParamID'kConfigParamMaxBytestringLen, kBytestringCeilingLen)])
    , -- One byte past it is refused.
      testCase "RejectsBytestringLimitAboveCeiling" $ withScheduler $ \_ service ->
        refused (loadWith service [(ConfigParamID'kConfigParamMaxBytestringLen, kBytestringCeilingLen + 1)])
    , -- A database loads genesis once, so each case below ends in at most one
      -- successful load, after any it expects refused.
      --
      -- The subtransaction output limit may be as large as one
      -- executor-to-database message; one byte past that is refused.
      testCase "BoundsSubtransactionOutputLimitByLink" $ withScheduler $ \_ service -> do
        let loadWithLimit limit = loadWith service [(ConfigParamID'kConfigParamMaxSubtransactionOutputBytes, limit)]
        refused (loadWithLimit (kBulkRpcMaxMessageSize + 1))
        accepted (loadWithLimit kBulkRpcMaxMessageSize)
    , -- A contract at the ceiling loads with the stock attachment count; one
      -- byte past it is refused.
      testCase "BoundsContractSizeLimitByCeiling" $ withScheduler $ \_ service -> do
        refused (loadWithContractLimits service (kContractSizeCeilingBytes + 1) 1)
        let stockCount = fromIntegral (Params.maxNewContractsPerTx (Params.fromConfig (configV0 stockNetworkConfig)))
        accepted (loadWithContractLimits service kContractSizeCeilingBytes stockCount)
    , -- The commit-batch bound is on what a transaction can realize, not the
      -- product of the two maxima, so a count at the ceiling still loads.
      -- Pinned from the constants.
      testCase "CommitBatchIsNotTheProductOfTheMaxima" $ withScheduler $ \_ service -> do
        let productFits = (kExecToDbMessageCap - kBatchOverhead) `div` kMaxSerializedContractBytes
        assertBool "at least one" (productFits >= 1)
        accepted (loadWithContractLimits service kContractSizeCeilingBytes (productFits + 1))
    , -- Past the count whose per-row slack alone overflows the message, the
      -- pair is refused whatever the size, and one fewer is admitted.
      testCase "CommitBatchIsBoundedByWhatATransactionCarries" $ withScheduler $ \_ service -> do
        let slackFits =
              (kExecToDbMessageCap - kBatchOverhead - kContractSizeCeilingBytes) `div` kSerializedContractEnvelopeBytes
        assertBool "more than one" (slackFits > 1)
        refused (loadWithContractLimits service kContractSizeCeilingBytes (slackFits + 1))
        refused (loadWithContractLimits service 1024 (slackFits + 1))
        accepted (loadWithContractLimits service kContractSizeCeilingBytes slackFits)
    , -- Savepoint depth may be lowered freely and raised up to the executor's
      -- ceiling; past it the executor could not honour the configuration.
      testCase "BoundsSavepointDepthByExecutorCeiling" $ withScheduler $ \_ service -> do
        let loadWithDepth depth = loadWith service [(ConfigParamID'kConfigParamMaxSavepointDepth, depth)]
        refused (loadWithDepth (kSavepointDepthCeiling + 1))
        accepted (loadWithDepth kSavepointDepthCeiling)
    , -- Root commits need one savepoint even when child TryInvokes are
      -- disabled.
      testCase "RequiresSavepointForRootCommit" $ withScheduler $ \_ service -> do
        refused (loadWith service [(ConfigParamID'kConfigParamMaxSavepointDepth, 0)])
        accepted (loadWith service [(ConfigParamID'kConfigParamMaxSavepointDepth, 1)])
    , -- The RV32 bounds may be raised up to what the VM provisions and
      -- translates.
      testCase "BoundsRv32LimitsByVmCeilings" $ withScheduler $ \_ service -> do
        refused (loadWith service [(ConfigParamID'kConfigParamMaxRv32CodeBytes, kRv32CodeCeilingBytes + 1)])
        refused (loadWith service [(ConfigParamID'kConfigParamMaxRv32MemoryBytes, kRv32MemoryCeilingBytes + 1)])
        accepted (loadWith service [(ConfigParamID'kConfigParamMaxRv32MemoryBytes, kRv32MemoryCeilingBytes)])
    , testCase "AcceptsRv32CodeLimitAtVmCeiling" $ withScheduler $ \_ service ->
        accepted (loadWith service [(ConfigParamID'kConfigParamMaxRv32CodeBytes, kRv32CodeCeilingBytes)])
    , -- The admitted versions must be a range within the formats this build
      -- reads.
      testCase "BoundsRv32ArtifactVersionsByVmFormats" $ withScheduler $ \_ service -> do
        let oldest = kMinRv32ArtifactVersion
            newest = kMaxRv32ArtifactVersion
            loadWithVersions lowest highest =
              loadWith
                service
                [ (ConfigParamID'kConfigParamMinRv32ArtifactVersion, lowest)
                , (ConfigParamID'kConfigParamMaxRv32ArtifactVersion, highest)
                ]
        assertBool "a range" (oldest < newest)
        refused (loadWithVersions (oldest - 1) newest)
        refused (loadWithVersions oldest (newest + 1))
        refused (loadWithVersions newest oldest)
        accepted (loadWithVersions newest newest)
    , -- The admitted syscall API minors must be a range within what this
      -- build implements.
      testCase "BoundsSyscallApiMinorsByTheBuild" $ withScheduler $ \_ service -> do
        -- The named setter states every lower id, so the values are stated
        -- by hand.
        let newest = kSyscallApiMinor
            loadWithMinors lowest highest =
              load
                service
                ( stateDirectly
                    (stateDirectly stockNetworkConfig ConfigParamID'kConfigParamMinSyscallApiMinor lowest)
                    ConfigParamID'kConfigParamMaxSyscallApiMinor
                    highest
                )
                Nothing
        assertBool "implements some minor" (newest > 0)
        refused (loadWithMinors 0 (newest + 1))
        refused (loadWithMinors newest (newest - 1))
        accepted (loadWithMinors newest newest)
    , testCase "AcceptsOnlyTheOldestRv32ArtifactVersion" $ withScheduler $ \_ service ->
        accepted (loadWith service [(ConfigParamID'kConfigParamMaxRv32ArtifactVersion, kMinRv32ArtifactVersion)])
    , -- The stock wallet is written among the genesis prerequisites, so a
      -- genesis that does not override it loads.
      testCase "AcceptsStockDefaultWallet" $ withScheduler $ \_ service ->
        accepted (load service stockNetworkConfig (Just nativeDefaultWalletHash))
    , -- So is one naming a wallet with no height-0 contract row.  A chain may
      -- fund its accounts with its own wallet artifact and name that as its
      -- default, and the ceremony attaches that code in the height-1 block --
      -- so requiring the row here would refuse a supported chain.
      testCase "AcceptsDefaultWalletTheCeremonyDeploys" $ withScheduler $ \_ service ->
        accepted (load service stockNetworkConfig (Just (set @"hash" (fill 0xe7) nativeDefaultWalletHash)))
    ]
  where
    configV0 (NetworkConfig'0 config) = config
