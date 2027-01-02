-- | The conservation check (@hog_db/invariant_native_token_conservation.h@):
-- a block neither creates nor destroys native tokens.
--
-- Every row whose content is worth native tokens is tallied as it changes: a
-- balance is worth its amount plus the storage cost locked for the row, and
-- every other charged row is worth the storage cost locked for it.  The
-- native token's total-supply counter enters with the opposite sign, so that
-- minting (which credits a balance and raises the counter by the same
-- amount) cancels.  Over a whole block the tally must be zero.
--
-- A shard holds only some balances, so this check is meaningful only when
-- the database is a single shard.
module Hogdb.Invariant.NativeTokenConservation
  ( nativeTokenConservationInvariant
  ) where

import Data.ByteString qualified as BS
import Data.IORef
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Base.Int128
import Hogd.Base.Log
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.Dao (Invariant (..))
import Hogdb.Debug
import Hogdb.Genesis (kNativeTokenContractAddress, kNativeTokenTotalSupplyKey)
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.StorageCost qualified as Cost
import Hogdb.Store
import Hogdb.Types
import Hogdb.XdrUtil

-- | A fresh invariant.  The running sum is an unbounded integer: only the
-- final value has to be zero, and partial sums legitimately leave the
-- 128-bit range (minting the whole supply credits a balance by the maximum
-- and debits the supply counter by the same, as two separate changes).
nativeTokenConservationInvariant :: StorageCostModel -> IO Invariant
nativeTokenConservationInvariant model = do
  total <- newIORef (0 :: Integer)
  let update change = atomicModifyIORef' total (\t -> (t + change, ()))
  pure
    Invariant
      { invLogItemChange = logItemChange model update
      , invCheck = do
          t <- readIORef total
          if t == 0
            then pure True
            else do
              -- A real conservation bug is a small imbalance, so the clamp to
              -- the 128-bit range prints the exact value in practice.
              logError ("total_supply_change_ is not 0: " ++ show (capped t))
              pure False
      }
  where
    capped t = max (toInteger int128Min) (min (toInteger int128Max) t)

-- The C++ asserts on rows it cannot interpret, which aborts a debug build
-- and does nothing in a release build.
debugAssert :: String -> IO ()
debugAssert what = do
  on <- debugChecks
  if on then panicIO ("assertion failed: " ++ what) else pure ()

logItemChange :: StorageCostModel -> (Integer -> IO ()) -> ByteString -> HogDbStatus DBItem -> HogDbStatus DBItem -> IO ()
logItemChange model update key before after = case BS.uncons key of
  Nothing -> pure ()
  Just (b, _) -> case lookup b prefixes of
    Just PrefixBalance -> balanceChange
    -- These rows pay no storage cost.
    Just PrefixContractCode -> pure ()
    Just PrefixGlobalMetadata -> pure ()
    Just PrefixNativeTokenAge -> pure ()
    Just PrefixContractRefcount -> pure ()
    Just PrefixAddressAuthData -> costChange authDataCost
    Just PrefixAddressMetadata -> costChange metadataCost
    Just PrefixContractDataKey -> contractDataChange
    Just PrefixReplayCache -> replayCacheChange
    -- A queue is costed as a whole, from the entry count in its metadata
    -- row, not block by block.
    Just PrefixRetrocausalQueueBlock -> pure ()
    Nothing -> warn ("unknown db item prefix: " ++ show b)
  where
    prefixes = [(prefixByte p, p) | p <- [minBound .. maxBound]]

    -- The storage cost locked for a row, before and after.
    costChange :: (DBItem -> IO Int128) -> IO ()
    costChange cost = do
      b <- either (const (pure 0)) cost before
      a <- either (const (pure 0)) cost after
      update (toInteger a - toInteger b)

    balanceChange = do
      b <- either (const (pure 0)) balanceOf before
      a <- either (const (pure 0)) balanceOf after
      let costOf = either (const 0) (const (Cost.balanceCost model))
      -- Reported as two deltas: a balance plus its own locked storage cost
      -- sits exactly at the 128-bit maximum when one address holds the whole
      -- supply.
      update (toInteger a - toInteger b)
      update (toInteger (costOf after) - toInteger (costOf before))

    balanceOf item = do
      if itemType item == kNNInt128 then pure () else debugAssert "a balance row is a nonnegative integer"
      check (BS.length (itemValue item) == int128XdrSize) "item.value().value.size() == sizeof(int128_xdr)"
      pure (int128FromXdrBytes (itemValue item))

    undecodable :: String -> String -> IO Int128
    undecodable what err = do
      warn ("failed to deserialize " ++ what ++ ": " ++ err)
      debugAssert ("stored " ++ what ++ " decodes")
      pure 0

    metadataCost item = case decode (itemValue item) of
      Left (XdrError e) -> undecodable "deployed contract hash" e
      Right h -> pure (Cost.deploymentCost model h)

    authDataCost item = case decode (itemValue item) of
      Left (XdrError e) -> undecodable "address auth data" e
      Right (auth :: AddressAuthData) ->
        pure (Cost.authDataCost model (V.length (V.filter (/= Nothing) auth.public_keys)))

    contractDataCost item
      | ty == kNNInt128 = pure (Cost.nnintCost model)
      | ty == kBytes = pure (Cost.bytestringCost model (BS.length (itemValue item)))
      | ty == kRetrocausalQueue = case decode (itemValue item) of
          Left (XdrError e) -> undecodable "retrocausal queue metadata" e
          Right (meta :: RetrocausalQueueMetadata) ->
            -- The cost takes a signed count, as in the C++.
            pure (Cost.retrocausalQueueCost model (toInteger (fromIntegral meta.live_entries :: Int64)))
      | otherwise = do
          warn ("unknown db item type: " ++ show ty)
          debugAssert "stored contract data item has a known type"
          pure 0
      where
        ty = itemType item :: Word8

    contractDataChange = do
      -- The amount of tokens locked at this row.  Deleting an item is
      -- equivalent to transferring that amount to another key.
      costChange contractDataCost
      if key /= supplyKey
        then pure ()
        else do
          -- The counter records newly issued native tokens.  Its positive
          -- delta exactly offsets the corresponding balance credit.
          b <- either (const (pure 0)) supplyOf before
          a <- either (const (pure 0)) supplyOf after
          update (negate (toInteger a - toInteger b))

    supplyOf item
      | itemType item == kNNInt128 && BS.length (itemValue item) == int128XdrSize =
          pure (int128FromXdrBytes (itemValue item))
      | otherwise = do
          debugAssert "the native token supply counter is a 16-byte nonnegative integer"
          pure 0

    replayCacheChange
      -- Two kinds of row share this prefix: the per-address metadata row
      -- (prefix, address) and the per-height data rows (prefix, address,
      -- height).  A replay cache's locked cost is a single charge derived
      -- from the metadata's total nonce count, so it is all attributed to
      -- the metadata row.
      | BS.length key /= kAddressSize + 1 = pure ()
      | otherwise = costChange $ \item -> case decode (itemValue item) of
          Left (XdrError e) -> undecodable "replay cache metadata" e
          Right (meta :: ReplayCacheMetadata) ->
            -- The C++ converts the signed size to size_t here.
            pure (Cost.replayCacheCost model (toInteger (fromIntegral meta.size :: Word64)))

supplyKey :: ByteString
supplyKey = makeContractDataKey (mkContractDataKey (mkAddress kNativeTokenContractAddress) kNativeTokenTotalSupplyKey)
