-- | The lock for a new contract code row (@item_lock/new_contract_lock.h@):
-- transactions creating the same code in one block must create the same
-- contract.
module Hogdb.ItemLock.NewContract
  ( NewContractLock
  , newNewContractLock
  , tryAtomicChangeLock
  , commitChange
  , stageCommittedChanges
  ) where

import Control.Monad (forM_)
import Hogd.Base.Int128
import Hogd.Protocol
import Hogdb.ChangeSet (Writer)
import Hogdb.ChangeSet qualified as ChangeSet
import Hogdb.ItemChange
import Hogdb.ItemLock.Context
import Hogdb.Status
import Hogdb.Store (contractCodeItems)
import Hogdb.Types (contractCodeHash)

newtype NewContractLock = NewContractLock Contract

newNewContractLock :: Contract -> NewContractLock
newNewContractLock = NewContractLock

-- | Creating code costs nothing: storage is paid on deployment.
tryAtomicChangeLock :: NewContractLock -> Maybe NewContractData -> Maybe NewContractData -> LockContext -> IO (HogDbStatus Int128)
tryAtomicChangeLock (NewContractLock held) _before after ctx = case after of
  Just a | newContract a /= held -> conflict ctx DbConflictCode'ValueMismatch
  _ -> pure (Right 0)

commitChange :: Int128
commitChange = 0

-- | Large code is staged as several chunk rows, small code as one; see
-- 'contractCodeItems'.
stageCommittedChanges :: NewContractLock -> LockContext -> Writer -> IO (HogDbStatus ())
stageCommittedChanges (NewContractLock held) ctx w = do
  forM_ (contractCodeItems (contractCodeHash ctx.key) (encode held)) $ \(k, ty, v) ->
    ChangeSet.put w k ty v
  pure (Right ())
