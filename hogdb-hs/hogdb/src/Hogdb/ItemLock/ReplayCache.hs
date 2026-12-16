-- | The lock for an address's replay cache (@item_lock/replay_cache_lock.h@).
--
-- A replay cache holds the uniquifiers (expiry height and nonce) of the
-- transactions an address has had executed, so that none runs twice.  It is
-- stored as one row of nonces per expiry height plus a metadata row listing
-- the heights; rows whose height has passed are pruned when the cache is
-- next written.  Any number of transactions may add to a cache in one
-- block, as long as they add different uniquifiers.
module Hogdb.ItemLock.ReplayCache
  ( ReplayCacheLock
  , newReplayCacheLock
  , tryAtomicChangeLock
  , commitChange
  , stageCommittedChanges
  , buildResult
  ) where

import Control.Monad
import Data.Bits (shiftL, shiftR, (.&.), (.|.))
import Data.IORef
import Data.List (sort)
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as M
import Data.Set (Set)
import Data.Set qualified as S
import Data.Vector qualified as V
import Hogd.Base.Int128
import Hogd.Base.Log
import Hogd.Base.Panic
import Hogd.Protocol
import Hogdb.ChangeSet (Writer)
import Hogdb.ChangeSet qualified as ChangeSet
import Hogdb.Dao
import Hogdb.ItemChange (ReplayCacheIt (..))
import Hogdb.ItemLock.Context
import Hogdb.Status
import Hogdb.StorageCost qualified as Cost
import Hogdb.Store (Prefix (..), makeAddressKey, makeReplayCacheDataKey)
import Hogdb.Types

-- | The nonces of one expiry height as the block found them, and how many
-- more this block's transactions have reserved.
data ActiveHeight = ActiveHeight
  { ahData :: !ReplayCacheData
  , ahPendingAdditions :: !(IORef Int32)
  }

data ReplayCacheLock = ReplayCacheLock
  { rcBases :: !(IORef (Map BlockHeight ActiveHeight))
  , rcMeta :: !(IORef (Maybe ReplayCacheMetadata))
    -- ^ The cache's metadata when the block started, loaded on first use.
  , rcMetaLoadAttempted :: !(IORef Bool)
  , rcConflicts :: !(IORef (Set Integer))
    -- ^ The uniquifiers this block's transactions have reserved, packed as
    -- 128-bit numbers (expiry height above nonce).
  , rcCommittedAdditions :: !(IORef Word64)
  , rcPendingNewHeights :: !(IORef Int32)
  , rcPrunedCount :: !(IORef (Maybe Word64))
    -- ^ How many entries the block prunes: fixed by the metadata and the
    -- block's height, so computed once.
  }

newReplayCacheLock :: IO ReplayCacheLock
newReplayCacheLock =
  ReplayCacheLock
    <$> newIORef M.empty
    <*> newIORef Nothing
    <*> newIORef False
    <*> newIORef S.empty
    <*> newIORef 0
    <*> newIORef 0
    <*> newIORef Nothing

-- | The metadata, loading it at most once.  A missing row is an empty
-- cache.  If the one load fails, that caller gets the error and every
-- later caller an internal error: a cache that could not be read is never
-- taken for an empty one.  Without a context nothing can be loaded.
getMeta :: ReplayCacheLock -> Maybe LockContext -> IO (HogDbStatus ReplayCacheMetadata)
getMeta l mctx =
  readIORef (rcMeta l) >>= \case
    Just meta -> pure (Right meta)
    Nothing -> case mctx of
      Nothing -> pure (Left EInternal)
      Just ctx -> do
        attempted <- readIORef (rcMetaLoadAttempted l)
        if attempted
          then pure (Left EInternal)
          else do
            writeIORef (rcMetaLoadAttempted l) True
            readAddressReplayCacheMeta ctx.dao (itemKeyAddress ctx.key) >>= \case
              Right meta -> Right meta <$ writeIORef (rcMeta l) (Just meta)
              Left ENotFound -> do
                let empty = ReplayCacheMetadata {size = 0, heights = V.empty}
                Right empty <$ writeIORef (rcMeta l) (Just empty)
              Left e -> pure (Left e)

-- The metadata's heights at or after the block's: the ones still alive.
liveHeights :: ReplayCacheMetadata -> BlockHeight -> [ReplayCacheHeightCount]
liveHeights meta height = dropWhile (\(h :: ReplayCacheHeightCount) -> h.height < height) (V.toList meta.heights)

prunedHeights :: ReplayCacheMetadata -> BlockHeight -> [ReplayCacheHeightCount]
prunedHeights meta height = takeWhile (\(h :: ReplayCacheHeightCount) -> h.height < height) (V.toList meta.heights)

-- | The nonces stored for a height, loaded on first use.  A height with no
-- row is new, and counts against the cap on live heights.  That cap covers
-- unexpired heights only: expired ones are pruned at block close, and if
-- they counted here a cache full of them would refuse the very change that
-- triggers their removal.
getBase :: ReplayCacheLock -> LockContext -> BlockHeight -> IO (HogDbStatus ActiveHeight)
getBase l ctx height = do
  bases <- readIORef (rcBases l)
  case M.lookup height bases of
    Just base -> pure (Right base)
    Nothing ->
      readAddressReplayCacheData ctx.dao (itemKeyAddress ctx.key) height >>= \case
        Right stored -> Right <$> install stored
        Left ENotFound ->
          getMeta l (Just ctx) >>= \case
            Left e -> pure (Left e)
            Right meta -> do
              pending <- readIORef (rcPendingNewHeights l)
              if length (liveHeights meta ctx.blockHeight) + fromIntegral pending + 1 > kReplayCacheHeightsMaxLen
                then conflict ctx DbConflictCode'CapacityExceeded
                else do
                  writeIORef (rcPendingNewHeights l) (pending + 1)
                  Right <$> install ReplayCacheData {nonces = V.empty}
        Left e -> pure (Left e)
  where
    install stored = do
      base <- ActiveHeight stored <$> newIORef 0
      modifyIORef' (rcBases l) (M.insert height base)
      pure base

-- A uniquifier as one 128-bit number: the expiry height's bits above the
-- nonce.
pack :: Uniquifier -> Integer
pack u = (toInteger (fromIntegral u.block_expiry_height :: Word64) `shiftL` 64) .|. toInteger u.nonce

unpack :: Integer -> Uniquifier
unpack v =
  Uniquifier
    { block_expiry_height = fromIntegral (fromInteger (v `shiftR` 64) :: Word64) :: Int64
    , nonce = fromInteger (v .&. 0xffffffffffffffff)
    }

-- The C++ conflict set cannot store three values, which it uses to mark
-- slot states: zero, all ones, and all ones less one.  A uniquifier that
-- packs to one of them is refused as a replay.
reserved :: Integer -> Bool
reserved v = v == 0 || v == allOnes || v == allOnes - 1
  where
    allOnes = (1 `shiftL` 128) - 1

tryAtomicChangeLock :: ReplayCacheLock -> Maybe ReplayCacheIt -> Maybe ReplayCacheIt -> LockContext -> IO (HogDbStatus Int128)
tryAtomicChangeLock l before after ctx = case (before, after) of
  -- No transaction adds to a replay cache twice.
  (Just _, Just _) -> conflict ctx DbConflictCode'ReplayProtection
  (Nothing, Nothing) -> panicIO "CHECK failed: a replay cache lock request names a change"
  -- Take back an addition (its transaction aborted).
  (Just b, Nothing) -> do
    let u = replayAddition b
    getBase l ctx u.block_expiry_height >>= \case
      Left _ -> pure (Left EInternal)
      Right base -> do
        modifyIORef' (rcConflicts l) (S.delete (pack u))
        modifyIORef' (ahPendingAdditions base) (subtract 1)
        pure (Right 0)
  (Nothing, Just a) -> do
    let addition = replayAddition a
    if addition.block_expiry_height < ctx.blockHeight
      then do
        trace ("attempted to consume " ++ show addition.block_expiry_height ++ "." ++ show addition.nonce ++ " at height " ++ show ctx.blockHeight)
        conflict ctx DbConflictCode'ReplayProtection
      else
        getBase l ctx addition.block_expiry_height >>= \case
          Left e -> pure (Left e)
          Right base
            | sortedElem addition.nonce (ahData base).nonces -> do
                trace ("attempted to consume " ++ show addition.block_expiry_height ++ "." ++ show addition.nonce ++ " but it was already the base cache")
                conflict ctx DbConflictCode'ReplayProtection
            | otherwise -> do
                additions <- readIORef (ahPendingAdditions base)
                let stored = V.length (ahData base).nonces
                    -- The C++ sum is unsigned, so a negative count wraps.
                    wanted = fromIntegral stored + fromIntegral additions + 1 :: Word64
                if wanted > kReplayCacheNoncesMaxLen
                  then conflict ctx DbConflictCode'CapacityExceeded
                  else do
                    conflicts <- readIORef (rcConflicts l)
                    let packed = pack addition
                    -- Either another transaction of this block already
                    -- claimed the uniquifier, or it is one the set cannot
                    -- hold; both are invalid replay input.
                    if reserved packed || S.member packed conflicts
                      then conflict ctx DbConflictCode'ReplayProtection
                      else do
                        writeIORef (ahPendingAdditions base) (additions + 1)
                        writeIORef (rcConflicts l) (S.insert packed conflicts)
                        getMeta l (Just ctx) >>= \case
                          Left e -> pure (Left e)
                          -- Reserved against the snapshot's size.  The
                          -- credit for pruned entries is applied only when
                          -- a change commits, so that several transactions
                          -- cannot all spend the same future refund.
                          Right meta -> pure (Right (Cost.replayCacheCost ctx.costModel (sizePlusOne meta)))
  where
    -- The C++ adds in signed arithmetic and converts the sum to size_t.
    sizePlusOne (meta :: ReplayCacheMetadata) = toInteger (fromIntegral (meta.size + 1) :: Word64)

-- Membership in a sorted vector.
sortedElem :: Word64 -> V.Vector Word64 -> Bool
sortedElem x v = go 0 (V.length v)
  where
    go lo hi
      | lo >= hi = False
      | otherwise =
          let mid = (lo + hi) `div` 2
           in case compare (v V.! mid) x of
                EQ -> True
                LT -> go (mid + 1) hi
                GT -> go lo mid

-- | Charge for one committed addition.  Reservations are not commits: an
-- addition reserved in this block may still abort.  So it is the count of
-- /committed/ additions that decides which commit realises the move from
-- the snapshot's cost to the cost after pruning; every later commit pays
-- for growth from the size already committed.
commitChange :: ReplayCacheLock -> Int128 -> LockContext -> IO Int128
commitChange l snapshotCost ctx = do
  meta <-
    getMeta l Nothing >>= \case
      Right m -> pure m
      Left _ -> panicIO "CHECK failed: replay cache metadata is loaded before a commit"
  let size = fromIntegral meta.size :: Word64
  pruned <-
    readIORef (rcPrunedCount l) >>= \case
      Just p -> pure p
      Nothing -> do
        let p = sum [fromIntegral h.nonce_count | (h :: ReplayCacheHeightCount) <- prunedHeights meta ctx.blockHeight] :: Word64
        check (p <= size) "pruned replay cache entries do not exceed the cache's size"
        p <$ writeIORef (rcPrunedCount l) (Just p)
  committedBefore <- readIORef (rcCommittedAdditions l)
  writeIORef (rcCommittedAdditions l) (committedBefore + 1)
  let sizeBefore = size - pruned + committedBefore
      sizeAfter = sizeBefore + 1
      previousCost
        | committedBefore == 0 = snapshotCost
        | otherwise = Cost.replayCacheCost ctx.costModel (toInteger sizeBefore)
  check (sizeAfter > 0) "a replay cache holds its committed addition"
  pure (Cost.replayCacheCost ctx.costModel (toInteger sizeAfter) - previousCost)

-- The union of two sorted lists, as @std::set_union@ forms it: an element
-- present in both appears once.
setUnion :: Ord a => [a] -> [a] -> [a]
setUnion [] ys = ys
setUnion xs [] = xs
setUnion (x : xs) (y : ys) = case compare x y of
  LT -> x : setUnion xs (y : ys)
  GT -> y : setUnion (x : xs) ys
  EQ -> x : setUnion xs ys

-- | The nonces a height's row holds after this block: the ones it had plus
-- the ones the block's transactions reserved for that height.  (Block close
-- works this out for every touched height at once; this is the same answer
-- for one, for tests.)
buildResult :: ReplayCacheLock -> LockContext -> BlockHeight -> IO (HogDbStatus ReplayCacheData)
buildResult l ctx height = do
  check (height >= ctx.blockHeight) "a replay cache row is built for a height that has not passed"
  getBase l ctx height >>= \case
    Left e -> pure (Left e)
    Right base -> do
      additions <- sort . map unpack . S.toList <$> readIORef (rcConflicts l)
      let added = [u.nonce | (u :: Uniquifier) <- additions, u.block_expiry_height == height]
      pure (Right ReplayCacheData {nonces = V.fromList (setUnion (V.toList (ahData base).nonces) added)})

stageCommittedChanges :: ReplayCacheLock -> LockContext -> Writer -> IO (HogDbStatus ())
stageCommittedChanges l ctx w = do
  check (isReplayCache ctx.key) "a ReplayCacheLock guards a replay cache key"
  meta <-
    getMeta l Nothing >>= \case
      Right m -> pure m
      Left _ -> panicIO "CHECK failed: replay cache metadata is loaded before block close"
  bases <- readIORef (rcBases l)
  additions <- sort . map unpack . S.toList <$> readIORef (rcConflicts l)
  let addr = itemKeyAddress ctx.key
      pruned = prunedHeights meta ctx.blockHeight
      kept = liveHeights meta ctx.blockHeight
  -- Heights that have passed go, rows and all.
  forM_ pruned $ \(h :: ReplayCacheHeightCount) -> ChangeSet.remove w (makeReplayCacheDataKey addr h.height)
  -- Each height this block touched gets its row rewritten: the nonces it
  -- had plus the block's additions.  A height whose only reservation was
  -- aborted is left out, so that no empty row or zero count is persisted.
  let addedAt = M.fromListWith (++) [(u.block_expiry_height, [u.nonce]) | (u :: Uniquifier) <- reverse additions]
  touched <- forM (M.toList bases) $ \(height, base) -> do
    check (height >= ctx.blockHeight) "a touched replay cache height has not passed"
    let nonces = setUnion (V.toList (ahData base).nonces) (M.findWithDefault [] height addedAt)
    unless (null nonces) $
      ChangeSet.put w (makeReplayCacheDataKey addr height) 0 (encode ReplayCacheData {nonces = V.fromList nonces})
    pure (height, length nonces)
  let touchedHeights = M.fromList touched
      untouched = [h | (h :: ReplayCacheHeightCount) <- kept, not (M.member h.height touchedHeights)]
      rewritten = [ReplayCacheHeightCount {height = h, nonce_count = fromIntegral n} | (h, n) <- touched, n > 0]
      heights = mergeByHeight untouched rewritten
      prunedCount = sum [toInteger h.nonce_count | (h :: ReplayCacheHeightCount) <- pruned]
      newSize = fromInteger (toInteger meta.size - prunedCount + toInteger (length additions)) :: Int64
  ChangeSet.put w (makeAddressKey addr PrefixReplayCache) 0 (encode ReplayCacheMetadata {size = newSize, heights = V.fromList heights})
  pure (Right ())
  where
    mergeByHeight [] ys = ys
    mergeByHeight xs [] = xs
    mergeByHeight (x : xs) (y : ys)
      | (x :: ReplayCacheHeightCount).height < (y :: ReplayCacheHeightCount).height = x : mergeByHeight xs (y : ys)
      | otherwise = y : mergeByHeight (x : xs) ys
