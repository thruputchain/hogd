-- | Unrecoverable failures.
--
-- The C++ services @panic()@ or fail a @CHECK@ when an invariant is broken:
-- the message is logged at critical severity and the process terminates at
-- once, so that no handler can downgrade the failure and keep serving from
-- corrupt state.  'panic' does the same here.  A test suite can switch to
-- 'ThrowOnPanic' to observe a panic as a 'PanicException' instead.
module Hogd.Base.Panic
  ( panic
  , panicIO
  , check
  , checkM
  , PanicMode (..)
  , setPanicMode
  , PanicException (..)
  ) where

import Control.Exception
import Data.IORef
import GHC.Stack
import Hogd.Base.Log
import System.IO.Unsafe (unsafePerformIO)

data PanicMode
  = AbortOnPanic -- ^ Log and @abort()@ the process (the default).
  | ThrowOnPanic -- ^ Throw 'PanicException'; for tests only.
  deriving (Eq, Show)

newtype PanicException = PanicException String
  deriving (Show)

instance Exception PanicException

{-# NOINLINE panicModeRef #-}
panicModeRef :: IORef PanicMode
panicModeRef = unsafePerformIO (newIORef AbortOnPanic)

setPanicMode :: PanicMode -> IO ()
setPanicMode = writeIORef panicModeRef

foreign import ccall unsafe "stdlib.h abort" c_abort :: IO ()

panicIO :: HasCallStack => String -> IO a
panicIO msg = do
  mode <- readIORef panicModeRef
  case mode of
    ThrowOnPanic -> throwIO (PanicException msg)
    AbortOnPanic -> do
      withFrozenCallStack (logAt Critical (msg ++ "\n" ++ prettyCallStack callStack))
      logFlush
      c_abort
      -- abort() does not return.
      throwIO (PanicException msg)

-- | Terminate the process from pure code.
panic :: HasCallStack => String -> a
panic msg = unsafePerformIO (withFrozenCallStack (panicIO msg))
{-# NOINLINE panic #-}

-- | @check cond what@ panics with @what@ when @cond@ is false, like @CHECK@.
check :: HasCallStack => Bool -> String -> IO ()
check True _ = pure ()
check False what = withFrozenCallStack (panicIO ("CHECK failed: " ++ what))

-- | 'check' for pure code: returns its last argument when the check holds.
checkM :: HasCallStack => Bool -> String -> a -> a
checkM True _ x = x
checkM False what _ = withFrozenCallStack (panic ("CHECK failed: " ++ what))
