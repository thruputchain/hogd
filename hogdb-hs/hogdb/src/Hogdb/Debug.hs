-- | The checks the C++ compiles into debug builds only.
--
-- The C++ decides at compile time (@is_debug_build()@); here it is a process
-- switch, off by default, so one binary can run either way: @hog-db@ turns it
-- on with @HOGDB_DEBUG_CHECKS=1@, and the test suite turns it on always.
module Hogdb.Debug
  ( debugChecks
  , setDebugChecks
  ) where

import Data.IORef
import System.IO.Unsafe (unsafePerformIO)

{-# NOINLINE debugRef #-}
debugRef :: IORef Bool
debugRef = unsafePerformIO (newIORef False)

debugChecks :: IO Bool
debugChecks = readIORef debugRef

setDebugChecks :: Bool -> IO ()
setDebugChecks = writeIORef debugRef
