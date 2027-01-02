-- | The lock for an address's auth data (@item_lock/auth_lock.h@).
--
-- One transaction per block may change an address's signers; concurrent
-- changes by several are not implemented (the format of auth data, and the
-- ways to modify it, are not settled enough to justify the complexity).
-- That transaction may commit several times, though, and its commits
-- accumulate.
module Hogdb.ItemLock.Auth
  ( AuthLock
  , newAuthLock
  , tryAtomicChangeLock
  , commitChange
  , stageCommittedChanges
  , buildResult
  , writesRow
  ) where

import Control.Monad (forM_)
import Data.IORef
import Data.Maybe (isJust)
import Data.Vector qualified as V
import Hogd.Base.Int128
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.ChangeSet (Writer)
import Hogdb.ChangeSet qualified as ChangeSet
import Hogdb.ItemChange
import Hogdb.ItemLock.Context
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.StorageCost qualified as Cost
import Hogdb.Store (Prefix (..), makeAddressKey)
import Hogdb.Types

data AuthLock = AuthLock
  { alBase :: !AddressAuthData
    -- ^ The address's committed row (or the default one, if it has none).
  , alRowExists :: !Bool
  , alLocked :: !(IORef Bool)
  , alPkChanges :: !(IORef (Vector (Maybe PublicKeyConfigOpt)))
    -- ^ The committed changes per signer slot.
  , alRequiredWeightChange :: !(IORef (Maybe Weight))
  }

newAuthLock :: AddressAuthData -> Bool -> IO AuthLock
newAuthLock base rowExists =
  AuthLock base rowExists
    <$> newIORef False
    <*> newIORef (V.replicate kMaxSigners Nothing)
    <*> newIORef Nothing

-- | The row the committed changes produce.  It is stamped with the height
-- of the committing block so that a reader can tell a row written by a
-- block newer than the one its query was accepted for: during a commit the
-- new row reaches the live database before the committed tip advances.
-- Both the database write and the notification to auth subscribers come
-- through here, which keeps the two copies identical.
buildResult :: AuthLock -> BlockHeight -> IO AddressAuthData
buildResult l height = do
  changes <- readIORef (alPkChanges l)
  weight <- readIORef (alRequiredWeightChange l)
  pure
    AddressAuthData
      { public_keys = V.zipWith (\change base -> maybe base id change) changes (alBase l).public_keys
      , required_weight = maybe (alBase l).required_weight id weight
      , last_written_height = height
      }

-- | Whether the committed changes leave a row to write.  An address with
-- no committed row gets one only once a change registers a key or writes a
-- threshold; until then the lock is held but nothing is written or charged.
writesRow :: AuthLock -> IO Bool
writesRow l = do
  changes <- readIORef (alPkChanges l)
  weight <- readIORef (alRequiredWeightChange l)
  pure (alRowExists l || isJust weight || V.any (\c -> case c of Just (Just _) -> True; _ -> False) changes)

countActiveKeys :: AuthLock -> IO Int
countActiveKeys l = do
  changes <- readIORef (alPkChanges l)
  pure (V.length (V.filter isJust (V.zipWith (\change base -> maybe base id change) changes (alBase l).public_keys)))

committedCost :: AuthLock -> StorageCostModel -> IO Int128
committedCost l model = do
  writes <- writesRow l
  if writes then Cost.authDataCost model <$> countActiveKeys l else pure 0

tryAtomicChangeLock :: AuthLock -> Maybe AuthDataItem -> Maybe AuthDataItem -> LockContext -> IO (HogDbStatus Int128)
tryAtomicChangeLock l before after ctx = do
  locked <- readIORef (alLocked l)
  case (before, after) of
    (Nothing, _) | locked -> conflict ctx DbConflictCode'ExclusiveLockDenied
    (_, Just a)
      | authRowExists a /= alRowExists l || authBase a /= alBase l -> conflict ctx DbConflictCode'ValueMismatch
      -- Refused before the lock is taken, so a rejected transaction leaves
      -- the address open to the next one in the block.  The base matched
      -- above, so the change's own table is the one this lock would commit.
      | authIntroducesDuplicateSigner a -> conflict ctx DbConflictCode'DuplicateSigner
    _ -> do
      writeIORef (alLocked l) (isJust after)
      -- A slot counts if the change registers a key in it, or if the
      -- committed row holds one there, even one the change clears: this is
      -- an upper bound on what committing could cost.
      let slotCounts i basePk = case after >>= \a -> authPkChanges a V.! i of
            Just change -> isJust change || isJust basePk
            Nothing -> isJust basePk
          keys = V.length (V.filter id (V.imap slotCounts (alBase l).public_keys))
          writes = maybe (alRowExists l) authWritesRow after
      pure (Right (if writes then Cost.authDataCost ctx.costModel keys else 0))

-- | Fold a transaction's change into the committed ones and return how
-- much more storage the row now costs.
commitChange :: AuthLock -> Bool -> Int128 -> AuthDataItem -> LockContext -> IO Int128
commitChange l didFinalize snapshotCost after ctx = do
  locked <- readIORef (alLocked l)
  check locked "an auth change commits on a lock it holds"
  previousCost <- if didFinalize then pure snapshotCost else committedCost l ctx.costModel
  forM_ (zip [0 ..] (V.toList (authPkChanges after))) $ \(i, change) ->
    forM_ change $ \pk -> modifyIORef' (alPkChanges l) (V.// [(i, Just pk)])
  forM_ (authRequiredWeightChange after) $ \w -> writeIORef (alRequiredWeightChange l) (Just w)
  newCost <- committedCost l ctx.costModel
  pure (newCost - previousCost)

stageCommittedChanges :: AuthLock -> LockContext -> Writer -> IO (HogDbStatus ())
stageCommittedChanges l ctx w = do
  check (isAddressAuthData ctx.key) "an AuthLock guards an auth data key"
  writes <- writesRow l
  if not writes
    then pure (Right ())
    else do
      auth <- buildResult l ctx.blockHeight
      ChangeSet.put w (makeAddressKey (itemKeyAddress ctx.key) PrefixAddressAuthData) 0 (encode auth)
      pure (Right ())
