-- | The data access object for hog_db's persistent state
-- (@hog_db/hog_db_dao.h@): typed reads and writes over the rows "Hogdb.Store"
-- lays out, hiding how each kind of object is keyed and encoded.
module Hogdb.Dao
  ( Dao
  , newDao
  , daoStore
    -- * Change sets
  , createChangeSet
  , apply
  , commit
  , commitAndSnapshot
  , snapshotRecommended
  , diskBytesWritten
    -- * Invariants
  , Invariant (..)
  , installInvariants
  , clearInvariants
  , checkInvariants
    -- * State hash
  , forEachStateItem
  , computeFullDbHash
    -- * Global rows
  , readDbTip
  , writeDbTip
  , readCostModel
  , writeCostModel
    -- * Address rows
  , readAddressBalance
  , writeAddressBalance
  , readAddressAverageNativeTokenAge
  , writeAddressAverageNativeTokenAge
  , readAddressAuthData
  , writeAddressAuthData
  , readAddressMetadata
  , writeAddressMetadata
  , readAddressReplayCacheMeta
  , writeAddressReplayCacheMeta
  , readAddressReplayCacheData
  , writeAddressReplayCacheData
  , removeAddressReplayCacheData
    -- * Retrocausal queues
  , readRetrocausalQueueBlock
  , writeRetrocausalQueueBlock
  , removeRetrocausalQueueBlock
  , readRetrocausalQueueMetadata
  , writeRetrocausalQueueMetadata
  , removeRetrocausalQueueMetadata
  , kMaxRetrocausalQueueLiveEntries
  , kRetrocausalQueueLiveEntriesHardCap
    -- * Contract code
  , readContractCode
  , writeContractCode
  , readContractRefcount
  , writeContractRefcount
    -- * Items
  , readNNInt128
  , writeNNInt128
  , readBytes
  , writeBytes
  , readContractDataItem
  , getItemType
  , removeItem
  , ItemLockCacheData (..)
  , getChargedStorageCostAndCacheData
    -- * Encoding shared with the locks
  , nativeTokenAgeValue
  ) where

import Control.Concurrent
import Control.Exception (SomeException, throwIO, try)
import Control.Monad
import Data.ByteString qualified as BS
import Data.HashSet qualified as HS
import Data.IORef
import Data.Map.Strict qualified as M
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Base.Bytes (encodeHex)
import Hogd.Base.Int128
import Hogd.Base.Log
import Hogd.Base.Panic
import Hogd.Crypto.LtHash16 qualified as LtHash
import Hogd.Protocol
import Hogdb.ChangeSet (ChangeSet, MaterializedChange (..), changeKey, dbHashFromLtHash, newChangeSet, stagedChanges)
import Hogdb.Debug
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.StorageCost qualified as Cost
import Hogdb.Store
import Hogdb.Types
import Hogdb.XdrUtil

-- | A check run over the rows a block changes, in debug mode only.
data Invariant = Invariant
  { invLogItemChange :: ByteString -> HogDbStatus DBItem -> HogDbStatus DBItem -> IO ()
    -- ^ Told of each row's content before and after a change.
  , invCheck :: IO Bool
    -- ^ Whether the invariant held over everything logged.
  }

data Dao = Dao
  { daoStore_ :: !Store
  , daoInvariants :: !(IORef [Invariant])
  }

newDao :: Store -> IO Dao
newDao store = Dao store <$> newIORef []

-- | Direct access to the rows.
daoStore :: Dao -> Store
daoStore = daoStore_

createChangeSet :: Dao -> Bool -> IO ChangeSet
createChangeSet dao = newChangeSet (daoStore_ dao)

-- | Persist all pending changes; returns the commit's LSN.
commit :: Dao -> IO (HogDbStatus Word64)
commit = storeCommit . daoStore_

commitAndSnapshot :: Dao -> IO (HogDbStatus Word64)
commitAndSnapshot = storeCommitAndSnapshot . daoStore_

snapshotRecommended :: Dao -> IO Bool
snapshotRecommended = storeSnapshotRecommended . daoStore_

diskBytesWritten :: Dao -> IO Int
diskBytesWritten = storeDiskBytesWritten . daoStore_

installInvariants :: Dao -> [Invariant] -> IO ()
installInvariants dao invs = do
  current <- readIORef (daoInvariants dao)
  check (null current) "invariants are already installed"
  writeIORef (daoInvariants dao) invs

clearInvariants :: Dao -> IO ()
clearInvariants dao = writeIORef (daoInvariants dao) []

-- | Run the installed invariants, stopping at the first that fails, and
-- uninstall them.
checkInvariants :: Dao -> IO Bool
checkInvariants dao = do
  invs <- atomicModifyIORef' (daoInvariants dao) (\i -> ([], i))
  let go [] = pure True
      go (i : rest) = do
        ok <- invCheck i
        if ok then go rest else pure False
  go invs

-- The row before a write, when some invariant wants to compare.
beforeItem :: Dao -> ByteString -> IO (Maybe (HogDbStatus DBItem))
beforeItem dao key = do
  invs <- readIORef (daoInvariants dao)
  if null invs then pure Nothing else Just <$> storeGet (daoStore_ dao) key

invariantsPost :: Dao -> ByteString -> Maybe (HogDbStatus DBItem) -> IO ()
invariantsPost dao key before = do
  invs <- readIORef (daoInvariants dao)
  unless (null invs) $ case before of
    Nothing -> panicIO "invariants installed in the middle of a write"
    Just b -> do
      after <- storeGet (daoStore_ dao) key
      forM_ invs (\i -> invLogItemChange i key b after)

-- A put or remove bracketed by the invariant feed.
tracked :: Dao -> ByteString -> IO (HogDbStatus ()) -> IO (HogDbStatus ())
tracked dao key write = do
  before <- beforeItem dao key
  r <- write
  invariantsPost dao key before
  pure r

-- | Apply every staged change to the database.  The writers' lists go in
-- parallel, in no fixed order, which is sound because each key is staged at
-- most once (locks own disjoint rows); debug mode verifies that.
apply :: Dao -> ChangeSet -> IO (HogDbStatus ())
apply dao changes = do
  lists <- stagedChanges changes
  debug_ <- debugChecks
  when debug_ $ do
    let step seen c
          | HS.member (changeKey c) seen = panic ("ChangeSet staged key " ++ encodeHex (changeKey c) ++ " twice")
          | otherwise = HS.insert (changeKey c) seen
    void (evaluateSet (foldl step HS.empty (concat lists)))
  hadError <- newIORef False
  let applyOne c = do
        before <- beforeItem dao (changeKey c)
        r <- case c of
          MPut k ty v -> storePut (daoStore_ dao) k ty v
          MRemove k -> storeRemove (daoStore_ dao) k
        case r of
          Left _ -> writeIORef hadError True >> pure False
          Right () -> invariantsPost dao (changeKey c) before >> pure True
      applyList [] = pure ()
      applyList (c : rest) = do
        failed <- readIORef hadError
        unless failed $ do
          ok <- applyOne c
          when ok (applyList rest)
  inParallel (map applyList lists)
  failed <- readIORef hadError
  pure (if failed then Left EInternal else Right ())
  where
    evaluateSet s = HS.size s `seq` pure s

-- Run the actions on threads of their own and wait for all of them,
-- rethrowing the first exception.
inParallel :: [IO ()] -> IO ()
inParallel [] = pure ()
inParallel [one] = one
inParallel actions = do
  dones <- forM actions $ \act -> do
    done <- newEmptyMVar
    _ <- forkIO (try act >>= putMVar done)
    pure done
  outcomes <- mapM takeMVar dones
  forM_ outcomes $ \case
    Left (e :: SomeException) -> throwIO e
    Right () -> pure ()

-- | Visit, possibly from several threads at once, every row that belongs to
-- the state hash.
forEachStateItem :: Dao -> (ByteString -> Word8 -> ByteString -> IO ()) -> IO ()
forEachStateItem dao fn =
  storeGetEachParallel (daoStore_ dao) $ \key ty value -> when (isStateItem key) (fn key ty value)

-- | The state hash, computed from scratch over every state row.
computeFullDbHash :: Dao -> IO StorageLongHash
computeFullDbHash dao = do
  -- One accumulator per visiting thread, so hashing takes no lock.
  perThread <- newIORef M.empty
  forEachStateItem dao $ \key ty value -> do
    me <- myThreadId
    known <- M.lookup me <$> readIORef perThread
    acc <- case known of
      Just a -> pure a
      Nothing -> do
        a <- LtHash.newM
        atomicModifyIORef' perThread (\m -> (M.insert me a m, ()))
        pure a
    LtHash.addItemM acc key ty value
  partials <- mapM LtHash.freeze . M.elems =<< readIORef perThread
  pure (dbHashFromLtHash (mconcat partials))

--------------------------------------------------------------------------------
-- Decoding stored rows

-- A stored row that does not decode is an internal error, as in the C++.
decodeRow :: Xdr a => ByteString -> HogDbStatus a
decodeRow raw = either (const (Left EInternal)) Right (decode raw)

decodeRowWith :: Get a -> ByteString -> HogDbStatus a
decodeRowWith g raw = either (const (Left EInternal)) Right (decodeWith g raw)

readTyped :: Xdr a => Dao -> ByteString -> Word8 -> IO (HogDbStatus a)
readTyped dao key ty = (>>= decodeRow) <$> storeGetIfType (daoStore_ dao) key ty

kGlobalTipKey, kGlobalCostModelKey :: ByteString
kGlobalTipKey = "<DBTIP"
kGlobalCostModelKey = "<COSTMODEL"

readDbTip :: Dao -> IO (HogDbStatus DbTip)
readDbTip dao = readTyped dao kGlobalTipKey 0

writeDbTip :: Dao -> DbTip -> IO (HogDbStatus ())
writeDbTip dao tip = storePut (daoStore_ dao) kGlobalTipKey 0 (encode tip)

readCostModel :: Dao -> IO (HogDbStatus StorageCostModel)
readCostModel dao = fmap Cost.fromXdr <$> readTyped dao kGlobalCostModelKey 0

-- | The cost model is written once, at genesis; changing it is unsupported.
writeCostModel :: Dao -> StorageCostModel -> IO (HogDbStatus ())
writeCostModel dao model = do
  existing <- storeGet (daoStore_ dao) kGlobalCostModelKey
  case existing of
    Right _ -> do
      logError "Multiple versions or changing cost models not supported yet"
      pure (Left EInternal)
    Left _ -> storePut (daoStore_ dao) kGlobalCostModelKey 0 (encode (Cost.toXdr model))

--------------------------------------------------------------------------------
-- Address rows

readAddressBalance :: Dao -> Address -> IO (HogDbStatus Int128)
readAddressBalance dao addr =
  fmap int128FromXdrBytes
    <$> storeGetIfTypeSized (daoStore_ dao) (makeAddressKey addr PrefixBalance) kNNInt128 int128XdrSize

writeAddressBalance :: Dao -> Address -> Int128 -> IO (HogDbStatus ())
writeAddressBalance dao addr val =
  let key = makeAddressKey addr PrefixBalance
   in tracked dao key (storePut (daoStore_ dao) key kNNInt128 (int128ToXdrBytes val))

-- | The stored form of a native-token-age row: the XDR of the struct without
-- its leading address, which the key already carries.  A copy in the value
-- could drift from the key on untrusted disk state.
nativeTokenAgeValue :: NativeTokenAge -> ByteString
nativeTokenAgeValue age = BS.drop kAddressSize (encode age)

readAddressAverageNativeTokenAge :: Dao -> Address -> IO (HogDbStatus NativeTokenAge)
readAddressAverageNativeTokenAge dao addr = do
  raw <- storeGetIfType (daoStore_ dao) (makeAddressKey addr PrefixNativeTokenAge) 0
  pure $ do
    stored <- raw
    -- Only the address-less layout is accepted; any other size is corrupt.
    when (BS.length stored /= nativeTokenAgeValueSize) (Left ECorruption)
    decodeRow (addressBytes addr <> stored)

-- Three 128-bit amounts and three heights.
nativeTokenAgeValueSize :: Int
nativeTokenAgeValueSize = kNativeTokenAgeNumGroups * 16 + kNativeTokenAgeNumGroups * 8

writeAddressAverageNativeTokenAge :: Dao -> NativeTokenAge -> IO (HogDbStatus ())
writeAddressAverageNativeTokenAge dao age =
  let key = makeAddressKey (mkAddress age.address) PrefixNativeTokenAge
   in tracked dao key (storePut (daoStore_ dao) key 0 (nativeTokenAgeValue age))

readAddressAuthData :: Dao -> Address -> IO (HogDbStatus AddressAuthData)
readAddressAuthData dao addr = readTyped dao (makeAddressKey addr PrefixAddressAuthData) 0

writeAddressAuthData :: Dao -> Address -> AddressAuthData -> IO (HogDbStatus ())
writeAddressAuthData dao addr auth =
  let key = makeAddressKey addr PrefixAddressAuthData
   in tracked dao key (storePut (daoStore_ dao) key 0 (encode auth))

-- XDR decodes enums by cast, so only this check keeps a corrupt row's
-- contract type from reaching the panic in the deployment cost.
validateAddressMetadata :: DeployedContractHash -> IO (HogDbStatus DeployedContractHash)
validateAddressMetadata h
  | h.contract_type `elem` [ContractType'kNative, ContractType'kMockTest, ContractType'kRv32] = pure (Right h)
  | otherwise = do
      logError ("corrupt address metadata: contract_type " ++ show (discToInteger h.contract_type))
      pure (Left ECorruption)

-- hash (32) + contract_size (4) + contract_type (4)
deployedContractHashSize :: Int
deployedContractHashSize = 40

readAddressMetadata :: Dao -> Address -> IO (HogDbStatus DeployedContractHash)
readAddressMetadata dao addr = do
  raw <- storeGetIfTypeSized (daoStore_ dao) (makeAddressKey addr PrefixAddressMetadata) 0 deployedContractHashSize
  case raw >>= decodeRow of
    Left e -> pure (Left e)
    Right h -> validateAddressMetadata h

writeAddressMetadata :: Dao -> Address -> DeployedContractHash -> IO (HogDbStatus ())
writeAddressMetadata dao addr h =
  let key = makeAddressKey addr PrefixAddressMetadata
   in tracked dao key (storePut (daoStore_ dao) key 0 (encode h))

readAddressReplayCacheMeta :: Dao -> Address -> IO (HogDbStatus ReplayCacheMetadata)
readAddressReplayCacheMeta dao addr = readTyped dao (makeAddressKey addr PrefixReplayCache) 0

writeAddressReplayCacheMeta :: Dao -> Address -> ReplayCacheMetadata -> IO (HogDbStatus ())
writeAddressReplayCacheMeta dao addr meta =
  let key = makeAddressKey addr PrefixReplayCache
   in tracked dao key (storePut (daoStore_ dao) key 0 (encode meta))

readAddressReplayCacheData :: Dao -> Address -> BlockHeight -> IO (HogDbStatus ReplayCacheData)
readAddressReplayCacheData dao addr height = readTyped dao (makeReplayCacheDataKey addr height) 0

writeAddressReplayCacheData :: Dao -> Address -> BlockHeight -> ReplayCacheData -> IO (HogDbStatus ())
writeAddressReplayCacheData dao addr height dat =
  let key = makeReplayCacheDataKey addr height
   in tracked dao key (storePut (daoStore_ dao) key 0 (encode dat))

removeAddressReplayCacheData :: Dao -> Address -> BlockHeight -> IO (HogDbStatus ())
removeAddressReplayCacheData dao addr height =
  let key = makeReplayCacheDataKey addr height
   in tracked dao key (storeRemove (daoStore_ dao) key)

--------------------------------------------------------------------------------
-- Retrocausal queues

-- | No inserts are admitted once a queue's committed size has reached this.
kMaxRetrocausalQueueLiveEntries :: Word64
kMaxRetrocausalQueueLiveEntries = fromIntegral (maxBound :: Int64) - kRetrocausalQueueBlockEntriesMaxLen

-- | Within one block a queue may overshoot the bound above by one block of
-- inserts, which gives the ceiling on any value legitimately persisted.  It
-- keeps every admissible count inside the signed 64-bit domain the storage
-- cost arithmetic uses.
kRetrocausalQueueLiveEntriesHardCap :: Word64
kRetrocausalQueueLiveEntriesHardCap = kMaxRetrocausalQueueLiveEntries + kRetrocausalQueueBlockEntriesMaxLen

-- Reject metadata the queue lock could never have written: unchecked, it
-- reaches fatal checks, signed cost arithmetic, or wrapping block numbers.
validateRcqMetadata :: RetrocausalQueueMetadata -> IO (HogDbStatus RetrocausalQueueMetadata)
validateRcqMetadata meta
  | consistent = pure (Right meta)
  | otherwise = do
      logError $
        "corrupt RCQ metadata: live_entries "
          ++ show meta.live_entries
          ++ ", max_live_block_num "
          ++ show meta.max_live_block_num
          ++ ", max_fully_consumed_block_number "
          ++ show consume.max_fully_consumed_block_number
          ++ ", partial_consumed_number "
          ++ show consume.partial_consumed_number
      pure (Left ECorruption)
  where
    consume = meta.consume_state
    consistent =
      meta.live_entries <= kRetrocausalQueueLiveEntriesHardCap
        && consume.max_fully_consumed_block_number <= meta.max_live_block_num
        && meta.max_live_block_num < maxBound
        && ( if consume.max_fully_consumed_block_number == meta.max_live_block_num
              then consume.partial_consumed_number == 0
              else consume.partial_consumed_number <= kRetrocausalQueueBlockEntriesMaxLen
           )

readRetrocausalQueueBlock :: Dao -> ItemKey -> Word64 -> IO (HogDbStatus RetrocausalQueueBlock)
readRetrocausalQueueBlock dao key blockNumber = do
  raw <- storeGetIfType (daoStore_ dao) (makeRetrocausalQueueBlockKey key blockNumber) 0
  case raw >>= decodeRow of
    Left e -> pure (Left e)
    Right (block :: RetrocausalQueueBlock)
      -- Staging writes a block under its own number with between one and the
      -- maximum number of entries; anything else is corrupt.
      | block.block_number /= blockNumber
          || V.null block.entries
          || V.length block.entries > kRetrocausalQueueBlockEntriesMaxLen -> do
          logError $
            "corrupt RCQ block "
              ++ show blockNumber
              ++ ": block_number "
              ++ show block.block_number
              ++ ", "
              ++ show (V.length block.entries)
              ++ " entries"
          pure (Left ECorruption)
      | otherwise -> pure (Right block)

-- Queue blocks are not fed to the invariants: the metadata row is.
writeRetrocausalQueueBlock :: Dao -> ItemKey -> RetrocausalQueueBlock -> IO (HogDbStatus ())
writeRetrocausalQueueBlock dao key block =
  storePut (daoStore_ dao) (makeRetrocausalQueueBlockKey key block.block_number) 0 (encode block)

removeRetrocausalQueueBlock :: Dao -> ItemKey -> Word64 -> IO (HogDbStatus ())
removeRetrocausalQueueBlock dao key blockNumber =
  storeRemove (daoStore_ dao) (makeRetrocausalQueueBlockKey key blockNumber)

readRetrocausalQueueMetadata :: Dao -> ItemKey -> IO (HogDbStatus RetrocausalQueueMetadata)
readRetrocausalQueueMetadata dao key = do
  raw <- storeGetIfType (daoStore_ dao) (makeContractDataKey key) kRetrocausalQueue
  case raw >>= decodeRow of
    Left e -> pure (Left e)
    Right meta -> validateRcqMetadata meta

writeRetrocausalQueueMetadata :: Dao -> ItemKey -> RetrocausalQueueMetadata -> IO (HogDbStatus ())
writeRetrocausalQueueMetadata dao key meta =
  let dbKey = makeContractDataKey key
   in tracked dao dbKey (storePut (daoStore_ dao) dbKey kRetrocausalQueue (encode meta))

removeRetrocausalQueueMetadata :: Dao -> ItemKey -> IO (HogDbStatus ())
removeRetrocausalQueueMetadata dao key =
  let dbKey = makeContractDataKey key
   in tracked dao dbKey (storeRemove (daoStore_ dao) dbKey)

--------------------------------------------------------------------------------
-- Contract code

-- | The serialized contract stored under a code hash, whichever layout it
-- was written in.
readContractCode :: Dao -> SHA256Hash -> IO (HogDbStatus ByteString)
readContractCode dao h = do
  let key = makeContractCodeKey h
      store = daoStore_ dao
  found <- storeGet store key
  case found of
    Left e -> pure (Left e)
    Right item
      | itemType item == kContractCodeInline -> pure (Right (itemValue item))
      | itemType item /= kContractCodeChunkedHead -> pure (Left ECorruption)
      | otherwise -> case decodeRowWith getWord32 (itemValue item) of
          Left _ -> pure (Left ECorruption)
          Right total32 -> do
            let total = fromIntegral total32 :: Int
                chunkCount = (total + kContractCodeChunkPayloadSize - 1) `div` kContractCodeChunkPayloadSize
            -- A head for a row that would fit inline, or one needing more
            -- chunks than a one-byte index addresses, is malformed.
            if itemFits (BS.length key) total || chunkCount > 255
              then pure (Left ECorruption)
              else do
                chunks <- forM [0 .. chunkCount - 1] $ \i -> do
                  let len = min kContractCodeChunkPayloadSize (total - i * kContractCodeChunkPayloadSize)
                  storeGetIfTypeSized store (makeContractCodeChunkKey h (fromIntegral i)) kContractCodeChunk len
                pure (either (const (Left ECorruption)) (Right . BS.concat) (sequence chunks))

writeContractCode :: Dao -> SHA256Hash -> ByteString -> IO (HogDbStatus ())
writeContractCode dao h buf = go (contractCodeItems h buf)
  where
    go [] = pure (Right ())
    go ((k, ty, v) : rest) =
      storePut (daoStore_ dao) k ty v >>= \case
        Left e -> pure (Left e)
        Right () -> go rest

-- | How many addresses are deployed with this code: zero when there is no
-- row.
readContractRefcount :: Dao -> SHA256Hash -> IO (HogDbStatus Word64)
readContractRefcount dao h = do
  found <- storeGet (daoStore_ dao) (makeContractRefcountKey h)
  pure $ case found of
    Left ENotFound -> Right 0
    Left e -> Left e
    -- Only hog_db writes these rows, so a wrong type or width is corruption.
    Right item -> contractRefcountFromItem (itemType item) (itemValue item)

-- | Store a count; a count of zero removes the row.
writeContractRefcount :: Dao -> SHA256Hash -> Word64 -> IO (HogDbStatus ())
writeContractRefcount dao h count =
  let key = makeContractRefcountKey h
   in tracked dao key $
        if count == 0
          then storeRemove (daoStore_ dao) key
          else storePut (daoStore_ dao) key kContractRefcount (contractRefcountToBytes count)

--------------------------------------------------------------------------------
-- Items

readNNInt128 :: Dao -> ItemKey -> IO (HogDbStatus Int128)
readNNInt128 dao key
  | isAddressBalance key = readAddressBalance dao (itemKeyAddress key)
  | otherwise =
      fmap int128FromXdrBytes
        <$> storeGetIfTypeSized (daoStore_ dao) (makeContractDataKey key) kNNInt128 int128XdrSize

writeNNInt128 :: Dao -> ItemKey -> Int128 -> IO (HogDbStatus ())
writeNNInt128 dao key val
  | isAddressBalance key = writeAddressBalance dao (itemKeyAddress key) val
  | otherwise =
      let dbKey = makeContractDataKey key
       in tracked dao dbKey (storePut (daoStore_ dao) dbKey kNNInt128 (int128ToXdrBytes val))

readBytes :: Dao -> ItemKey -> IO (HogDbStatus ByteString)
readBytes dao key = storeGetIfType (daoStore_ dao) (makeContractDataKey key) kBytes

writeBytes :: Dao -> ItemKey -> ByteString -> IO (HogDbStatus ())
writeBytes dao key buf =
  let dbKey = makeContractDataKey key
   in tracked dao dbKey (storePut (daoStore_ dao) dbKey kBytes buf)

notContractData :: ItemKey -> IO (HogDbStatus a)
notContractData key = do
  logError ("item key is not contract data: " ++ show (itemKeyType key))
  pure (Left EInternal)

getItemType :: Dao -> ItemKey -> IO (HogDbStatus Word8)
getItemType dao key
  | isContractData key = storeGetType (daoStore_ dao) (makeContractDataKey key)
  | otherwise = notContractData key

-- | A contract data item of any type.
readContractDataItem :: Dao -> ItemKey -> IO (HogDbStatus DBItem)
readContractDataItem dao key
  | isContractData key = storeGet (daoStore_ dao) (makeContractDataKey key)
  | otherwise = notContractData key

removeItem :: Dao -> ItemKey -> IO (HogDbStatus ())
removeItem dao key
  | isContractData key = removeAt (makeContractDataKey key)
  | isAddressAuthData key = removeAt (makeAddressKey (itemKeyAddress key) PrefixAddressAuthData)
  | otherwise = do
      logError ("unhandled item key type in remove_item: " ++ show (itemKeyType key))
      pure (Left EInternal)
  where
    removeAt dbKey = tracked dao dbKey (storeRemove (daoStore_ dao) dbKey)

-- | What an item lock remembers about an item's value at the start of the
-- block, so it need not be read again for each request.
data ItemLockCacheData
  = CacheNone
  | -- | A balance, or 'Nothing' when the address has none.
    CachedBalance !(Maybe Int128)
  | CachedNNInt128Base !Int128
  | -- | A retrocausal queue.  Nothing is cached; the tag lets the lock notice
    -- a change of type, which requires removing the queue's blocks.
    CachedRCQ
  deriving (Eq, Show)

-- | The storage cost already charged for an item as it stands in the
-- database, and what to cache about it.  'ENotFound' when the item does not
-- exist (a balance is never "not found": it is charged differently).
getChargedStorageCostAndCacheData :: Dao -> ItemKey -> StorageCostModel -> IO (HogDbStatus (Int128, ItemLockCacheData))
getChargedStorageCostAndCacheData dao key model = case itemKeyType key of
  KeyFreeNativeTokenBalance ->
    -- Not charged through the regular storage cost mechanism.
    readAddressBalance dao (itemKeyAddress key) >>= \case
      Right b -> pure (Right (0, CachedBalance (Just b)))
      Left ENotFound -> pure (Right (0, CachedBalance Nothing))
      Left e -> pure (Left e)
  KeyAddressAuthData ->
    readAddressAuthData dao (itemKeyAddress key) >>= \case
      Left e -> pure (Left e)
      Right auth ->
        let active = V.length (V.filter (/= Nothing) auth.public_keys)
         in pure (Right (Cost.authDataCost model active, CacheNone))
  KeyReplayCache ->
    readAddressReplayCacheMeta dao (itemKeyAddress key) >>= \case
      Left e -> pure (Left e)
      Right meta ->
        -- The C++ converts the signed size to size_t here.
        let size = toInteger (fromIntegral meta.size :: Word64)
         in pure (Right (Cost.replayCacheCost model size, CacheNone))
  KeyAddressMetadata ->
    storeGet (daoStore_ dao) (makeAddressKey (itemKeyAddress key) PrefixAddressMetadata) >>= \case
      Left _ -> pure (Left ENotFound)
      Right item -> case decode (itemValue item) of
        Left (XdrError e) -> do
          logError ("failed to deserialize deployed contract hash: " ++ e)
          pure (Left EInternal)
        Right h ->
          validateAddressMetadata h >>= \case
            Left e -> pure (Left e)
            Right ok -> pure (Right (Cost.deploymentCost model ok, CacheNone))
  KeyContractData ->
    storeGet (daoStore_ dao) (makeContractDataKey key) >>= \case
      Left e -> pure (Left e)
      Right item
        | itemType item == kNNInt128 -> do
            check (BS.length (itemValue item) == int128XdrSize) "stored nonnegative integer is 16 bytes"
            pure (Right (Cost.nnintCost model, CachedNNInt128Base (int128FromXdrBytes (itemValue item))))
        | itemType item == kBytes ->
            pure (Right (Cost.bytestringCost model (BS.length (itemValue item)), CacheNone))
        | itemType item == kRetrocausalQueue -> case decode (itemValue item) of
            Left (XdrError e) -> do
              logError ("failed to deserialize rcq metadata: " ++ e)
              pure (Left EInternal)
            Right meta ->
              validateRcqMetadata meta >>= \case
                Left e -> pure (Left e)
                Right ok ->
                  pure (Right (Cost.retrocausalQueueCost model (toInteger ok.live_entries), CachedRCQ))
        | otherwise -> do
            logError ("unknown item type loaded from db: key=" ++ show key ++ " type=" ++ show (itemType item))
            pure (Left EInternal)
  -- Not charged: storage for contracts is charged on the deployment rows,
  -- and outboxes are never written and carry no storage cost.
  KeyOutbox -> pure (Left ENotFound)
  KeyContractCode -> pure (Left ENotFound)
  KeyContractRefcount -> pure (Left ENotFound)
