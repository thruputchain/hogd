-- | Genesis helpers: the fixed addresses, the config hash, the records a
-- genesis installs, and the bounds a genesis configuration must respect.
--
-- The bound checks port @genesis_config_validation_test.cc@ through
-- 'genesisLoadRejection', which holds the argument checks of
-- @dbsched_load_genesis_configuration@.  The golden hashes were printed by a
-- program built from the C++ sources (@compute_config_hash@,
-- @visit_genesis_execution_prerequisites@, @native_default_wallet_hash@,
-- @calculate_genesis_deployment_address@) at the protocol commit this tree
-- pins.
module Test.Genesis (tests) where

import Control.Exception (evaluate, try)
import Control.Monad (forM_)
import Data.ByteString qualified as BS
import Data.Char (isAlphaNum, isSpace)
import Data.List (isInfixOf, isPrefixOf, tails)
import Data.Maybe (isJust, isNothing)
import Data.Vector qualified as V
import Hogd.Base.Bytes (decodeHex, encodeHex)
import Hogd.Base.Panic (PanicException)
import Hogd.Protocol
import Hogdb.Genesis
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.StorageCost qualified as Cost
import System.Directory (doesFileExist)
import System.FilePath ((</>))
import Test.Tasty
import Test.Tasty.HUnit

tests :: TestTree
tests =
  testGroup
    "Genesis"
    [ constantTests
    , hashTests
    , prerequisiteTests
    , builderTests
    , loadTests
    ]

hex :: String -> BS.ByteString
hex s = maybe (error ("bad hex in test: " ++ s)) id (decodeHex s)

panics :: a -> Assertion
panics v =
  try (evaluate v) >>= \case
    Left (_ :: PanicException) -> pure ()
    Right _ -> assertFailure "expected a panic"

--------------------------------------------------------------------------------
-- Constants

-- | Where each restated constant is defined in the C++ tree, and the text of
-- its definition there.  A change to any of these definitions fails the
-- test, which is the cue to carry the change over to "Hogdb.Genesis".
cxxDefinitions :: [(FilePath, String, String)]
cxxDefinitions =
  [ ("hogd/hog_exec/common/limits.h", "kMaxBytesTransaction", "1'900'000")
  , ("hogd/hog_exec/common/limits.h", "kSavepointDepthCeiling", "static_cast<uint32_t>(kMaxSavepointDepth)")
  , ("hogd/hog_exec/common/limits.h", "kExecToDbMessageCap", "0x100'0000")
  , ("hogd/hog_exec/common/limits.h", "kContractSizeCeilingBytes", "kMaxBytesTransaction")
  , ("hogd/hog_exec/common/limits.h", "kSerializedContractEnvelopeBytes", "16")
  , ("hogd/hog_exec/common/limits.h", "kMaxSerializedContractBytes", "serialized_contract_bound(kContractSizeCeilingBytes)")
  , ("hogd/hog_exec/runtime/rv32/program.h", "kMemoryCeilingBytes", "16 * 1024 * 1024")
  , ("hogd/hog_exec/runtime/rv32/program.h", "kCodeCeilingBytes", "4 * 1024 * 1024")
  , ("hogd/base/rpc_message_size.h", "kBulkRpcMaxMessageSize", "0x7fffffff")
  , ("hogd/genesis/genesis_constants.h", "kNullContractAddress", "genesis_contract_address(GenesisContractAddresses::kAddressNull)")
  , ("hogd/genesis/genesis_constants.h", "kNativeTokenContractAddress", "genesis_contract_address(GenesisContractAddresses::kAddressNativeToken)")
  , ("hogd/genesis/genesis_constants.h", "kGenesisRootContractAddress", "genesis_contract_address(GenesisContractAddresses::kAddressGenesisRoot)")
  ]

-- The text between @name =@ and the next semicolon, whitespace collapsed,
-- for the first place the identifier is assigned.
definitionOf :: String -> String -> Maybe String
definitionOf name src =
  case [rest | (before, t) <- zip (' ' : src) (tails src), not (isIdent before), Just rest <- [assigned t]] of
    (rest : _) -> Just (unwords (words (takeWhile (/= ';') rest)))
    [] -> Nothing
  where
    isIdent c = isAlphaNum c || c == '_'
    assigned t
      | name `isPrefixOf` t =
          case dropWhile isSpace (drop (length name) t) of
            ('=' : rest) | take 1 rest /= "=" -> Just rest
            _ -> Nothing
      | otherwise = Nothing

constantTests :: TestTree
constantTests =
  testGroup
    "constants"
    [ testCase "values" $ do
        (kMaxBytesTransaction :: Int) @?= 1900000
        (kContractSizeCeilingBytes :: Int) @?= 1900000
        (kSerializedContractEnvelopeBytes :: Int) @?= 16
        (kMaxSerializedContractBytes :: Int) @?= 1900016
        serializedContractBound (5 :: Int) @?= 21
        (kExecToDbMessageCap :: Int) @?= 16777216
        (kBulkRpcMaxMessageSize :: Int) @?= 2147483647
        (kSavepointDepthCeiling :: Int) @?= 1024
        (kRv32CodeCeilingBytes :: Int) @?= 4194304
        (kRv32MemoryCeilingBytes :: Int) @?= 16777216
        kGenesisBlockID @?= 0
        kGenesisBlockHeight @?= 0
    , testCase "a contract at the ceiling fits one executor message" $
        assertBool "fits" ((kMaxSerializedContractBytes :: Int) + 1024 <= kExecToDbMessageCap)
    , testCase "one-byte chunk indexes cover the largest contract row" $
        -- Chunks carry 63 KiB each (Hogdb.Store).
        assertBool "at most 255 chunks" (((kMaxSerializedContractBytes :: Int) + 63 * 1024 - 1) `div` (63 * 1024) <= 255)
    , testCase "well-known addresses" $ do
        kNullContractAddress @?= BS.replicate 32 0
        kNativeTokenContractAddress @?= BS.replicate 31 0 <> BS.pack [1]
        kGenesisRootContractAddress @?= BS.replicate 31 0 <> BS.pack [2]
        genesisContractAddress (GenesisContractAddresses 0x01020304) @?= BS.replicate 28 0 <> BS.pack [1, 2, 3, 4]
        kNativeTokenTotalSupplyKey @?= BS.replicate 32 0
    , testCase "definitions are found by whole identifier and first assignment" $ do
        let src = "// kFoo == 1 is not it\nconstexpr int kNotkFoo = 9;\ninline constexpr size_t kFoo =\n    1'000 *  2;\nkFoo = 3;"
        definitionOf "kFoo" src @?= Just "1'000 * 2"
        definitionOf "kBar" src @?= Nothing
    , testCase "restated constants match their C++ definitions" $ do
        let root = ".." </> ".."
        present <- doesFileExist (root </> "hogd" </> "hog_exec" </> "common" </> "limits.h")
        if not present
          then pure () -- built outside the repository; nothing to compare with
          else forM_ cxxDefinitions $ \(file, name, expected) -> do
            src <- readFile (root </> file)
            assertEqual (file ++ ": " ++ name) (Just expected) (definitionOf name src)
    ]

--------------------------------------------------------------------------------
-- Hashes

networkHash :: NetworkHash
networkHash = BS.pack [0 .. 31]

rootContract :: Contract
rootContract = Contract'kRv32 ContractBlob {data_ = BS.pack [1, 2, 3, 4, 5]}

fixedGenesis :: GenesisConfiguration
fixedGenesis = buildGenesisConfiguration networkHash Cost.defaultCostModel rootContract stockNetworkConfig Nothing

hashTests :: TestTree
hashTests =
  testGroup
    "hashes"
    [ testCase "native default wallet" $ do
        encodeHex nativeDefaultWalletHash.hash @?= "0f585dd518ed0644f3edfd3f7d5012cc9f445c4c9d24e168e694c4d6f36faea6"
        nativeDefaultWalletHash.contract_size @?= 0
        nativeDefaultWalletHash.contract_type @?= ContractType'kNative
    , testCase "the stock network config states every parameter at its default" $ do
        encodeHex (encode stockNetworkConfig)
          @?= concat
            [ "0000000000000014"
            , "0000000000000020" -- max_sha256_buffers = 32
            , "0000000100000010"
            , "0000000200000004"
            , "0000000300001000"
            , "0000000400080000"
            , "0000000500000400"
            , "0000000600001000"
            , "0000000700000004"
            , "0000000800040000"
            , "0000000900010000"
            , "0000000a00000040"
            , "0000000b00010000"
            , "0000000c00000400"
            , "0000000d000000003b9aca00" -- max_tx_gas, a 64-bit arm
            , "0000000e00000005"
            , "0000000f00000007"
            , "0000001004000000"
            , "0000001100000000"
            , "0000001200000004"
            , "0000001300000100"
            ]
        encodeHex (sha256Xdr stockNetworkConfig) @?= "6142d696b2ef8022611d5516ddba288771939476883be12640aa7c27cc4ebb99"
    , testCase "genesis config hash" $ do
        encodeHex (sha256Xdr fixedGenesis) @?= "b11a116b803d355728382c7b24d1953048141fcae019ab71882c4c80308bd1d8"
        encodeHex (computeGenesisConfigHash fixedGenesis) @?= "8c50201416ffa1d5586d6d5a02996951648411e1ce55a81bac385feb26357a6c"
    , testCase "the preimage of the parts hashes like the whole configuration" $
        computeConfigHash (makeConfigHashPreimage Cost.defaultCostModel stockNetworkConfig nativeDefaultWalletHash)
          @?= computeGenesisConfigHash fixedGenesis
    , testCase "a partly stated configuration and a non-default cost model" $ do
        let small = Params.setParam (NetworkConfig'0 NetworkConfigV0 {params = V.empty}) ConfigParamID'kConfigParamMaxSavepointDepth 7
            other = set @"hash" (BS.replicate 32 0xe7) nativeDefaultWalletHash
        encodeHex (encode small)
          @?= "0000000000000006000000000000002000000001000000100000000200000004000000030000100000000004000800000000000500000007"
        encodeHex (computeConfigHash (makeConfigHashPreimage (Cost.testCostModel 1 2 3 4 5) small other))
          @?= "d57f2b9f3c9b1216a4798532b058492acb05b13cef6fd1f6149c1961c856cd64"
    , testCase "genesis deployment address" $
        encodeHex (calculateGenesisDeploymentAddress (BS.replicate 32 0xab) (BS.replicate 32 0x11))
          @?= "64af1bb3b9c2160519896ba1853752dd614d40f2c1342b43c55f87dcfd04a9b3"
    , testCase "only a gapless prefix of parameter ids is hashable" $ do
        assertBool "stock" (configHashable stockNetworkConfig)
        assertBool "empty" (configHashable (NetworkConfig'0 NetworkConfigV0 {params = V.empty}))
        assertBool "gapped" (not (configHashable gapped))
        panics (makeConfigHashPreimage Cost.defaultCostModel gapped nativeDefaultWalletHash)
        panics (computeGenesisConfigHash (set @"network_config" gapped fixedGenesis))
    ]

-- States parameter 1 without parameter 0.
gapped :: NetworkConfig
gapped =
  NetworkConfig'0
    NetworkConfigV0 {params = V.singleton (Params.makeParam ConfigParamID'kConfigParamMaxCrossInvokeDepth 256)}

--------------------------------------------------------------------------------
-- Prerequisites

prerequisiteTests :: TestTree
prerequisiteTests =
  testGroup
    "execution prerequisites"
    [ testCase "the C++ visiting order and contents" $ do
        let token = Contract'kNative HogexecPrecompiledNativeContracts'kNativeContractNativeToken
            wallet = Contract'kNative HogexecPrecompiledNativeContracts'kNativeContractDefaultWallet
            rootHash = hex "a6c5966e198b8b4509c30606c580715281c30060582f2479b1d18ebd94a6d59f"
            tokenHash = hex "cbbc48750debb8535093b3deaf88ac7f4cff87425576a58de2bac754acdb4616"
        case genesisExecutionPrerequisites fixedGenesis of
          [ GenesisContract c0
            , GenesisDeployment a1 d1
            , GenesisAuthData a2 auth
            , GenesisContract c3
            , GenesisDeployment a4 d4
            , GenesisContract c5
            ] -> do
              c0 @?= rootContract
              encodeHex (encode c0) @?= "00000003000000050102030405000000"
              sha256Xdr c0 @?= rootHash
              a1 @?= kGenesisRootContractAddress
              d1 @?= DeployedContractHash {hash = rootHash, contract_size = 5, contract_type = ContractType'kRv32}
              a2 @?= kGenesisRootContractAddress
              BS.length (encode auth) @?= 96
              encodeHex (sha256Xdr auth) @?= "2ea9ab9198d1638007400cd2c3bef1cc745b864b76011a0e1bc52180ac6452d4"
              auth.required_weight @?= 0
              auth.last_written_height @?= 0
              assertBool "no keys" (V.all (== Nothing) auth.public_keys)
              c3 @?= token
              encodeHex (encode c3) @?= "0000000100000000"
              a4 @?= kNativeTokenContractAddress
              d4 @?= DeployedContractHash {hash = tokenHash, contract_size = 0, contract_type = ContractType'kNative}
              c5 @?= wallet
              sha256Xdr c5 @?= nativeDefaultWalletHash.hash
          other -> assertFailure ("unexpected prerequisites: " ++ show (length other))
    , testCase "mock contracts carry no blob" $
        makeDeployedContractHash (Contract'kMockTest 7)
          @?= DeployedContractHash
            { hash = sha256Xdr (Contract'kMockTest 7)
            , contract_size = 0
            , contract_type = ContractType'kMockTest
            }
    ]

--------------------------------------------------------------------------------
-- The builder

builderTests :: TestTree
builderTests =
  testGroup
    "configuration builder"
    [ testCase "defaults to the native wallet" $
        fixedGenesis.default_wallet @?= nativeDefaultWalletHash
    , testCase "takes a wallet override" $ do
        let other = set @"hash" (BS.replicate 32 0xe7) nativeDefaultWalletHash
        (buildGenesisConfiguration networkHash Cost.defaultCostModel rootContract stockNetworkConfig (Just other)).default_wallet
          @?= other
    , testCase "carries the cost model and network config through" $ do
        fixedGenesis.storage_cost_model @?= Cost.toXdr Cost.defaultCostModel
        fixedGenesis.network_config @?= stockNetworkConfig
        fixedGenesis.network_hash @?= networkHash
    , testCase "the root contract must be a non-empty RV32 blob" $ do
        panics (buildGenesisConfiguration networkHash Cost.defaultCostModel (Contract'kMockTest 1) stockNetworkConfig Nothing)
        panics
          ( buildGenesisConfiguration
              networkHash
              Cost.defaultCostModel
              (Contract'kRv32 ContractBlob {data_ = BS.empty})
              stockNetworkConfig
              Nothing
          )
    ]

--------------------------------------------------------------------------------
-- Loading (genesis_config_validation_test.cc)

-- The consensus value a genesis block proposes for a configuration: built to
-- match, so any rejection comes from a check past the canonicity and hash
-- gates.
matchingValue :: GenesisConfiguration -> ConsensusValue
matchingValue genesis =
  set
    @"proposal_header"
    ( set @"config_hash" (computeGenesisConfigHash genesis) $
        set @"network_hash" genesis.network_hash $
          set @"block_height" 0 zero.proposal_header
    )
    zero
  where
    zero = zeroConsensusValue

zeroConsensusValue :: ConsensusValue
zeroConsensusValue = case decodePrefix (BS.replicate 4096 0) of
  Right (v, _) -> v
  Left e -> error (show e)

-- Why a genesis built from this configuration (with an optional wallet
-- override) is refused, if it is.
load :: NetworkConfig -> Maybe DeployedContractHash -> Maybe String
load config wallet = genesisLoadRejection genesis (matchingValue genesis)
  where
    genesis = buildGenesisConfiguration (BS.replicate 32 0) Cost.defaultCostModel rootContract config wallet

loadWith :: [(ConfigParamID, Word64)] -> Maybe String
loadWith settings = load (foldl (\c (i, v) -> Params.setParam c i v) stockNetworkConfig settings) Nothing

-- State a value by assigning the arm directly, as the C++ tests do for
-- values the named setters would refuse.
stateDirectly :: NetworkConfig -> ConfigParamID -> Word64 -> NetworkConfig
stateDirectly (NetworkConfig'0 c) i v =
  NetworkConfig'0 NetworkConfigV0 {params = c.params V.// [(fromIntegral (discToInteger i), Params.makeParam i v)]}

accepted, refused :: Maybe String -> Assertion
accepted r = assertBool ("unexpectedly refused: " ++ show r) (isNothing r)
refused r = assertBool "unexpectedly accepted" (isJust r)

refusedBecause :: String -> Maybe String -> Assertion
refusedBecause needle = \case
  Just why -> assertBool ("refused for another reason: " ++ why) (needle `isInfixOf` why)
  Nothing -> assertFailure "unexpectedly accepted"

loadTests :: TestTree
loadTests =
  testGroup
    "load validation"
    [ testCase "the stock configuration loads" $ accepted (load stockNetworkConfig Nothing)
    , testCase "a non-canonical parameter list is refused before it is hashed" $ do
        let genesis = set @"network_config" gapped fixedGenesis
        genesisLoadRejection genesis zeroConsensusValue
          @?= Just "genesis network config parameters are not the gapless prefix 0, 1, 2, ... of the parameter ids"
    , testCase "height, network hash and config hash must match" $ do
        let good = matchingValue fixedGenesis
            header f = set @"proposal_header" (f good.proposal_header) good
            why = Just "invalid genesis height, network hash, or config hash"
        genesisLoadRejection fixedGenesis good @?= Nothing
        genesisLoadRejection fixedGenesis (header (set @"block_height" 1)) @?= why
        genesisLoadRejection fixedGenesis (header (set @"block_height" (-1))) @?= why
        genesisLoadRejection fixedGenesis (header (set @"network_hash" (BS.replicate 32 9))) @?= why
        genesisLoadRejection fixedGenesis (header (set @"config_hash" (BS.replicate 32 9))) @?= why
    , -- The ceiling itself is admissible: it is the largest bytestring the
      -- wire format carries.
      testCase "accepts a bytestring limit at the ceiling" $
        accepted (loadWith [(ConfigParamID'kConfigParamMaxBytestringLen, kBytestringCeilingLen)])
    , testCase "rejects a bytestring limit above the ceiling" $
        loadWith [(ConfigParamID'kConfigParamMaxBytestringLen, kBytestringCeilingLen + 1)]
          @?= Just "genesis max_bytestring_len 65001 exceeds the protocol ceiling of 65000"
    , testCase "bounds the subtransaction output limit by the link" $ do
        refusedBecause
          "max_subtransaction_output_bytes 2147483648 exceeds the 2147483647"
          (loadWith [(ConfigParamID'kConfigParamMaxSubtransactionOutputBytes, kBulkRpcMaxMessageSize + 1)])
        accepted (loadWith [(ConfigParamID'kConfigParamMaxSubtransactionOutputBytes, kBulkRpcMaxMessageSize)])
    , testCase "bounds the contract size limit by the ceiling" $ do
        loadWith (contractLimits (kContractSizeCeilingBytes + 1) 1)
          @?= Just "genesis max_contract_size_bytes 1900001 exceeds the 1900000 this build can store and a transaction can carry"
        let stockCount = fromIntegral (Params.maxNewContractsPerTx Params.defaultParams)
        accepted (loadWith (contractLimits kContractSizeCeilingBytes stockCount))
    , -- The commit-batch bound is on what a transaction can realize, not the
      -- product of the two maxima, so a count at the ceiling still loads.
      testCase "the commit batch is not the product of the maxima" $ do
        let productFits = (kExecToDbMessageCap - batchOverhead) `div` kMaxSerializedContractBytes
        assertBool "at least one" (productFits >= 1)
        accepted (loadWith (contractLimits kContractSizeCeilingBytes (productFits + 1)))
    , -- Past the count whose per-row slack alone overflows the message, the
      -- pair is refused whatever the size, and one fewer is admitted.
      testCase "the commit batch is bounded by what a transaction carries" $ do
        let slackFits = (kExecToDbMessageCap - batchOverhead - kContractSizeCeilingBytes) `div` kSerializedContractEnvelopeBytes
        assertBool "more than one" (slackFits > 1)
        refusedBecause "commit batch" (loadWith (contractLimits kContractSizeCeilingBytes (slackFits + 1)))
        refusedBecause "commit batch" (loadWith (contractLimits 1024 (slackFits + 1)))
        accepted (loadWith (contractLimits kContractSizeCeilingBytes slackFits))
    , testCase "bounds the savepoint depth by the executor ceiling" $ do
        loadWith [(ConfigParamID'kConfigParamMaxSavepointDepth, kSavepointDepthCeiling + 1)]
          @?= Just "genesis max_savepoint_depth 1025 exceeds the 1024 this build's executor stacks sustain"
        accepted (loadWith [(ConfigParamID'kConfigParamMaxSavepointDepth, kSavepointDepthCeiling)])
    , -- Root commits need one savepoint even when child TryInvokes are
      -- disabled.
      testCase "requires a savepoint for root commits" $ do
        loadWith [(ConfigParamID'kConfigParamMaxSavepointDepth, 0)]
          @?= Just "genesis max_savepoint_depth must be at least 1 for root commits"
        accepted (loadWith [(ConfigParamID'kConfigParamMaxSavepointDepth, 1)])
    , testCase "bounds the RV32 limits by the VM ceilings" $ do
        refusedBecause "VM translates" (loadWith [(ConfigParamID'kConfigParamMaxRv32CodeBytes, kRv32CodeCeilingBytes + 1)])
        refusedBecause "VM provisions" (loadWith [(ConfigParamID'kConfigParamMaxRv32MemoryBytes, kRv32MemoryCeilingBytes + 1)])
        accepted (loadWith [(ConfigParamID'kConfigParamMaxRv32MemoryBytes, kRv32MemoryCeilingBytes)])
        accepted (loadWith [(ConfigParamID'kConfigParamMaxRv32CodeBytes, kRv32CodeCeilingBytes)])
    , -- The admitted versions must be a range within the formats this build
      -- reads.
      testCase "bounds the RV32 artifact versions by the VM formats" $ do
        let oldest = kMinRv32ArtifactVersion
            newest = kMaxRv32ArtifactVersion
            versions lo hi =
              loadWith
                [ (ConfigParamID'kConfigParamMinRv32ArtifactVersion, lo)
                , (ConfigParamID'kConfigParamMaxRv32ArtifactVersion, hi)
                ]
        assertBool "a range" (oldest < newest)
        refusedBecause "not one this build can serve" (versions (oldest - 1) newest)
        refusedBecause "not one this build can serve" (versions oldest (newest + 1))
        refusedBecause "not one this build can serve" (versions newest oldest)
        accepted (versions newest newest)
    , -- The admitted syscall API minors must be a range within what this
      -- build implements.
      testCase "bounds the syscall API minors by the build" $ do
        let newest = kSyscallApiMinor
            minors lo hi =
              load
                ( stateDirectly
                    (stateDirectly stockNetworkConfig ConfigParamID'kConfigParamMinSyscallApiMinor lo)
                    ConfigParamID'kConfigParamMaxSyscallApiMinor
                    hi
                )
                Nothing
        assertBool "implements some minor" (newest > 0)
        refused (minors 0 (newest + 1))
        refused (minors newest (newest - 1))
        accepted (minors newest newest)
    , testCase "accepts only the oldest RV32 artifact version" $
        accepted (loadWith [(ConfigParamID'kConfigParamMaxRv32ArtifactVersion, kMinRv32ArtifactVersion)])
    , testCase "accepts the stock default wallet" $
        accepted (load stockNetworkConfig (Just nativeDefaultWalletHash))
    , -- A chain may fund its accounts with its own wallet artifact and name
      -- that as its default; the ceremony attaches the code at height 1, so
      -- its row is not required at height 0.
      testCase "accepts a default wallet the ceremony deploys" $
        accepted (load stockNetworkConfig (Just (set @"hash" (BS.replicate 32 0xe7) nativeDefaultWalletHash)))
    ]
  where
    batchOverhead = 1024 :: Word64
    contractLimits size count =
      [ (ConfigParamID'kConfigParamMaxContractSizeBytes, size)
      , (ConfigParamID'kConfigParamMaxNewContractsPerTx, count)
      ]
