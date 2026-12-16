-- | What storing each kind of item costs, in native-token base units
-- (@hogd/storage_cost@).  The parameters come from the chain's genesis; the
-- formulas are part of the blockchain model.
module Hogdb.StorageCost
  ( StorageCostModel (..)
  , fromXdr
  , toXdr
  , defaultCostModel
  , testCostModel
  , bytestringCost
  , nnintCost
  , retrocausalQueueCost
  , replayCacheCost
  , deploymentCost
  , authDataCost
  , balanceCost
  ) where

import Data.Word (Word32, Word64)
import Hogd.Base.Int128
import Hogd.Base.Panic
import Hogd.Protocol

data StorageCostModel = StorageCostModel
  { baseItemCost :: !Word64
  , bytestringCostPerByte :: !Word32
  , baseContractDeploymentCost :: !Word64
  , contractDeploymentCostPerByte :: !Word64
  , authPerKeyCost :: !Word64
  , rcqCostPerEntry :: !Word64
  , replayCacheCostPerEntry :: !Word64
  , balanceCostValue :: !Word64
  }
  deriving (Eq, Show)

fromXdr :: StorageCostModelXdr -> StorageCostModel
fromXdr m =
  StorageCostModel
    { baseItemCost = m.base_data_item_cost
    , bytestringCostPerByte = m.bytestring_cost_per_byte
    , baseContractDeploymentCost = m.base_contract_deployment_cost
    , contractDeploymentCostPerByte = m.contract_deployment_cost_per_byte
    , authPerKeyCost = m.auth_per_key_cost
    , rcqCostPerEntry = m.rcq_cost_per_entry
    , replayCacheCostPerEntry = m.replay_cache_cost_per_entry
    , balanceCostValue = m.balance_cost
    }

toXdr :: StorageCostModel -> StorageCostModelXdr
toXdr m =
  StorageCostModelXdr
    { ext = ExtensionPoint'0
    , base_data_item_cost = m.baseItemCost
    , bytestring_cost_per_byte = m.bytestringCostPerByte
    , base_contract_deployment_cost = m.baseContractDeploymentCost
    , contract_deployment_cost_per_byte = m.contractDeploymentCostPerByte
    , auth_per_key_cost = m.authPerKeyCost
    , rcq_cost_per_entry = m.rcqCostPerEntry
    , replay_cache_cost_per_entry = m.replayCacheCostPerEntry
    , balance_cost = m.balanceCostValue
    }

defaultCostModel :: StorageCostModel
defaultCostModel =
  StorageCostModel
    { baseItemCost = 12000
    , bytestringCostPerByte = 10
    , baseContractDeploymentCost = 12000
    , contractDeploymentCostPerByte = 10
    , authPerKeyCost = 1111
    , rcqCostPerEntry = 8
    , replayCacheCostPerEntry = 7
    , balanceCostValue = 1234
    }

-- | A model from the five parameters tests vary, as the C++ test
-- constructor builds it: deployment costs the base item cost plus one unit
-- per byte, and a key costs one unit.
testCostModel :: Word64 -> Word32 -> Word64 -> Word64 -> Word64 -> StorageCostModel
testCostModel base perByte rcq replay balance =
  StorageCostModel
    { baseItemCost = base
    , bytestringCostPerByte = perByte
    , baseContractDeploymentCost = base
    , contractDeploymentCostPerByte = 1
    , authPerKeyCost = 1
    , rcqCostPerEntry = rcq
    , replayCacheCostPerEntry = replay
    , balanceCostValue = balance
    }

bytestringCost :: StorageCostModel -> Int -> Int128
bytestringCost m len = fromIntegral m.baseItemCost + fromIntegral len * fromIntegral m.bytestringCostPerByte

nnintCost :: StorageCostModel -> Int128
nnintCost m = fromIntegral m.baseItemCost

-- | Zero for an empty queue; otherwise the base cost plus a cost per entry.
retrocausalQueueCost :: StorageCostModel -> Integer -> Int128
retrocausalQueueCost m entries
  | entries == 0 = 0
  | otherwise = fromIntegral m.baseItemCost + fromInteger entries * fromIntegral m.rcqCostPerEntry

replayCacheCost :: StorageCostModel -> Integer -> Int128
replayCacheCost m entries = fromIntegral m.baseItemCost + fromInteger entries * fromIntegral m.replayCacheCostPerEntry

-- | Native and mock contracts carry no deployable blob, so deploying one is
-- free; an RV32 contract is priced by its size.
deploymentCost :: StorageCostModel -> DeployedContractHash -> Int128
deploymentCost m h = case h.contract_type of
  ContractType'kNative -> 0
  ContractType'kMockTest -> 0
  ContractType'kRv32 ->
    fromIntegral m.baseContractDeploymentCost
      + fromIntegral h.contract_size * fromIntegral m.contractDeploymentCostPerByte
  other -> panic ("Unrecoverable; Invalid contract type: " ++ show other)

authDataCost :: StorageCostModel -> Int -> Int128
authDataCost m keys = fromIntegral m.baseItemCost + fromIntegral keys * fromIntegral m.authPerKeyCost

balanceCost :: StorageCostModel -> Int128
balanceCost m = fromIntegral m.balanceCostValue
