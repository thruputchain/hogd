-- | The RPC program the public gateway calls (@hog_db/rpc_from_gateway.h@):
-- reads against the latest committed state.
module Hogdb.Rpc.Gateway
  ( gatewayService
  , kMaxBatchItems
  , kMaxResponseBytes
  ) where

import Data.ByteString qualified as BS
import Data.ByteString.Builder qualified as B
import Data.ByteString.Lazy qualified as BL
import Data.Vector qualified as V
import Hogd.Base.Log
import Hogd.Protocol
import Hogd.Protocol.Version (kHogdProtocol)
import Hogdb.Dao (Dao)
import Hogdb.Dao qualified as Dao
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Rpc.Common
import Hogdb.RpcContext
import Hogdb.Status
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Hogdb.XdrUtil
import X23.Rpc

-- | The most items one batch read may name.
kMaxBatchItems :: Int
kMaxBatchItems = 16384

-- | The most bytes one reply may carry.
kMaxResponseBytes :: Int
kMaxResponseBytes = 15 * 1024 * 1024

-- A miss is the one legitimate failure; everything else means the server
-- cannot answer.
toRpcError :: HogDbCode -> RPCError
toRpcError = \case
  ENotFound -> RPCError'kRPCNotFound
  _ -> RPCError'kRPCUnrecoverable

readOneItem :: Dao -> AddressAndKey -> IO DbGatewayItemResult
readOneItem dao addrkey
  | isAddressBalance key = answer (WireStorageItem'kItemTypeNonnegativeInt . int128ToXdr) <$> Dao.readAddressBalance dao addr
  | isAddressAuthData key = answer WireStorageItem'kItemTypeAuthData <$> Dao.readAddressAuthData dao addr
  | isAddressMetadata key = answer WireStorageItem'kItemTypeDeployedContractHash <$> Dao.readAddressMetadata dao addr
  -- Nothing is ever stored at an outbox key.
  | isOutbox key = pure (DbGatewayItemResult'default RPCError'kRPCNotFound)
  | otherwise =
      Dao.readContractDataItem dao key >>= \case
        Left e -> pure (failed e)
        Right item -> answer Prelude.id <$> wireItemOfContractData "dbgateway: " item
  where
    key = makeItemKey addrkey
    addr = itemKeyAddress key
    failed = DbGatewayItemResult'default . toRpcError
    answer wrap = either failed (DbGatewayItemResult'kRPCNone . wrap)

introRpc :: ProtocolCommit -> DbGatewayIntroOutcome
introRpc protocol
  | protocol /= kHogdProtocol = DbGatewayIntroOutcome'DbGatewayIntroMismatchedProtocol
  | otherwise = DbGatewayIntroOutcome'DbGatewayIntroSuccess

getConfig :: RpcContext -> IO DbGatewayConfigResult
getConfig ctx = do
  waitForNoCommitPublishing ctx
  tip <- getTip ctx
  if tip.value.proposal_header.block_height < 0
    then pure (failed RPCError'kRPCNotFound)
    else
      Dao.readCostModel (getDao ctx) >>= \case
        Left _ -> pure (failed RPCError'kRPCUnrecoverable)
        Right model -> case tip.network_config of
          NetworkConfig'0 config
            | Params.isCanonical config ->
                pure . DbGatewayConfigResult'kRPCNone $
                  DbGatewayConfig
                    { tip = tip
                    , effective_config = Params.toNetworkConfig (Params.fromConfig config)
                    , storage_cost_model = Cost.toXdr model
                    }
            | otherwise -> pure (failed RPCError'kRPCUnrecoverable)
  where
    failed = DbGatewayConfigResult'default

-- A miss means unavailable here, not that the hash never existed.
getContract :: RpcContext -> SHA256Hash -> IO DbGatewayContractResult
getContract ctx h =
  Dao.readContractCode (getDao ctx) h >>= \case
    Left e -> pure (DbGatewayContractResult'default (toRpcError e))
    Right encoded
      | BS.length encoded > kMaxResponseBytes -> pure (DbGatewayContractResult'default RPCError'kRPCUnrecoverable)
      | otherwise -> pure (DbGatewayContractResult'kRPCNone encoded)

-- All of a batch is read at one committed tip.  A commit landing in the
-- middle shows up as the tip having moved; the read is then retried.
getItems :: RpcContext -> AddressAndKeyBatch -> IO DbGatewayResult
getItems ctx batch
  | V.length batch > kMaxBatchItems = do
      logError $
        "dbgateway_get_items: batch of "
          ++ show (V.length batch)
          ++ " items exceeds cap of "
          ++ show kMaxBatchItems
          ++ "; rejecting"
      pure (failed RPCError'kRPCUnrecoverable)
  | otherwise = attempt (1 :: Int)
  where
    failed = DbGatewayResult'default
    maxAttempts = 5
    attempt n
      | n > maxAttempts = do
          logError $
            "dbgateway_get_items: committed snapshot kept moving across "
              ++ show maxAttempts
              ++ " attempts; giving up"
          pure (failed RPCError'kRPCUnrecoverable)
      | otherwise = do
          waitForNoCommitPublishing ctx
          tip <- getTip ctx
          readAll (V.toList batch) [] 0 >>= \case
            Nothing -> do
              logError ("dbgateway_get_items: response exceeds " ++ show kMaxResponseBytes ++ " bytes; rejecting")
              pure (failed RPCError'kRPCUnrecoverable)
            Just items -> do
              stale <- isCommittedReadStale ctx tip
              if stale
                then attempt (n + 1)
                else
                  pure . DbGatewayResult'kRPCNone $
                    DbGatewayPayload
                      { block_height = tip.value.proposal_header.block_height
                      , items = V.fromList (reverse items)
                      }
    -- Items vary in size, so the cumulative reply size is bounded too.
    readAll [] acc _ = pure (Just acc)
    readAll (k : ks) acc size = do
      item <- readOneItem (getDao ctx) k
      let size' = size + fromIntegral (BL.length (B.toLazyByteString (xdrPut item)))
      if size' > kMaxResponseBytes then pure Nothing else readAll ks (item : acc) size'

-- | The gateway-facing service over a context.
gatewayService :: RpcContext -> Service
gatewayService ctx =
  dbGateway1Service
    DbGateway1
      { dbgateway_intro = \protocol -> pure (Now (introRpc protocol))
      , dbgateway_get_items = \batch -> afterPublication ctx (getItems ctx batch)
      , dbgateway_get_config = afterPublication ctx (getConfig ctx)
      , dbgateway_get_contract = \h -> Now <$> getContract ctx h
      }
