-- | Pieces the RPC services share.
module Hogdb.Rpc.Common
  ( afterPublication
  , wireItemOfContractData
  ) where

import Data.ByteString qualified as BS
import Hogd.Base.Log
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.RpcContext
import Hogdb.Status
import Hogdb.Store
import Hogdb.XdrUtil
import X23.Rpc (Reply (..))

-- | Run a handler that must not observe a half-published commit.  With no
-- publication in flight it runs at once, on the connection's own thread,
-- keeping the connection's calls in order.  Otherwise it is deferred until
-- the publication ends, and the connection moves on meanwhile.  This is
-- what the C++ coroutines do: they suspend only if they have to wait.
afterPublication :: RpcContext -> IO a -> IO (Reply a)
afterPublication ctx act = do
  publishing <- isCommitPublishing ctx
  if publishing
    then pure (Later (waitForNoCommitPublishing ctx >> act))
    else Now <$> act

-- | The wire form of a contract data row, by its stored type.  The label
-- prefixes the log lines (the gateway tags its own).
wireItemOfContractData :: String -> DBItem -> IO (HogDbStatus WireStorageItem)
wireItemOfContractData label item
  | itemType item == kNNInt128 = do
      check (BS.length (itemValue item) == int128XdrSize) "stored nonnegative integer is 16 bytes"
      pure (Right (WireStorageItem'kItemTypeNonnegativeInt (int128ToXdr (int128FromXdrBytes (itemValue item)))))
  | itemType item == kBytes =
      -- The row already is the bytestring.  One over the protocol's ceiling
      -- could not be carried, and can only be corruption.
      if BS.length (itemValue item) > kBytestringCeilingLen
        then do
          logError $
            label
              ++ "bytestring row of "
              ++ show (BS.length (itemValue item))
              ++ " bytes exceeds the "
              ++ show (kBytestringCeilingLen :: Int)
              ++ " byte ceiling"
          pure (Left ECorruption)
        else pure (Right (WireStorageItem'kItemTypeBytestring (itemValue item)))
  | itemType item == kRetrocausalQueue = case decode (itemValue item) of
      Right meta -> pure (Right (WireStorageItem'kItemTypeRetrocausalQueue meta))
      Left (XdrError e) -> do
        logError (label ++ "failed to deserialize rcq metadata: " ++ e)
        pure (Left EInternal)
  | otherwise = pure (Left EInternal)
