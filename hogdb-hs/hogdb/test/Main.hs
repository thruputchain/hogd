-- | The hogdb test suite.  Each module under @Test@ exports a tree named
-- @tests@; register it here.
module Main (main) where

import Hogd.Base.Log (LogFormat (..), LogLevel (..), logInit)
import Hogd.Base.Panic (PanicMode (..), setPanicMode)
import Hogdb.Debug (setDebugChecks)
import Test.AuthSubscription qualified
import Test.BackgroundCommit qualified
import Test.BlockReplay qualified
import Test.DbTipServing qualified
import Test.Genesis qualified
import Test.GenesisConfigValidation qualified
import Test.HogDb.AuthAndTypeChange qualified
import Test.HogDb.Balance1 qualified
import Test.HogDb.BalanceSync qualified
import Test.HogDb.ConflictReasons qualified
import Test.HogDb.Dao1 qualified
import Test.HogDb.DaoSnapshot qualified
import Test.HogDb.Hash1 qualified
import Test.HogDb.InvokeTxLifetime qualified
import Test.HogDb.Rcq1 qualified
import Test.HogDb.Rcq2 qualified
import Test.HogDb.ReplayCache1 qualified
import Test.HogDb.ReplayCacheGc qualified
import Test.HogDb.StaleBlocks qualified
import Test.Invariant qualified
import Test.ItemChange qualified
import Test.ItemLock qualified
import Test.ItemLock.Auth qualified
import Test.ItemLock.Balance qualified
import Test.ItemLock.Bytestring qualified
import Test.ItemLock.NNInt128 qualified
import Test.ItemLock.Outbox qualified
import Test.ItemLock.ReplayCache qualified
import Test.ItemLock.RetrocausalQueue qualified
import Test.NativeTokenAgeReconciliation qualified
import Test.PermanentExclusiveNarrow qualified
import Test.RecoverToHeight qualified
import Test.Recovery qualified
import Test.Rpc.Exec qualified
import Test.Rpc.Gateway qualified
import Test.RpcContextLifetime qualified
import Test.StartupValidation qualified
import Test.StorageCostAccounting qualified
import Test.Tasty

main :: IO ()
main = do
  -- A failed CHECK is observed as an exception rather than ending the run,
  -- and the checks the C++ compiles into debug builds are on.
  setPanicMode ThrowOnPanic
  setDebugChecks True
  -- The refusals under test log at error and critical severity by design.
  logInit Critical ConsoleFormat
  defaultMain $
    testGroup
      "hogdb"
      [ Test.Genesis.tests
      , Test.Invariant.tests
      , Test.ItemChange.tests
      , Test.ItemLock.tests
      , Test.ItemLock.Auth.tests
      , Test.ItemLock.Balance.tests
      , Test.ItemLock.Bytestring.tests
      , Test.ItemLock.NNInt128.tests
      , Test.ItemLock.Outbox.tests
      , Test.ItemLock.ReplayCache.tests
      , Test.ItemLock.RetrocausalQueue.tests
      , Test.NativeTokenAgeReconciliation.tests
      , Test.RecoverToHeight.tests
      , Test.StartupValidation.tests
      , Test.HogDb.Dao1.tests
      , Test.HogDb.ReplayCache1.tests
      , Test.HogDb.Balance1.tests
      , Test.HogDb.Hash1.tests
      , Test.HogDb.Rcq1.tests
      , Test.HogDb.Rcq2.tests
      , Test.HogDb.ReplayCacheGc.tests
      , Test.HogDb.BalanceSync.tests
      , Test.HogDb.AuthAndTypeChange.tests
      , Test.HogDb.InvokeTxLifetime.tests
      , Test.HogDb.DaoSnapshot.tests
      , Test.HogDb.ConflictReasons.tests
      , Test.HogDb.StaleBlocks.tests
      , Test.Rpc.Exec.tests
      , Test.Rpc.Gateway.tests
      , Test.DbTipServing.tests
      , Test.RpcContextLifetime.tests
      , Test.BackgroundCommit.tests
      , Test.AuthSubscription.tests
      , Test.Recovery.tests
      , Test.StorageCostAccounting.tests
      , Test.BlockReplay.tests
      , Test.PermanentExclusiveNarrow.tests
      , Test.GenesisConfigValidation.tests
      ]
