-- | The data access object cases of @hog_db_test.cc@: contract code rows
-- and their chunking, contract reference counts, the typed reads and writes,
-- what an item lock caches about a row, and the bytes rows are persisted as.
module Test.HogDb.Dao1 (tests) where

import Control.Monad (forM_)
import Data.ByteString qualified as BS
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Base.Bytes (putBE32)
import Hogd.Base.Int128
import Hogd.Crypto.LtHash16 qualified as LtHash
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.ChangeSet (dbHashFromLtHash)
import Hogdb.Dao
import Hogdb.Genesis (kMaxSerializedContractBytes)
import Hogdb.ItemChange (mkNNInt128)
import Hogdb.ItemLock.Context (mkLockContext)
import Hogdb.ItemLock.NNInt128 qualified as NNInt128
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Status
import Hogdb.StorageCost qualified as Cost
import Hogdb.Store
import Hogdb.Types
import Hogdb.XdrUtil
import Test.HogDb.Support1
import Test.Tasty
import Test.Tasty.HUnit

-- A code hash that is zero but for its first two bytes.
codeHash :: [Word8] -> SHA256Hash
codeHash prefix = BS.pack prefix <> BS.replicate (32 - length prefix) 0

tests :: TestTree
tests =
  testGroup
    "DataAccessObject"
    [ testCase "ContractCodeChunkedRoundtrip" $
        withDb $ \dao -> do
          let sizes =
                [ maxInlineContractCodeSize -- largest inline row
                , maxInlineContractCodeSize + 1 -- smallest chunked row
                , 2 * kContractCodeChunkPayloadSize -- exact multiple of the chunk payload
                , 2 * kContractCodeChunkPayloadSize + 1 -- one byte into a final chunk
                , kMaxSerializedContractBytes -- largest row hog_db accepts
                ]
          forM_ (zip [0 ..] sizes) $ \(which, size) -> do
            let h = codeHash [0xC0, which]
                buf = makeCodeBytes size
            ok (writeContractCode dao h buf)
            ok (readContractCode dao h) >>= \code -> assertBool ("size " ++ show size) (code == buf)
            -- Writing the same row again is idempotent: a later transaction
            -- deploying the same contract stages it again.
            ok (writeContractCode dao h buf)
            ok (readContractCode dao h) >>= \code -> assertBool ("size " ++ show size) (code == buf)
    , -- Guards state hash compatibility: a row that fits one item keeps the
      -- layout from before chunking (type 0 at the 33-byte key, no chunks).
      testCase "ContractCodeSmallRowKeepsLegacyInlineLayout" $
        withDb $ \dao -> do
          let h = codeHash [0xC1]
          ok (writeContractCode dao h (makeCodeBytes 100))
          ok (storeGetType (daoStore dao) (makeContractCodeKey h)) >>= (@?= kContractCodeInline)
          storeGetType (daoStore dao) (makeContractCodeChunkKey h 0) >>= \r ->
            assertBool "no chunk row" (either (const True) (const False) r)
    , testCase "ContractCodeMissingChunkIsCorruption" $
        withDb $ \dao -> do
          let h = codeHash [0xC2]
          ok (writeContractCode dao h (makeCodeBytes kMaxSerializedContractBytes))
          ok (storeRemove (daoStore dao) (makeContractCodeChunkKey h 1))
          fails ECorruption (readContractCode dao h)
    , -- Each malformed head is refused before the reader sizes a buffer from
      -- it, so a hostile head cannot drive a huge allocation.
      testCase "ContractCodeTamperedHeadIsCorruption" $
        withDb $ \dao -> do
          let h = codeHash [0xC3]
              buf = makeCodeBytes kMaxSerializedContractBytes
              key = makeContractCodeKey h
              expectCorruptAfter ty value = do
                ok (storePut (daoStore dao) key ty value)
                fails ECorruption (readContractCode dao h)
          ok (writeContractCode dao h buf)
          -- Unknown head type byte.
          expectCorruptAfter 7 (putBE32 (fromIntegral (BS.length buf)))
          -- Chunked head describing a row small enough to be stored inline.
          expectCorruptAfter kContractCodeChunkedHead (putBE32 100)
          -- Chunked head describing more chunks than a one-byte index
          -- addresses.
          expectCorruptAfter kContractCodeChunkedHead (putBE32 0xFFFFFFFF)
    , -- Payload chunks come before the head, so a reader that finds a head
      -- finds complete chunks.
      testCase "ContractCodeChunkedItemsEmitHeadLast" $ do
        let h = codeHash [0xC4]
            emitted =
              [ (BS.length k, ty)
              | (k, ty, _) <- contractCodeItems h (makeCodeBytes (2 * kContractCodeChunkPayloadSize + 1))
              ]
        length emitted @?= 4 -- three chunks and the head
        forM_ (init emitted) (@?= (32 + 2, kContractCodeChunk))
        last emitted @?= (32 + 1, kContractCodeChunkedHead)
    , testCase "ContractRefcountMissingRowReadsZero" $
        withDb $ \dao -> ok (readContractRefcount dao (codeHash [0xD0])) >>= (@?= 0)
    , testCase "ContractRefcountRoundtrip" $
        withDb $ \dao -> do
          let h = codeHash [0xD1]
          forM_ [1, 3, 2 ^ (40 :: Int), maxBound :: Word64] $ \count -> do
            ok (writeContractRefcount dao h count)
            ok (readContractRefcount dao h) >>= (@?= count)
          -- Counts are keyed by code hash alone.
          ok (readContractRefcount dao (codeHash [0xD1, 1])) >>= (@?= 0)
    , -- The row feeds the state hash, so its bytes are fixed: the count as a
      -- little-endian 64-bit integer at prefix || hash.
      testCase "ContractRefcountRowIsLittleEndianUint64" $
        withDb $ \dao -> do
          let h = codeHash [0xD2]
              key = makeContractRefcountKey h
          ok (writeContractRefcount dao h 0x0102030405060708)
          BS.length key @?= 32 + 1
          BS.head key @?= prefixByte PrefixContractRefcount
          BS.tail key @?= h
          raw <- ok (storeGet (daoStore dao) key)
          itemType raw @?= kContractRefcount
          itemValue raw @?= BS.pack [8, 7, 6, 5, 4, 3, 2, 1]
    , -- A count of zero has one encoding, no row, so a count that returns to
      -- zero leaves the state hash where it would be had the row never
      -- existed.
      testCase "ContractRefcountZeroRemovesRow" $
        withDb $ \dao -> do
          let h = codeHash [0xD3]
          emptyHash <- computeFullDbHash dao
          ok (writeContractRefcount dao h 5)
          computeFullDbHash dao >>= \now -> assertBool "the row is hashed" (now /= emptyHash)
          ok (writeContractRefcount dao h 0)
          fails ENotFound (storeGet (daoStore dao) (makeContractRefcountKey h))
          ok (readContractRefcount dao h) >>= (@?= 0)
          computeFullDbHash dao >>= (@?= emptyHash)
          -- Zeroing a missing row does nothing.
          ok (writeContractRefcount dao h 0)
          computeFullDbHash dao >>= (@?= emptyHash)
    , testCase "ContractRefcountNonCanonicalRowIsCorruption" $
        withDb $ \dao -> do
          let h = codeHash [0xD4]
              expectCorrupt ty value = do
                ok (storePut (daoStore dao) (makeContractRefcountKey h) ty value)
                fails ECorruption (readContractRefcount dao h)
          -- Zero is stored as no row.
          expectCorrupt kContractRefcount (BS.replicate 8 0)
          -- Right width, wrong type.
          expectCorrupt kNNInt128 (BS.pack [1, 0, 0, 0, 0, 0, 0, 0])
          -- Right type, wrong width: the 16-byte encoding of 1.
          expectCorrupt kContractRefcount (int128ToXdrBytes 1)
    , testCase "DataAccessObject" $
        withDb $ \dao -> do
          -- The tip.
          let header = set @"txs_hash" (sha256 (cString "foo")) (set @"block_height" 10 def_ProposalHeader)
              tip =
                set @"id" 30
                  . set @"storage_long_hash" (dbHashFromLtHash (LtHash.add (cString "foo") LtHash.empty))
                  . set @"value" (set @"proposal_header" header def_ConsensusValue)
                  $ def_DbTip
          ok (writeDbTip dao tip)
          ok (readDbTip dao) >>= (@?= tip)

          -- Address rows.
          let addr = addressOf kAddress
          ok (writeAddressBalance dao addr 10)
          ok (readAddressBalance dao addr) >>= (@?= 10)

          let testCode = "contract code is here"
              h = sha256 testCode
          ok (writeAddressMetadata dao addr (deployedHash h (fromIntegral (BS.length testCode))))
          ok (readAddressMetadata dao addr) >>= \m -> m.hash @?= h

          ok (writeContractCode dao h testCode)
          ok (readContractCode dao h) >>= (@?= testCode)

          -- Items.
          let ikey = makeKey kAddress kAddress
          ok (writeNNInt128 dao ikey 10)
          ok (readNNInt128 dao ikey) >>= (@?= 10)
          ok (getChargedStorageCostAndCacheData dao ikey costModel) >>= \(cost, _) -> cost @?= Cost.nnintCost costModel
          ok (getItemType dao ikey) >>= (@?= kNNInt128)
          ok (removeItem dao ikey)

          let testBytes = "bytes data is here"
          ok (writeBytes dao ikey testBytes)
          ok (readBytes dao ikey) >>= (@?= testBytes)
          ok (getChargedStorageCostAndCacheData dao ikey costModel) >>= \(cost, _) ->
            cost @?= Cost.bytestringCost costModel (BS.length testBytes)
          ok (getItemType dao ikey) >>= (@?= kBytes)
          ok (removeItem dao ikey)
    , testCase "ItemLockCacheData" $
        withDb $ \dao -> do
          let ikey = makeKey kAddress kAddress
          ok (writeNNInt128 dao ikey 0xABCDEF0123456789)
          ok (readNNInt128 dao ikey) >>= (@?= 0xABCDEF0123456789)
          (cost, cache) <- ok (getChargedStorageCostAndCacheData dao ikey costModel)
          cost @?= Cost.nnintCost costModel
          cache @?= CachedNNInt128Base 0xABCDEF0123456789
    , testCase "ItemLockCacheDataBalance" $
        withDb $ \dao -> do
          let ikey = makeAddressBalanceItemKey (addressOf kAddress)
          ok (writeAddressBalance dao (itemKeyAddress ikey) 100000)
          (cost, cache) <- ok (getChargedStorageCostAndCacheData dao ikey costModel)
          cost @?= 0
          cache @?= CachedBalance (Just 100000)
    , testCase "NNIntAndBalancePersistenceUseCanonicalXdrBytes" $
        withDb $ \dao -> do
          let nnintValue = int128FromHiLo 0x0102030405060708 0x1112131415161718
              itemKey = makeKey (kAddress + 20) 7
          ok (writeNNInt128 dao itemKey nnintValue)
          rawItem <- ok (readContractDataItem dao itemKey)
          itemType rawItem @?= kNNInt128
          BS.length (itemValue rawItem) @?= 16
          itemValue rawItem @?= int128ToXdrBytes nnintValue
          bytesShouldDiffer (itemValue rawItem) (rawInt128LeBytes nnintValue)
          ok (readNNInt128 dao itemKey) >>= (@?= nnintValue)
          (cost, cache) <- ok (getChargedStorageCostAndCacheData dao itemKey costModel)
          cost @?= Cost.nnintCost costModel
          cache @?= CachedNNInt128Base nnintValue

          let balanceAddr = addressOf (kAddress + 21)
              balanceValue = int128FromHiLo 0x2122232425262728 0x3132333435363738
          ok (writeAddressBalance dao balanceAddr balanceValue)
          rawBalance <- ok (storeGetIfType (daoStore dao) (makeAddressKey balanceAddr PrefixBalance) kNNInt128)
          BS.length rawBalance @?= 16
          rawBalance @?= int128ToXdrBytes balanceValue
          bytesShouldDiffer rawBalance (rawInt128LeBytes balanceValue)
          ok (readAddressBalance dao balanceAddr) >>= (@?= balanceValue)
    , testCase "NegativeBaseConcurrentAddsPersistMaxValue" $
        withDb $ \dao -> do
          let base = -100
              itemKey = makeKey (kAddress + 22) 7
              ctx = mkLockContext dao 1 itemKey costModel Params.defaultParams
          lock <- NNInt128.newNNInt128Lock base
          _ <- ok (NNInt128.tryAtomicChangeLock lock Nothing (Just (mkNNInt128 base int128Max)) ctx)
          _ <- ok (NNInt128.tryAtomicChangeLock lock Nothing (Just (mkNNInt128 base 100)) ctx)
          stageAndApply dao (NNInt128.stageCommittedChanges lock ctx)
          ok (readNNInt128 dao itemKey) >>= (@?= int128Max)
    , testCase "ItemLockCacheDataNoBalance" $
        withDb $ \dao -> do
          let ikey = makeAddressBalanceItemKey (addressOf kAddress)
          (cost, cache) <- ok (getChargedStorageCostAndCacheData dao ikey costModel)
          cost @?= 0
          cache @?= CachedBalance Nothing
    , testCase "NativeTokenAgeValueOmitsAddressAndReconstructsFromKey" $
        withDb $ \dao -> do
          let keyAddr = addressOf kAddress
              key = makeAddressKey keyAddr PrefixNativeTokenAge
              -- The full struct encoding, less the address.
              valueSize = BS.length (encode (makeNativeTokenAge keyAddr (0, 0, 0) (0, 0, 0))) - kAddressSize
          -- A write drops the address.
          ok (writeAddressAverageNativeTokenAge dao (makeNativeTokenAge keyAddr (9, 0, 0) (3, 0, 0)))
          ok (storeGetSize (daoStore dao) key) >>= (@?= valueSize)
          -- A read takes the address from the key: store an address-less
          -- value that was cut from a row for another address, and the read
          -- still reports the key's address, so the two cannot drift apart.
          let encoded = encode (makeNativeTokenAge (addressOf (kAddress + 1)) (5, 0, 0) (7, 0, 0))
          ok (storePut (daoStore dao) key 0 (BS.drop kAddressSize encoded))
          age <- ok (readAddressAverageNativeTokenAge dao keyAddr)
          mkAddress age.address @?= keyAddr
          word128FromXdr (age.num_native_tokens V.! kNativeTokenAgeGroupToSchedule) @?= 5
    , -- Only the address-less layout is accepted: a junk size and the size
      -- of the full struct are both corruption.
      testCase "NativeTokenAgeReadRejectsUnexpectedValueSize" $
        withDb $ \dao -> do
          let keyAddr = addressOf kAddress
              key = makeAddressKey keyAddr PrefixNativeTokenAge
          ok (storePut (daoStore dao) key 0 (BS.replicate 7 0))
          fails ECorruption (readAddressAverageNativeTokenAge dao keyAddr)
          ok (storePut (daoStore dao) key 0 (encode (makeNativeTokenAge keyAddr (1, 0, 0) (1, 0, 0))))
          fails ECorruption (readAddressAverageNativeTokenAge dao keyAddr)
    ]
