-- | The RPC program the auth servers call (@hog_db/rpc_from_auth.h@): auth
-- data as of a height, and the introduction that subscribes an auth server
-- to auth-data changes.
module Hogdb.Rpc.Auth
  ( authService
  ) where

import Data.Vector qualified as V
import Hogd.Base.Log
import Hogd.Protocol
import Hogd.Protocol.Version (kHogdProtocol)
import Hogdb.AuthSubscriptions
import Hogdb.Dao qualified as Dao
import Hogdb.RpcContext
import Hogdb.Status
import Hogdb.Types
import X23.Rpc

-- One address's auth data, for a caller at the committed height.  A row
-- written by a block newer than that height is refused: a commit applies its
-- rows before it advances the tip, so such a row can be read while the
-- height still says the caller is current.
readAuthData :: RpcContext -> BlockHeight -> ContractAddress -> IO DBAuthResult
readAuthData ctx height address =
  Dao.readAddressAuthData (getDao ctx) (mkAddress address) >>= \case
    Left ENotFound -> pure (DBAuthResult'default DBAuthError'kDBAuthNotFound)
    Left _ -> pure (DBAuthResult'default DBAuthError'kDBAuthInternal)
    Right auth
      | auth.last_written_height > height -> pure (DBAuthResult'default DBAuthError'kDBAuthStaleBlockHeight)
      | otherwise -> pure (DBAuthResult'kDBAuthSuccess auth)

getAuthData :: RpcContext -> BlockHeight -> ContractAddress -> IO DBAuthResult
getAuthData ctx height address = do
  expected <- getHeightThreadsafe ctx
  if height /= expected
    then do
      info $
        "Auth data is stale at height "
          ++ show height
          ++ ", expected height "
          ++ show expected
          ++ ", returning stale block height error"
      pure (DBAuthResult'default DBAuthError'kDBAuthStaleBlockHeight)
    else readAuthData ctx height address

getAuthDataBatch :: RpcContext -> BlockHeight -> ContractAddressBatch -> IO DBAuthResultBatch
getAuthDataBatch ctx height addresses = do
  expected <- getHeightThreadsafe ctx
  if height /= expected
    then pure (V.map (const (DBAuthResult'default DBAuthError'kDBAuthStaleBlockHeight)) addresses)
    else V.mapM (readAuthData ctx height) addresses

-- The height reported is at least the highest auth publish the new
-- subscriber may have missed, so it never waits on one that will not come.
intro :: RpcContext -> AuthCard -> IO DBAuthIntroResult
intro ctx card
  | card.protocol /= kHogdProtocol = pure failure
  | otherwise =
      addFullAuthChangeSubscriber (getAuthSubscriptions ctx) card >>= \case
        Nothing -> pure failure
        Just lastPublished -> do
          expected <- getHeightThreadsafe ctx
          pure (DBAuthIntroResult'kIntroSuccess (max expected lastPublished))
  where
    failure = DBAuthIntroResult'default DBAuthIntroOutcome'kIntroFailure

-- | The auth-facing service over a context.
authService :: RpcContext -> Service
authService ctx =
  dBAuth1Service
    DBAuth1
      { authdb_get_auth_data = \height address -> Now <$> getAuthData ctx height address
      , authdb_get_auth_data_batch = \height addresses -> Now <$> getAuthDataBatch ctx height addresses
      , -- Introduction connects back to the auth server, which can take a
        -- while; the connection serves other calls meanwhile.
        dbauth_intro = \card -> pure (Later (intro ctx card))
      }
