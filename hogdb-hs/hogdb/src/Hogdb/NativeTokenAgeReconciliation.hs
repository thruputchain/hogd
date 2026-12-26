-- | Reconciling native-token age rows with balances at startup
-- (@hog_db/native_token_age_reconciliation.h@, @hogd/base/average_age.h@).
--
-- The scheduler keeps, for every address, how many native tokens it holds in
-- each of three groups and their average ages.  Those rows are outside the
-- state hash and are written in passes of their own, so after a crash they
-- can disagree with the balances.  Before anything reads them, every
-- address's row is made to hold exactly its balance.
module Hogdb.NativeTokenAgeReconciliation
  ( reconcileStartupNativeTokenAges
  , averageAge
  ) where

import Control.Concurrent
import Control.Exception (SomeException, throwIO, try)
import Control.Monad
import Data.ByteString qualified as BS
import Data.HashSet qualified as HS
import Data.IORef
import Data.Vector qualified as V
import Hogd.Base.Bytes (encodeHex)
import Hogd.Base.Int128
import Hogd.Base.Log
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.Dao
import Hogdb.Status
import Hogdb.Store
import Hogdb.Types
import Hogdb.XdrUtil

-- | The average age of @tokensA@ tokens at @ageA@ and @tokensB@ tokens at
-- @ageB@, rounded up.  The counts must have a nonzero sum that fits 128
-- bits.
--
-- Division is imprecise, and the result is rounded up so that the
-- imprecision never benefits the account: users must not be given a reason
-- to spread native tokens over many accounts.
averageAge :: Word128 -> BlockHeight -> Word128 -> BlockHeight -> BlockHeight
averageAge tokensA ageA tokensB ageB
  | denominator == 0 = panic "CHECK failed: denominator > 0"
  | ageA > ageB = weighted tokensA ageB ageA
  | otherwise = weighted tokensB ageA ageB
  where
    denominator = tokensA + tokensB
    -- The younger age plus the older group's weighted share of the gap: it
    -- stays between the two ages.
    weighted olderTokens younger older =
      let gap = toInteger older - toInteger younger
          (q, r) = (toInteger olderTokens * gap) `quotRem` toInteger denominator
       in younger + fromInteger (q + (if r /= 0 then 1 else 0))

isPrefixedAddressKey :: ByteString -> Prefix -> Bool
isPrefixedAddressKey key prefix = BS.length key == kAddressSize + 1 && BS.head key == prefixByte prefix

groupTokens :: NativeTokenAge -> Int -> Word128
groupTokens age group = word128FromXdr (age.num_native_tokens V.! group)

-- | The tokens in all three groups, or 'Nothing' if the counts do not fit
-- 128 bits.
--
-- Neither check on durable state upstream of here catches such a row: the
-- log's CRC is unkeyed, so a deliberate rewrite recomputes it, and the state
-- hash does not cover these rows at all.  If the wrapped total happened to
-- equal the balance the row would be accepted, and the corruption would
-- surface only much later, in the scheduler, with nothing pointing back at
-- the row.
sumNativeTokens :: NativeTokenAge -> Maybe Word128
sumNativeTokens age
  | alreadyScheduled > word128Max - toSchedule = Nothing
  | received > word128Max - partial = Nothing
  | otherwise = Just (partial + received)
  where
    toSchedule = groupTokens age kNativeTokenAgeGroupToSchedule
    alreadyScheduled = groupTokens age kNativeTokenAgeGroupAlreadyScheduled
    received = groupTokens age kNativeTokenAgeGroupReceived
    partial = toSchedule + alreadyScheduled

hexAddress :: Address -> String
hexAddress = encodeHex . addressBytes

-- Diagnostics name the address the row was keyed and read under: on a
-- tampered row the embedded address could disagree with it.
reconcileRow :: Dao -> Address -> Word128 -> NativeTokenAge -> BlockHeight -> IO (HogDbStatus ())
reconcileRow dao address balance age recoveredHeight = case sumNativeTokens age of
  Nothing -> do
    logError $
      "address 0x"
        ++ hexAddress address
        ++ " has a corrupt native-token age row: group counts "
        ++ show toScheduleBefore
        ++ ", "
        ++ show alreadyScheduledBefore
        ++ ", "
        ++ show receivedBefore
        ++ " overflow uint128 when summed. Refusing to reconcile; the durable native-token age state for this address must be repaired or the volume replaced."
    pure (Left EInternal)
  Just existingTotal
    -- Ages are heights since genesis, but a height is signed, so a tampered
    -- row can carry a negative average that every check above accepts.  The
    -- scheduler would sort such an account ahead of every valid one.
    | V.any (< 0) age.average_ages -> do
        logError $
          "address 0x"
            ++ hexAddress address
            ++ " has a corrupt native-token age row: average ages "
            ++ show (age.average_ages V.! kNativeTokenAgeGroupToSchedule)
            ++ ", "
            ++ show (age.average_ages V.! kNativeTokenAgeGroupAlreadyScheduled)
            ++ ", "
            ++ show (age.average_ages V.! kNativeTokenAgeGroupReceived)
            ++ " contain a negative value. Refusing to reconcile; the durable native-token age state for this address must be repaired or the volume replaced."
        pure (Left EInternal)
    | existingTotal == balance -> pure (Right ())
    | existingTotal < balance ->
        -- Missing tokens are credited as received at the recovered height;
        -- crediting the to-schedule group would hand a newly funded account
        -- the genesis age.
        let deficit = balance - existingTotal
         in writeAddressAverageNativeTokenAge dao $
              withTokens kNativeTokenAgeGroupReceived (receivedBefore + deficit) $
                set @"average_ages"
                  ( age.average_ages
                      V.// [
                             ( kNativeTokenAgeGroupReceived
                             , averageAge
                                receivedBefore
                                (age.average_ages V.! kNativeTokenAgeGroupReceived)
                                deficit
                                recoveredHeight
                             )
                           ]
                  )
                  age
    | otherwise -> do
        -- Excess tokens are taken from the received group first, then from
        -- the already-scheduled group, then from the to-schedule group.
        let excess0 = existingTotal - balance
            fromReceived = min excess0 receivedBefore
            excess1 = excess0 - fromReceived
            fromAlreadyScheduled = min excess1 alreadyScheduledBefore
            excess2 = excess1 - fromAlreadyScheduled
            fromToSchedule = min excess2 toScheduleBefore
        check (excess2 - fromToSchedule == 0) "excess == 0"
        writeAddressAverageNativeTokenAge dao $
          withTokens kNativeTokenAgeGroupReceived (receivedBefore - fromReceived) $
            withTokens kNativeTokenAgeGroupAlreadyScheduled (alreadyScheduledBefore - fromAlreadyScheduled) $
              withTokens kNativeTokenAgeGroupToSchedule (toScheduleBefore - fromToSchedule) age
  where
    toScheduleBefore = groupTokens age kNativeTokenAgeGroupToSchedule
    alreadyScheduledBefore = groupTokens age kNativeTokenAgeGroupAlreadyScheduled
    receivedBefore = groupTokens age kNativeTokenAgeGroupReceived
    withTokens group amount a =
      set @"num_native_tokens" (a.num_native_tokens V.// [(group, word128ToXdr amount)]) (a :: NativeTokenAge)

reconcileAddress :: Dao -> Address -> BlockHeight -> IO (HogDbStatus ())
reconcileAddress dao address recoveredHeight =
  readAddressBalance dao address >>= \case
    Left e -> do
      logError $
        "address 0x"
          ++ hexAddress address
          ++ " has a native-token age row but could not read the balance row during reconciliation: "
          ++ hogDbMessage e
      pure (Left e)
    Right balance
      | balance < 0 -> do
          logError $
            "address 0x"
              ++ hexAddress address
              ++ " has a negative balance "
              ++ show balance
              ++ " during native-token age reconciliation"
          pure (Left EInternal)
      | otherwise ->
          readAddressAverageNativeTokenAge dao address >>= \case
            Left e -> do
              logError $
                "address 0x"
                  ++ hexAddress address
                  ++ " has a balance row but could not native-token age row during reconciliation: "
                  ++ hogDbMessage e
              pure (Left e)
            Right age -> reconcileRow dao address (int128ToWord128 balance) age recoveredHeight

-- | Make every address's native-token age row hold exactly its balance.
-- @recoveredHeight@ is the recovered tip's height, or -1 for a fresh
-- database, which has no balances and so must have no age rows either.
--
-- Returns an error if any address could not be reconciled (which one, when
-- several fail, is unspecified); the others are still reconciled.
reconcileStartupNativeTokenAges :: Dao -> BlockHeight -> IO (HogDbStatus ())
reconcileStartupNativeTokenAges dao recoveredHeight = do
  check (recoveredHeight >= -1) "recovered_height >= -1"
  found <- newIORef HS.empty
  storeGetEachParallel (daoStore dao) $ \key _type _value ->
    when (isPrefixedAddressKey key PrefixBalance || isPrefixedAddressKey key PrefixNativeTokenAge) $
      atomicModifyIORef' found (\s -> (HS.insert (BS.drop 1 key) s, ()))
  addresses <- map mkAddress . HS.toList <$> readIORef found
  failure <- newIORef Nothing
  workers <- max 1 <$> getNumCapabilities
  queue <- newIORef addresses
  let worker =
        atomicModifyIORef' queue (\q -> (drop 1 q, take 1 q)) >>= \case
          [] -> pure ()
          (address : _) -> do
            reconcileAddress dao address recoveredHeight >>= \case
              Left e -> atomicModifyIORef' failure (const (Just e, ()))
              Right () -> pure ()
            worker
  dones <- replicateM (min workers (max 1 (length addresses))) $ do
    done <- newEmptyMVar
    _ <- forkIO (try worker >>= putMVar done)
    pure done
  outcomes <- mapM takeMVar dones
  forM_ outcomes $ \case
    Left (e :: SomeException) -> throwIO e
    Right () -> pure ()
  maybe (Right ()) Left <$> readIORef failure
