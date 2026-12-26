{-# LANGUAGE ExistentialQuantification #-}

-- | The vocabulary shared by generated RPC code, clients and servers.
module X23.Rpc.Types
  ( Procedure (..)
  , Reply (..)
  , Handler (..)
  , Service (..)
  , mkService
  , handlerNumber
  , rawResult
  ) where

import Data.ByteString (ByteString)
import Data.ByteString.Builder (Builder)
import Data.ByteString.Builder qualified as B
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as M
import Data.Word (Word32)
import X23.Xdr (Get, failGet)

-- | One remote procedure: where it lives and how its arguments and result
-- are encoded.  Procedures with several arguments take a tuple; procedures
-- with none take @()@.
data Procedure a r = Procedure
  { procProgram :: !Word32
  , procVersion :: !Word32
  , procNumber :: !Word32
  , procName :: String
  , procVersionName :: String
  , procPutArgs :: a -> Builder
  , procGetArgs :: Get a
  , procPutResult :: r -> Builder
  , procGetResult :: Get r
  }

-- | What a server handler returns.
--
-- A connection's calls are dispatched in arrival order by one thread, and a
-- handler runs on that thread: calls on one connection are therefore served
-- one at a time, in order, unless a handler opts out by returning 'Later',
-- whose action runs on its own thread while the connection moves on.  This
-- is the dispatch model of the C++ library, where a handler runs
-- synchronously in the connection's reader until it first suspends.
data Reply r
  = Now r
  | Later (IO r)

-- | A procedure together with its implementation.
data Handler = forall a r. Handler (Procedure a r) (a -> IO (Reply r))

handlerNumber :: Handler -> Word32
handlerNumber (Handler p _) = procNumber p

-- | The procedures a server implements for one version of one program.
data Service = Service
  { serviceName :: String
  , serviceProgram :: !Word32
  , serviceVersion :: !Word32
  , serviceHandlers :: Map Word32 Handler
  }

mkService :: String -> Word32 -> Word32 -> [Handler] -> Service
mkService name prog vers handlers =
  Service
    { serviceName = name
    , serviceProgram = prog
    , serviceVersion = vers
    , serviceHandlers = M.fromList [(handlerNumber h, h) | h <- handlers]
    }

-- | The same procedure, for a server whose handler supplies the result
-- already encoded (bytes stored in their wire form, say).  Not for clients:
-- it cannot decode.
rawResult :: Procedure a r -> Procedure a ByteString
rawResult p = p {procPutResult = B.byteString, procGetResult = failGet "raw result"}
