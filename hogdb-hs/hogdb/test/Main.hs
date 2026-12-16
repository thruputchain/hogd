-- | The hogdb test suite.  Each module under @Test@ exports a tree named
-- @tests@; register it here.
module Main (main) where

import Hogd.Base.Log (LogFormat (..), LogLevel (..), logInit)
import Hogd.Base.Panic (PanicMode (..), setPanicMode)
import Hogdb.Debug (setDebugChecks)
import Test.Genesis qualified
import Test.Invariant qualified
import Test.ItemChange qualified
import Test.ItemLock qualified
import Test.ItemLock.Auth qualified
import Test.ItemLock.Balance qualified
import Test.ItemLock.Bytestring qualified
import Test.ItemLock.NNInt128 qualified
import Test.ItemLock.ReplayCache qualified
import Test.ItemLock.RetrocausalQueue qualified
import Test.NativeTokenAgeReconciliation qualified
import Test.RecoverToHeight qualified
import Test.StartupValidation qualified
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
      , Test.ItemLock.ReplayCache.tests
      , Test.ItemLock.RetrocausalQueue.tests
      , Test.NativeTokenAgeReconciliation.tests
      , Test.RecoverToHeight.tests
      , Test.StartupValidation.tests
      ]
