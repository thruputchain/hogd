-- | The lock for an address's deployed-contract row
-- (@item_lock/new_deployment_lock.h@): transactions deploying to the same
-- address in one block must deploy the same contract.
module Hogdb.ItemLock.NewDeployment
  ( NewDeploymentLock
  , newNewDeploymentLock
  , tryAtomicChangeLock
  , commitChange
  , stageCommittedChanges
  ) where

import Hogd.Base.Int128
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.ChangeSet (Writer)
import Hogdb.ChangeSet qualified as ChangeSet
import Hogdb.ItemChange
import Hogdb.ItemLock.Context
import Hogdb.Status
import Hogdb.StorageCost qualified as Cost
import Hogdb.Store (Prefix (..), makeAddressKey)
import Hogdb.Types

newtype NewDeploymentLock = NewDeploymentLock DeployedContractHash

newNewDeploymentLock :: DeployedContractHash -> NewDeploymentLock
newNewDeploymentLock = NewDeploymentLock

tryAtomicChangeLock :: NewDeploymentLock -> Maybe DeployedContractData -> Maybe DeployedContractData -> LockContext -> IO (HogDbStatus Int128)
tryAtomicChangeLock (NewDeploymentLock held) _before after ctx = case after of
  Just a | deployedContractHash a /= held -> conflict ctx DbConflictCode'ValueMismatch
  _ -> pure (Right (Cost.deploymentCost ctx.costModel held))

commitChange :: NewDeploymentLock -> Bool -> Int128 -> LockContext -> Int128
commitChange (NewDeploymentLock held) didFinalize snapshotCost ctx
  | didFinalize = Cost.deploymentCost ctx.costModel held - snapshotCost
  | otherwise = 0

stageCommittedChanges :: NewDeploymentLock -> LockContext -> Writer -> IO (HogDbStatus ())
stageCommittedChanges (NewDeploymentLock held) ctx w = do
  check (isAddressMetadata ctx.key) "a NewDeploymentLock guards an address metadata key"
  ChangeSet.put w (makeAddressKey (itemKeyAddress ctx.key) PrefixAddressMetadata) 0 (encode held)
  pure (Right ())
