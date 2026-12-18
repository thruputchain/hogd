-- | What hog_db needs to know about a chain's genesis
-- (@hogd/genesis@, @hogd/hog_mempool/config_hash.h@,
-- @hogd/hog_exec/common/limits.h@): the fixed addresses, the records that
-- must exist before the height-1 ceremony can execute, the config hash a
-- genesis block commits to, and the bounds a genesis configuration has to
-- respect before this build will load it.
--
-- The height-1 ceremony itself (the root contract's @distribute@ calls) is
-- built by whoever proposes it and is not hog_db's business, so the C++
-- @GenesisConfigurationBuilder::try_make_genesis_ceremony_transactions@ has
-- no counterpart here.
module Hogdb.Genesis
  ( -- * Fixed addresses and keys
    genesisContractAddress
  , kNullContractAddress
  , kNativeTokenContractAddress
  , kGenesisRootContractAddress
  , kNativeTokenTotalSupplyKey
  , kGenesisBlockID
  , kGenesisBlockHeight
    -- * Limits this build enforces
  , kMaxBytesTransaction
  , kContractSizeCeilingBytes
  , kSerializedContractEnvelopeBytes
  , serializedContractBound
  , kMaxSerializedContractBytes
  , kExecToDbMessageCap
  , kBulkRpcMaxMessageSize
  , kSavepointDepthCeiling
  , kRv32CodeCeilingBytes
  , kRv32MemoryCeilingBytes
    -- * Hashing
  , sha256Xdr
  , configHashable
  , makeConfigHashPreimage
  , computeConfigHash
  , computeGenesisConfigHash
    -- * Contracts and deployments
  , makeNativeContract
  , makeDeployedContractHash
  , nativeDefaultWalletHash
  , calculateGenesisDeploymentAddress
  , stockNetworkConfig
  , buildGenesisConfiguration
    -- * Loading
  , GenesisPrerequisite (..)
  , genesisExecutionPrerequisites
  , genesisLoadRejection
  ) where

import Data.Bits (shiftR)
import Data.ByteString qualified as BS
import Data.Vector qualified as V
import Hogd.Base.Panic
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.StorageCost qualified as Cost

--------------------------------------------------------------------------------
-- Fixed addresses

-- | The address a well-known genesis contract lives at: its number,
-- big-endian, in the last four bytes of an otherwise zero address.
genesisContractAddress :: GenesisContractAddresses -> ContractAddress
genesisContractAddress (GenesisContractAddresses n) =
  BS.replicate 28 0 <> BS.pack [fromIntegral (raw `shiftR` s) | s <- [24, 16, 8, 0]]
  where
    raw = fromIntegral n :: Word32

-- | The all-zero address, reserved to mean "no address" (a cleared approval,
-- an unset consumer, mint and burn).  Genesis load rejects deployments here.
kNullContractAddress :: ContractAddress
kNullContractAddress = genesisContractAddress GenesisContractAddresses'kAddressNull

kNativeTokenContractAddress :: ContractAddress
kNativeTokenContractAddress = genesisContractAddress GenesisContractAddresses'kAddressNativeToken

kGenesisRootContractAddress :: ContractAddress
kGenesisRootContractAddress = genesisContractAddress GenesisContractAddresses'kAddressGenesisRoot

-- | The contract-data key, under the native token's address, of the counter
-- of native tokens issued.  Ordinary contracts cannot write storage the
-- native token address owns.
kNativeTokenTotalSupplyKey :: StorageKeyContractData
kNativeTokenTotalSupplyKey = BS.replicate 32 0

-- | The id and height of the block that loading a genesis commits.
kGenesisBlockID :: BlockID
kGenesisBlockID = 0

kGenesisBlockHeight :: BlockHeight
kGenesisBlockHeight = 0

--------------------------------------------------------------------------------
-- Limits
--
-- These restate constants of the C++ tree that are not part of the protocol
-- specifications.  Each names its source; the test suite reads those sources
-- and fails if a value here has drifted from them.

-- | Cap on a transaction body, what a transaction hash commits to
-- (@hogd/hog_exec/common/limits.h@).
kMaxBytesTransaction :: Num a => a
kMaxBytesTransaction = 1900000

-- | Ceiling on the @max_contract_size_bytes@ a genesis may state
-- (@limits.h@).  A transaction body carries its attachments, so nothing
-- larger than a transaction could reach the executor; hog_db stores rows up
-- to this size.
kContractSizeCeilingBytes :: Num a => a
kContractSizeCeilingBytes = kMaxBytesTransaction

-- | Bytes the XDR envelope adds to a blob in a serialized @Contract@ row:
-- union tag 4, opaque length 4, padding up to 3, with slack (@limits.h@).
kSerializedContractEnvelopeBytes :: Num a => a
kSerializedContractEnvelopeBytes = 16

-- | Bound on the serialized @Contract@ row holding a blob of this size.
serializedContractBound :: Num a => a -> a
serializedContractBound blobBytes = blobBytes + kSerializedContractEnvelopeBytes

-- | Bound on the serialized @Contract@ row hog_db accepts from the executor;
-- a larger one is executor misbehaviour (@limits.h@).
kMaxSerializedContractBytes :: Num a => a
kMaxSerializedContractBytes = serializedContractBound kContractSizeCeilingBytes

-- | The budget the executor holds itself to for one message on its link to
-- hog_db (@limits.h@).
kExecToDbMessageCap :: Num a => a
kExecToDbMessageCap = 0x1000000

-- | Message size cap of the internal links that forward bulk database state
-- (@hogd/base/rpc_message_size.h@): the most one ONC RPC record fragment
-- carries, since x23 frames a message as a single fragment.
kBulkRpcMaxMessageSize :: Num a => a
kBulkRpcMaxMessageSize = 0x7fffffff

-- | Ceiling on the @max_savepoint_depth@ a genesis may state (@limits.h@):
-- each open savepoint is a nested VM on one executor thread's stack, and
-- this is the depth those stacks are sized for.
kSavepointDepthCeiling :: Num a => a
kSavepointDepthCeiling = kMaxSavepointDepth

-- | The most code the RV32 VM translates and the most memory it provisions:
-- the ceilings on the corresponding parameters
-- (@hogd/hog_exec/runtime/rv32/program.h@).
kRv32CodeCeilingBytes, kRv32MemoryCeilingBytes :: Num a => a
kRv32CodeCeilingBytes = 4 * 1024 * 1024
kRv32MemoryCeilingBytes = 16 * 1024 * 1024

--------------------------------------------------------------------------------
-- Hashing

-- | SHA-256 of a value's XDR encoding: what the C++ @sha256(value)@ overload
-- computes for every XDR type.
sha256Xdr :: Xdr a => a -> SHA256Hash
sha256Xdr = sha256 . encode

-- | Whether a network configuration may be hashed at all.  Every path that
-- takes one from an untrusted peer checks this first; the hash functions
-- treat a failure as a bug.
configHashable :: NetworkConfig -> Bool
configHashable (NetworkConfig'0 config) = Params.isCanonical config

-- | The preimage of a config hash.  Callers refuse a non-canonical
-- configuration at ingress, so one reaching here is this node being
-- inconsistent rather than untrusted input.
makeConfigHashPreimage :: StorageCostModel -> NetworkConfig -> DeployedContractHash -> ConfigHashPreimage
makeConfigHashPreimage costModel networkConfig defaultWallet =
  checkM (configHashable networkConfig) "config_hashable(network_config)" $
    ConfigHashPreimage
      { storage_cost_model = Cost.toXdr costModel
      , network_config = networkConfig
      , default_wallet = defaultWallet
      }

computeConfigHash :: ConfigHashPreimage -> ConfigHash
computeConfigHash = sha256Xdr

-- | The config hash a chain's genesis block commits to.  It takes the whole
-- configuration, not its parts, so that a consensus-critical field added to
-- the configuration cannot be left out by a caller that was not updated.
computeGenesisConfigHash :: GenesisConfiguration -> ConfigHash
computeGenesisConfigHash genesis =
  checkM (configHashable genesis.network_config) "config_hashable(genesis_configuration.network_config)" $
    computeConfigHash
      ConfigHashPreimage
        { storage_cost_model = genesis.storage_cost_model
        , network_config = genesis.network_config
        , default_wallet = genesis.default_wallet
        }

--------------------------------------------------------------------------------
-- Contracts and deployments

makeNativeContract :: HogexecPrecompiledNativeContracts -> Contract
makeNativeContract = Contract'kNative

-- | The deployment record for a contract: its hash, its type, and its size.
-- Native and mock contracts carry no blob, so their size is zero.
makeDeployedContractHash :: Contract -> DeployedContractHash
makeDeployedContractHash contract = case contract of
  Contract'kNative _ -> sized 0
  Contract'kMockTest _ -> sized 0
  Contract'kRv32 blob -> sized (fromIntegral (BS.length blob.data_))
  where
    sized n =
      DeployedContractHash
        { hash = sha256Xdr contract
        , contract_size = n
        , contract_type = disc_Contract contract
        }

-- | The wallet a root invocation of an address with no deployed contract
-- resolves to, unless the genesis names another.
nativeDefaultWalletHash :: DeployedContractHash
nativeDefaultWalletHash =
  makeDeployedContractHash (makeNativeContract HogexecPrecompiledNativeContracts'kNativeContractDefaultWallet)

-- | The address the genesis root deploys a contract at.
calculateGenesisDeploymentAddress :: SHA256Hash -> SHA256Hash -> ContractAddress
calculateGenesisDeploymentAddress contractHash nonce =
  sha256Xdr
    ContractDeploymentHashPreimage
      { deployer_address = kGenesisRootContractAddress
      , nonce = nonce
      , contract_hash = contractHash
      }

-- | The execution parameters this repository's dev and test chains run
-- under.  Stating every parameter keeps a later change of a default visible
-- in the config hash.
stockNetworkConfig :: NetworkConfig
stockNetworkConfig = Params.statedDefaults

-- | The policy-neutral height-0 configuration: no allocations and no native
-- supply, which the height-1 ceremony creates.  The default wallet is the
-- native one unless overridden.
buildGenesisConfiguration ::
  NetworkHash ->
  StorageCostModel ->
  -- | The root contract: an RV32 contract with a non-empty blob.
  Contract ->
  NetworkConfig ->
  -- | An override of the default wallet.
  Maybe DeployedContractHash ->
  GenesisConfiguration
buildGenesisConfiguration networkHash costModel rootContract networkConfig defaultWallet =
  case rootContract of
    Contract'kRv32 blob
      | not (BS.null blob.data_) ->
          GenesisConfiguration
            { network_hash = networkHash
            , storage_cost_model = Cost.toXdr costModel
            , network_config = networkConfig
            , root_contract = rootContract
            , default_wallet = maybe nativeDefaultWalletHash id defaultWallet
            }
      | otherwise -> panic "CHECK failed: !root_contract.rv32_contract().data.empty()"
    _ -> panic "CHECK failed: root_contract.contract_type() == ContractType::kRv32"

--------------------------------------------------------------------------------
-- Loading

-- | One record genesis load installs.
data GenesisPrerequisite
  = -- | A contract to store under the hash of its XDR encoding.
    GenesisContract Contract
  | -- | A deployment: the contract an address runs.
    GenesisDeployment ContractAddress DeployedContractHash
  | -- | An address's auth data.
    GenesisAuthData ContractAddress AddressAuthData
  deriving (Eq, Show)

-- | The records required to execute the height-1 root ceremony, in the order
-- the C++ visits them: the root contract, its deployment and its auth record
-- (which ordinary auth-server verification requires), the native token and
-- its deployment, and the native default wallet's code.  Economic state
-- (supply, balances, replay metadata) is created lazily by ordinary
-- transaction execution.
genesisExecutionPrerequisites :: GenesisConfiguration -> [GenesisPrerequisite]
genesisExecutionPrerequisites config =
  [ GenesisContract root
  , GenesisDeployment kGenesisRootContractAddress (makeDeployedContractHash root)
  , GenesisAuthData kGenesisRootContractAddress rootAuth
  , GenesisContract token
  , GenesisDeployment kNativeTokenContractAddress (makeDeployedContractHash token)
  , GenesisContract wallet
  ]
  where
    root = config.root_contract
    token = makeNativeContract HogexecPrecompiledNativeContracts'kNativeContractNativeToken
    wallet = makeNativeContract HogexecPrecompiledNativeContracts'kNativeContractDefaultWallet
    rootAuth =
      AddressAuthData
        { public_keys = V.replicate kMaxSigners Nothing
        , required_weight = 0
        , last_written_height = 0
        }

-- | Why this build refuses to load a genesis configuration with the
-- consensus value proposed for its block, or 'Nothing' if it may be loaded.
-- The text is what the C++ logs for the refusal.
--
-- These are the checks @dbsched_load_genesis_configuration@ makes on its
-- arguments alone, in its order.  (That the database holds no block yet is
-- for the caller to check first.)  The genesis is untrusted, so each of
-- these has to be a rejection here rather than an abort later.
genesisLoadRejection :: GenesisConfiguration -> ConsensusValue -> Maybe String
genesisLoadRejection genesis value
  -- Ahead of the config hash, which treats a non-canonical list as a bug.
  | not (configHashable genesis.network_config) =
      Just "genesis network config parameters are not the gapless prefix 0, 1, 2, ... of the parameter ids"
  | value.proposal_header.block_height /= kGenesisBlockHeight
      || value.proposal_header.network_hash /= genesis.network_hash
      || value.proposal_header.config_hash /= computeGenesisConfigHash genesis =
      Just "invalid genesis height, network hash, or config hash"
  | contractSize > kContractSizeCeilingBytes =
      Just
        ( "genesis max_contract_size_bytes "
            ++ show contractSize
            ++ " exceeds the "
            ++ show (kContractSizeCeilingBytes :: Integer)
            ++ " this build can store and a transaction can carry"
        )
  | batchBytes > kExecToDbMessageCap =
      Just
        ( "genesis max_new_contracts_per_tx "
            ++ show count
            ++ " of max_contract_size_bytes "
            ++ show contractSize
            ++ " needs a "
            ++ show batchBytes
            ++ "-byte commit batch; this build sends at most "
            ++ show (kExecToDbMessageCap :: Integer)
            ++ " in one message"
        )
  | codeBytes > kRv32CodeCeilingBytes =
      Just
        ( "genesis max_rv32_code_bytes "
            ++ show codeBytes
            ++ " exceeds the "
            ++ show (kRv32CodeCeilingBytes :: Integer)
            ++ " this build's VM translates"
        )
  | memoryBytes > kRv32MemoryCeilingBytes =
      Just
        ( "genesis max_rv32_memory_bytes "
            ++ show memoryBytes
            ++ " exceeds the "
            ++ show (kRv32MemoryCeilingBytes :: Integer)
            ++ " this build's VM provisions"
        )
  -- Admitting a format this build cannot read, or a syscall API minor it
  -- does not implement, would let a node on a build that can attach a
  -- contract this one refuses or cannot run.
  | Just unsupported <- Params.unsupportedAdmissionRange params =
      Just ("genesis network config is not one this build can serve: " ++ unsupported)
  -- Every root commit pushes a savepoint, even without child TryInvokes.
  | savepointDepth == 0 =
      Just "genesis max_savepoint_depth must be at least 1 for root commits"
  | savepointDepth > kSavepointDepthCeiling =
      Just
        ( "genesis max_savepoint_depth "
            ++ show savepointDepth
            ++ " exceeds the "
            ++ show (kSavepointDepthCeiling :: Integer)
            ++ " this build's executor stacks sustain"
        )
  -- The ceiling bounds the wire type, so a genesis naming more would let a
  -- contract write a bytestring no peer could carry.
  | bytestringLen > kBytestringCeilingLen =
      Just
        ( "genesis max_bytestring_len "
            ++ show bytestringLen
            ++ " exceeds the protocol ceiling of "
            ++ show (kBytestringCeilingLen :: Integer)
        )
  -- A subtransaction push is one message on the executor's link to hog_db,
  -- so a genesis naming more than the link carries could never be honoured.
  | subtransactionOutput > kBulkRpcMaxMessageSize =
      Just
        ( "genesis max_subtransaction_output_bytes "
            ++ show subtransactionOutput
            ++ " exceeds the "
            ++ show (kBulkRpcMaxMessageSize :: Integer)
            ++ " one executor->HogDb message carries"
        )
  | otherwise = Nothing
  where
    NetworkConfig'0 stated = genesis.network_config
    -- Only reached once the list is known to be canonical.
    params = Params.fromConfig stated
    param = toInteger . Params.inForce params
    contractSize = param ConfigParamID'kConfigParamMaxContractSizeBytes
    count = param ConfigParamID'kConfigParamMaxNewContractsPerTx
    codeBytes = param ConfigParamID'kConfigParamMaxRv32CodeBytes
    memoryBytes = param ConfigParamID'kConfigParamMaxRv32MemoryBytes
    savepointDepth = param ConfigParamID'kConfigParamMaxSavepointDepth
    bytestringLen = param ConfigParamID'kConfigParamMaxBytestringLen
    subtransactionOutput = param ConfigParamID'kConfigParamMaxSubtransactionOutputBytes
    -- The commit batch a transaction can realize is the smaller of the
    -- stated count at the stated size and what one transaction body carries
    -- plus per-row slack; the pair is refused only if that cannot fit one
    -- message.
    batchOverhead = 1024 :: Integer
    statedBatch = count * serializedContractBound contractSize
    carriedBatch = kContractSizeCeilingBytes + count * kSerializedContractEnvelopeBytes
    batchBytes = min statedBatch carriedBatch + batchOverhead
