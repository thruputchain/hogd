-- | Reading the parameters a chain's configuration states
-- (@hogd/base/network_config_params.h@).
--
-- A 'NetworkConfig' is a list of stated parameters whose ids run 0, 1, 2, ...
-- with no gaps ("canonical": the list is hashed as written, so one form per
-- configuration means one hash per configuration).  A parameter past the end
-- of the list takes its default.  The defaults are consensus-critical:
-- changing one changes the rules for every configuration that omits it.
module Hogdb.NetworkConfigParams
  ( NetworkConfigParams
  , defaultParams
  , fromConfig
  , isCanonical
  , inForce
  , setParam
  , makeParam
  , statedDefaults
  , toNetworkConfig
  , configParamName
  , configParamId
  , configParamValue
  , configParamMinValue
  , configParamMaxValue
  , kHighestConfigParamID
  , unsupportedAdmissionRange
    -- * The parameters hog_db itself reads
  , maxSavepointDepth
  , maxOutboundQueueBlockEntries
  , maxNewContractsPerTx
  , maxBytestringLen
  , maxContractSizeBytes
  ) where

import Data.Maybe (fromMaybe)
import Data.Vector qualified as V
import Hogd.Base.Panic
import Hogd.Protocol

-- | Everything known about one parameter.
data ParamInfo = ParamInfo
  { piId :: ConfigParamID
  , piName :: String
  , piDefault :: Word64
  , piMake :: Word64 -> ConfigParam
  , piRead :: ConfigParam -> Maybe Word64
  , piMin :: Word64
  , piMax :: Word64
  }

u32Max :: Word64
u32Max = fromIntegral (maxBound :: Word32)

-- A parameter carried in an @unsigned int@ arm.
u32 :: ConfigParamID -> String -> Word64 -> (Word32 -> ConfigParam) -> (ConfigParam -> Maybe Word32) -> ParamInfo
u32 i name def mk rd =
  ParamInfo
    { piId = i
    , piName = name
    , piDefault = def
    , piMake = \v ->
        if v > u32Max
          then panic ("CHECK failed: value " ++ show v ++ " of " ++ name ++ " does not fit 32 bits")
          else mk (fromIntegral v)
    , piRead = fmap fromIntegral . rd
    , piMin = 0
    , piMax = u32Max
    }

-- The table, in id order.  Index equals id.
table :: Vector ParamInfo
table =
  V.fromList
    [ u32 ConfigParamID'kConfigParamMaxSHA256Buffers "max_sha256_buffers" 32 ConfigParam'kConfigParamMaxSHA256Buffers (\case ConfigParam'kConfigParamMaxSHA256Buffers v -> Just v; _ -> Nothing)
    , u32 ConfigParamID'kConfigParamMaxCrossInvokeDepth "max_cross_invoke_depth" 16 ConfigParam'kConfigParamMaxCrossInvokeDepth (\case ConfigParam'kConfigParamMaxCrossInvokeDepth v -> Just v; _ -> Nothing)
    , -- Not permissive: a chain predating the parameter would otherwise
      -- attach contracts without bound.
      u32 ConfigParamID'kConfigParamMaxNewContractsPerTx "max_new_contracts_per_tx" 4 ConfigParam'kConfigParamMaxNewContractsPerTx (\case ConfigParam'kConfigParamMaxNewContractsPerTx v -> Just v; _ -> Nothing)
    , u32 ConfigParamID'kConfigParamMaxBytestringLen "max_bytestring_len" kDefaultMaxBytestringLen ConfigParam'kConfigParamMaxBytestringLen (\case ConfigParam'kConfigParamMaxBytestringLen v -> Just v; _ -> Nothing)
    , u32 ConfigParamID'kConfigParamMaxContractSizeBytes "max_contract_size_bytes" kDefaultMaxContractSizeBytes ConfigParam'kConfigParamMaxContractSizeBytes (\case ConfigParam'kConfigParamMaxContractSizeBytes v -> Just v; _ -> Nothing)
    , u32 ConfigParamID'kConfigParamMaxSavepointDepth "max_savepoint_depth" kMaxSavepointDepth ConfigParam'kConfigParamMaxSavepointDepth (\case ConfigParam'kConfigParamMaxSavepointDepth v -> Just v; _ -> Nothing)
    , u32 ConfigParamID'kConfigParamMaxSHA256BufferBytes "max_sha256_buffer_bytes" kSHA256BufferMaxSize ConfigParam'kConfigParamMaxSHA256BufferBytes (\case ConfigParam'kConfigParamMaxSHA256BufferBytes v -> Just v; _ -> Nothing)
    , u32 ConfigParamID'kConfigParamMaxAuthTokenDepth "max_auth_token_depth" kAuthTokenMaxDepth ConfigParam'kConfigParamMaxAuthTokenDepth (\case ConfigParam'kConfigParamMaxAuthTokenDepth v -> Just v; _ -> Nothing)
    , u32 ConfigParamID'kConfigParamMaxRv32CodeBytes "max_rv32_code_bytes" kDefaultMaxRv32CodeBytes ConfigParam'kConfigParamMaxRv32CodeBytes (\case ConfigParam'kConfigParamMaxRv32CodeBytes v -> Just v; _ -> Nothing)
    , u32 ConfigParamID'kConfigParamMaxRv32MemoryBytes "max_rv32_memory_bytes" kDefaultMaxRv32MemoryBytes ConfigParam'kConfigParamMaxRv32MemoryBytes (\case ConfigParam'kConfigParamMaxRv32MemoryBytes v -> Just v; _ -> Nothing)
    , u32 ConfigParamID'kConfigParamMaxAuthTokens "max_auth_tokens" 64 ConfigParam'kConfigParamMaxAuthTokens (\case ConfigParam'kConfigParamMaxAuthTokens v -> Just v; _ -> Nothing)
    , -- Matches guest memory, so it bounds a root invocation's calldata
      -- without failing any sub-invoke that runs today.
      u32 ConfigParamID'kConfigParamMaxCalldataLen "max_calldata_len" 65536 ConfigParam'kConfigParamMaxCalldataLen (\case ConfigParam'kConfigParamMaxCalldataLen v -> Just v; _ -> Nothing)
    , -- The value the wire type fixed before the parameter existed.
      u32 ConfigParamID'kConfigParamMaxReturnBufferLen "max_return_buffer_len" 1024 ConfigParam'kConfigParamMaxReturnBufferLen (\case ConfigParam'kConfigParamMaxReturnBufferLen v -> Just v; _ -> Nothing)
    , ParamInfo
        { piId = ConfigParamID'kConfigParamMaxTxGas
        , piName = "max_tx_gas"
        , piDefault = 1000000000
        , piMake = ConfigParam'kConfigParamMaxTxGas
        , piRead = \case ConfigParam'kConfigParamMaxTxGas v -> Just v; _ -> Nothing
        , piMin = 0
        , piMax = maxBound
        }
    , (u32 ConfigParamID'kConfigParamMinRv32ArtifactVersion "min_rv32_artifact_version" kMinRv32ArtifactVersion ConfigParam'kConfigParamMinRv32ArtifactVersion (\case ConfigParam'kConfigParamMinRv32ArtifactVersion v -> Just v; _ -> Nothing))
        { piMin = kMinRv32ArtifactVersion
        , piMax = kMaxRv32ArtifactVersion
        }
    , (u32 ConfigParamID'kConfigParamMaxRv32ArtifactVersion "max_rv32_artifact_version" kMaxRv32ArtifactVersion ConfigParam'kConfigParamMaxRv32ArtifactVersion (\case ConfigParam'kConfigParamMaxRv32ArtifactVersion v -> Just v; _ -> Nothing))
        { piMin = kMinRv32ArtifactVersion
        , piMax = kMaxRv32ArtifactVersion
        }
    , -- Chains that predate the parameter ran under 16 MiB.
      u32 ConfigParamID'kConfigParamMaxSubtransactionOutputBytes "max_subtransaction_output_bytes" (64 * 1024 * 1024) ConfigParam'kConfigParamMaxSubtransactionOutputBytes (\case ConfigParam'kConfigParamMaxSubtransactionOutputBytes v -> Just v; _ -> Nothing)
    , -- A node admits only syscall API minors it implements.
      (u32 ConfigParamID'kConfigParamMinSyscallApiMinor "min_syscall_api_minor" 0 ConfigParam'kConfigParamMinSyscallApiMinor (\case ConfigParam'kConfigParamMinSyscallApiMinor v -> Just v; _ -> Nothing))
        { piMax = kSyscallApiMinor
        }
    , (u32 ConfigParamID'kConfigParamMaxSyscallApiMinor "max_syscall_api_minor" kSyscallApiMinor ConfigParam'kConfigParamMaxSyscallApiMinor (\case ConfigParam'kConfigParamMaxSyscallApiMinor v -> Just v; _ -> Nothing))
        { piMax = kSyscallApiMinor
        }
    , -- Nothing enforces it yet.
      u32 ConfigParamID'kConfigParamMaxOutboundQueueBlockEntries "max_outbound_queue_block_entries" 256 ConfigParam'kConfigParamMaxOutboundQueueBlockEntries (\case ConfigParam'kConfigParamMaxOutboundQueueBlockEntries v -> Just v; _ -> Nothing)
    ]

-- | The highest parameter id this build knows.
kHighestConfigParamID :: ConfigParamID
kHighestConfigParamID = piId (V.last table)

indexOf :: ConfigParamID -> Int
indexOf (ConfigParamID i) = fromIntegral i

info :: ConfigParamID -> ParamInfo
info i = case table V.!? indexOf i of
  Just p | piId p == i -> p
  _ -> panic ("Unrecoverable; unknown ConfigParamID: " ++ show (discToInteger i))

-- | The wire name of a parameter: @--network-config@, genesis JSON.
configParamName :: ConfigParamID -> String
configParamName = piName . info

-- | The parameter a name names, if any.
configParamId :: String -> Maybe ConfigParamID
configParamId name = piId <$> V.find ((== name) . piName) table

configParamMinValue, configParamMaxValue :: ConfigParamID -> Word64
configParamMinValue = piMin . info
configParamMaxValue = piMax . info

-- | The value a stated parameter carries.
configParamValue :: ConfigParam -> Word64
configParamValue p = fromMaybe (panic "config parameter arm does not match its id") (piRead (info (disc_ConfigParam p)) p)

-- | A 'ConfigParam' stating a value.  A value too wide for the parameter's
-- arm is a bug in the caller.
makeParam :: ConfigParamID -> Word64 -> ConfigParam
makeParam = piMake . info

-- | The parameters in force, flattened: element @i@ is the value of the
-- parameter with id @i@.
newtype NetworkConfigParams = NetworkConfigParams (Vector Word64)
  deriving (Eq, Show)

-- | What an empty parameter list resolves to.
defaultParams :: NetworkConfigParams
defaultParams = NetworkConfigParams (V.map piDefault table)

-- | Whether the ids run 0, 1, 2, ... with no gaps.
isCanonical :: NetworkConfigV0 -> Bool
isCanonical config =
  and (zipWith (\expected p -> discToInteger (disc_ConfigParam p) == expected) [0 ..] (V.toList config.params))

-- | The parameters a configuration puts in force.  The configuration must
-- be canonical; a caller holding untrusted input checks 'isCanonical' first.
fromConfig :: NetworkConfigV0 -> NetworkConfigParams
fromConfig config = NetworkConfigParams (V.imap resolve table)
  where
    resolve i p = case config.params V.!? i of
      Nothing -> piDefault p
      Just stated
        | disc_ConfigParam stated /= piId p ->
            panic ("CHECK failed: network config parameter at index " ++ show i ++ " has id " ++ show (discToInteger (disc_ConfigParam stated)))
        | otherwise ->
            let v = configParamValue stated
             in if piMax p <= u32Max && v > u32Max then panic "CHECK failed: parameter value does not fit 32 bits" else v

inForce :: NetworkConfigParams -> ConfigParamID -> Word64
inForce (NetworkConfigParams vs) i = case vs V.!? indexOf i of
  Just v -> v
  Nothing -> panic ("Unrecoverable; unknown ConfigParamID: " ++ show (discToInteger i))

v0 :: NetworkConfig -> NetworkConfigV0
v0 (NetworkConfig'0 c) = c

-- | State a value for one parameter, rebuilding the list as a canonical
-- prefix that states every lower parameter at its value in force.
setParam :: NetworkConfig -> ConfigParamID -> Word64 -> NetworkConfig
setParam config i value =
  let params = fromConfig (v0 config)
      highest = max (indexOf i) (V.length (v0 config).params - 1)
      stated j =
        let pid = ConfigParamID (fromIntegral (j :: Int) :: Int32)
         in makeParam pid (if pid == i then value else inForce params pid)
   in NetworkConfig'0 NetworkConfigV0 {params = V.generate (highest + 1) stated}

-- | A complete reading of the values execution uses, defaults included.
toNetworkConfig :: NetworkConfigParams -> NetworkConfig
toNetworkConfig params =
  NetworkConfig'0 NetworkConfigV0 {params = V.map (\p -> piMake p (inForce params (piId p))) table}

-- | A canonical configuration stating every known parameter at its default.
statedDefaults :: NetworkConfig
statedDefaults = toNetworkConfig defaultParams

-- | Why this build cannot serve a chain with these parameters, if it
-- cannot: a configuration admitting an artifact format this build does not
-- read, or a syscall API minor it does not implement, would have this node
-- refuse or mis-run a contract its peers attach.
unsupportedAdmissionRange :: NetworkConfigParams -> Maybe String
unsupportedAdmissionRange params
  | oldestFormat > newestFormat =
      Just ("min_rv32_artifact_version " ++ show oldestFormat ++ " exceeds max_rv32_artifact_version " ++ show newestFormat)
  | oldestFormat < kMinRv32ArtifactVersion =
      Just
        ( "min_rv32_artifact_version "
            ++ show oldestFormat
            ++ " admits an RV32 artifact format older than "
            ++ show (kMinRv32ArtifactVersion :: Word32)
            ++ ", the oldest this build reads"
        )
  | newestFormat > kMaxRv32ArtifactVersion =
      Just
        ( "max_rv32_artifact_version "
            ++ show newestFormat
            ++ " admits an RV32 artifact format newer than "
            ++ show (kMaxRv32ArtifactVersion :: Word32)
            ++ ", the newest this build reads; run a build that reads format "
            ++ show newestFormat
        )
  | oldestMinor > newestMinor =
      Just ("min_syscall_api_minor " ++ show oldestMinor ++ " exceeds max_syscall_api_minor " ++ show newestMinor)
  | newestMinor > kSyscallApiMinor =
      Just
        ( "max_syscall_api_minor "
            ++ show newestMinor
            ++ " admits syscall API "
            ++ version newestMinor
            ++ ", newer than the "
            ++ version (kSyscallApiMinor :: Word64)
            ++ " this build implements; run a build that implements it"
        )
  | otherwise = Nothing
  where
    oldestFormat = inForce params ConfigParamID'kConfigParamMinRv32ArtifactVersion
    newestFormat = inForce params ConfigParamID'kConfigParamMaxRv32ArtifactVersion
    oldestMinor = inForce params ConfigParamID'kConfigParamMinSyscallApiMinor
    newestMinor = inForce params ConfigParamID'kConfigParamMaxSyscallApiMinor
    version minor = show (kSyscallApiMajor :: Word32) ++ "." ++ show minor

maxSavepointDepth, maxNewContractsPerTx, maxBytestringLen, maxContractSizeBytes, maxOutboundQueueBlockEntries :: NetworkConfigParams -> Word32
maxSavepointDepth p = fromIntegral (inForce p ConfigParamID'kConfigParamMaxSavepointDepth)
maxNewContractsPerTx p = fromIntegral (inForce p ConfigParamID'kConfigParamMaxNewContractsPerTx)
maxBytestringLen p = fromIntegral (inForce p ConfigParamID'kConfigParamMaxBytestringLen)
maxContractSizeBytes p = fromIntegral (inForce p ConfigParamID'kConfigParamMaxContractSizeBytes)
maxOutboundQueueBlockEntries p = fromIntegral (inForce p ConfigParamID'kConfigParamMaxOutboundQueueBlockEntries)
