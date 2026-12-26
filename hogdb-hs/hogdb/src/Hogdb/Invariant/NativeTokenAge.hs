-- | The native-token age check (@hog_db/invariant_native_token_age.h@): an
-- address's balance row and its native-token age row come into existence,
-- and go out of it, together.
module Hogdb.Invariant.NativeTokenAge
  ( nativeTokenAgeInvariant
  ) where

import Control.Monad (forM)
import Data.ByteString (ByteString)
import Data.ByteString qualified as BS
import Data.IORef
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as M
import Hogd.Base.Log
import Hogd.Base.Panic
import Hogdb.Dao (Invariant (..))
import Hogdb.Status
import Hogdb.Store
import Hogdb.Types

-- Whether a change created the row (1), deleted it (-1), or neither (0).
type ExistenceDelta = Int

-- The last existence change seen for an address's balance row and for its
-- native-token age row.
data Entry = Entry {entryBalance :: !ExistenceDelta, entryAge :: !ExistenceDelta}

nativeTokenAgeInvariant :: IO Invariant
nativeTokenAgeInvariant = do
  entries <- newIORef (M.empty :: Map ByteString Entry)
  let record key f = do
        check (BS.length key == kAddressSize + 1) "key.size() == kAddressSize + 1"
        atomicModifyIORef' entries $ \m ->
          (M.insert (BS.drop 1 key) (f (M.findWithDefault (Entry 0 0) (BS.drop 1 key) m)) m, ())
  pure
    Invariant
      { invLogItemChange = \key before after -> case (existenceDelta before after, BS.uncons key) of
          (0, _) -> pure ()
          (delta, Just (b, _))
            | b == prefixByte PrefixBalance -> record key (\e -> e {entryBalance = delta})
            | b == prefixByte PrefixNativeTokenAge -> record key (\e -> e {entryAge = delta})
          _ -> pure ()
      , invCheck = do
          m <- readIORef entries
          oks <- forM (M.toList m) $ \(raw, e) ->
            if entryBalance e == entryAge e
              then pure True
              else do
                logError $
                  "native-token age invariant violated for "
                    ++ show (mkAddress raw)
                    ++ ": balance delta="
                    ++ show (entryBalance e)
                    ++ ", native_token_age delta="
                    ++ show (entryAge e)
                pure False
          pure (and oks)
      }

existenceDelta :: HogDbStatus a -> HogDbStatus a -> ExistenceDelta
existenceDelta before after = case (before, after) of
  (Left _, Right _) -> 1
  (Right _, Left _) -> -1
  _ -> 0
