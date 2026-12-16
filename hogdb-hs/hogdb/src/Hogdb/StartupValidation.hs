-- | Gating a recovered database before it serves anything
-- (@hog_db/startup_validation.h@).
module Hogdb.StartupValidation
  ( tipIsServable
  ) where

import Hogd.Base.Log
import Hogd.Protocol
import Hogdb.Dao
import Hogdb.Genesis
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.StorageCost (StorageCostModel)

-- An XDR enum as the C++ logs it: its tag, or the type and number.
showContractType :: ContractType -> String
showContractType t = case t of
  ContractType'kNative -> "kNative"
  ContractType'kMockTest -> "kMockTest"
  ContractType'kRv32 -> "kRv32"
  _ -> "ContractType#" ++ show (discToInteger t)

-- | Whether a recovered tip may be served, logging what failed if not.
--
-- The tip row and the cost model row are global metadata, outside the
-- consensus state hash, so re-deriving the config hash here is the only
-- thing that binds the configuration a node executes under to what
-- consensus agreed.  The rest reapplies, to a row a rewrite could have
-- altered consistently, the bounds genesis load enforces.
tipIsServable :: Dao -> DbTip -> StorageCostModel -> IO Bool
tipIsServable dao tip costModel
  -- The -1 pre-genesis sentinel is only synthesized for a database with no
  -- persisted tip.  Accepting it here would reopen the genesis admission
  -- path.
  | height < 0 = refuse "recovered tip has a negative committed block height"
  -- The successor height must stay representable.  A live chain never
  -- reaches this height, so it only appears on a tampered tip.
  | height == maxBound = refuse "recovered tip is at the maximum committed block height"
  -- Ahead of the config hash, which treats a non-canonical list as a bug.
  | not (configHashable tip.network_config) =
      refuse "tip network config is not a gapless prefix of parameter ids"
  | computeConfigHash (makeConfigHashPreimage costModel tip.network_config tip.default_wallet)
      /= tip.value.proposal_header.config_hash =
      refuse "tip configuration does not hash to its committed config hash"
  -- Every root commit pushes a savepoint, so a recovered zero would fail the
  -- first root push.
  | savepointDepth == 0 =
      refuse "recovered tip max_savepoint_depth must be at least 1 for root commits"
  | savepointDepth > kSavepointDepthCeiling =
      refuse
        ( "recovered tip max_savepoint_depth "
            ++ show savepointDepth
            ++ " exceeds the "
            ++ show (kSavepointDepthCeiling :: Word32)
            ++ " this build's executor stacks sustain"
        )
  -- Genesis load refuses these ranges, but a tip may come from a chain a
  -- newer build created, or from a rewritten row.  Serving it would have
  -- this node attach contracts it cannot read or run, or refuse ones its
  -- peers attach.
  | Just unsupported <- Params.unsupportedAdmissionRange params =
      refuse ("recovered tip network config is not one this build can serve: " ++ unsupported)
  -- A tampered type can pass the config hash check; the mock type is
  -- test-only and never a real default wallet.
  | walletType /= ContractType'kNative && walletType /= ContractType'kRv32 = do
      logError ("tip default wallet has an unregistered contract type " ++ showContractType walletType)
      pure False
  -- Height 0 is exempt: a chain may name a wallet its genesis ceremony
  -- deploys in the height-1 block.
  | height > 0 =
      readContractCode dao tip.default_wallet.hash >>= \case
        Left _ -> refuse "no contract stored for the tip's default wallet"
        -- A rewrite can keep the code hash while changing the claimed type,
        -- so bind the type to the decoded row.
        Right code -> case decode code of
          Left (XdrError e) ->
            refuse ("tip default wallet code row does not decode as a contract: " ++ e)
          Right (contract :: Contract)
            | disc_Contract contract /= walletType ->
                refuse
                  ( "tip default wallet code type "
                      ++ showContractType (disc_Contract contract)
                      ++ " does not match claimed type "
                      ++ showContractType walletType
                  )
            | otherwise -> pure True
  | otherwise = pure True
  where
    height = tip.value.proposal_header.block_height
    NetworkConfig'0 stated = tip.network_config
    -- Only reached once the list is known to be canonical.
    params = Params.fromConfig stated
    savepointDepth = Params.maxSavepointDepth params
    walletType = tip.default_wallet.contract_type
    refuse why = critical why >> pure False
