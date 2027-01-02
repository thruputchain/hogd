-- | Fixtures shared by the block-level tests ported from
-- @storage_cost_accounting_test.cc@, @block_replay_test.cc@,
-- @permanent_exclusive_narrow_wai_test.cc@ and
-- @genesis_config_validation_test.cc@.
module Test.AcctSupport
  ( -- * Storage delta flags
    kNoFlags
  , kExclusiveFlags
    -- * Blocks
  , Submit
  , withCommitWorker
  , openBlock
    -- * Statuses
  , expectOk
  , statusText
    -- * Hashes
  , digest
    -- * The generator of @std::mt19937_64@
  , Rng
  , newRng
  , rngNext
  , below
  , chance
  , pick
  , shuffle
    -- * RPC services, called in process
  , callService
  ) where

import Control.Exception (bracket)
import Control.Monad (forM_, when)
import Data.Bits (shiftL, shiftR, xor, (.&.), (.|.))
import Data.ByteString.Builder qualified as B
import Data.ByteString.Lazy qualified as BL
import Data.IORef
import Data.Map.Strict qualified as M
import Data.Vector.Unboxed.Mutable qualified as MV
import Hogd.Base.Bytes (encodeHex)
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.AuthSubscriptions (kMaxKeyChangesPerChunk, newAuthSubscriptions)
import Hogdb.BackgroundCommit
import Hogdb.BlockTx (BlockTx, CommitJob, newBlockTx)
import Hogdb.Dao (Dao)
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Test.Tasty.HUnit
import X23.Rpc.Types

kNoFlags, kExclusiveFlags :: StorageDeltaFlagSet
kNoFlags = flagBits StorageDeltaFlags'None
kExclusiveFlags = flagBits StorageDeltaFlags'ExclusiveLock

flagBits :: StorageDeltaFlags -> StorageDeltaFlagSet
flagBits (StorageDeltaFlags v) = fromIntegral v

-- | Where a block hands what it committed.
type Submit = CommitJob -> IO ()

-- | A background commit worker with no scheduler and no auth subscribers:
-- the @BackgroundCommitWorker(subscription_manager_, nullptr)@ of the C++
-- fixtures.
withCommitWorker :: (Submit -> IO a) -> IO a
withCommitWorker act = do
  subs <- newAuthSubscriptions kMaxKeyChangesPerChunk
  bracket (newBackgroundCommitWorker subs Nothing kMaxDeltasPerChunk) stopBackgroundCommitWorker (act . submitJob)

-- | A block under the default network parameters.
openBlock :: Dao -> StorageCostModel -> Submit -> BlockHeight -> BlockExecutionMode -> IO BlockTx
openBlock dao model submit height mode = newBlockTx dao model submit height mode Params.defaultParams

-- | The value of a status that has to be a success.
expectOk :: HasCallStack => String -> IO (HogDbStatus a) -> IO a
expectOk what act = act >>= either (\e -> assertFailure (what ++ ": " ++ hogDbMessage e)) pure

statusText :: HogDbStatus a -> String
statusText = either hogDbMessage (const "ok")

-- | A digest of a state hash, short enough to print.
digest :: StorageLongHash -> String
digest h = take 16 (encodeHex (sha256 h))

--------------------------------------------------------------------------------
-- mt19937_64

-- | The 64-bit Mersenne Twister, seeded as @std::mt19937_64(seed)@ seeds it,
-- so that a seed generates here the case it generates in the C++ tests.
data Rng = Rng !(MV.IOVector Word64) !(IORef Int)

stateSize, middle :: Int
stateSize = 312
middle = 156

newRng :: Word64 -> IO Rng
newRng seed = do
  mt <- MV.new stateSize
  MV.write mt 0 seed
  forM_ [1 .. stateSize - 1] $ \i -> do
    prev <- MV.read mt (i - 1)
    MV.write mt i (6364136223846793005 * (prev `xor` (prev `shiftR` 62)) + fromIntegral i)
  Rng mt <$> newIORef stateSize

rngNext :: Rng -> IO Word64
rngNext (Rng mt index) = do
  i <- readIORef index
  when (i >= stateSize) twist
  j <- readIORef index
  writeIORef index (j + 1)
  x0 <- MV.read mt j
  let x1 = x0 `xor` ((x0 `shiftR` 29) .&. 0x5555555555555555)
      x2 = x1 `xor` ((x1 `shiftL` 17) .&. 0x71D67FFFEDA60000)
      x3 = x2 `xor` ((x2 `shiftL` 37) .&. 0xFFF7EEE000000000)
  pure (x3 `xor` (x3 `shiftR` 43))
  where
    upper, lower, matrix :: Word64
    upper = 0xFFFFFFFF80000000
    lower = 0x7FFFFFFF
    matrix = 0xB5026F5AA96619E9
    twist = do
      forM_ [0 .. stateSize - 1] $ \k -> do
        a <- MV.read mt k
        b <- MV.read mt ((k + 1) `mod` stateSize)
        c <- MV.read mt ((k + middle) `mod` stateSize)
        let x = (a .&. upper) .|. (b .&. lower)
        MV.write mt k (c `xor` (x `shiftR` 1) `xor` (if x .&. 1 /= 0 then matrix else 0))
      writeIORef index 0

-- | @engine() % bound@.
below :: Rng -> Int -> IO Int
below rng bound = (\x -> fromIntegral (x `mod` fromIntegral bound)) <$> rngNext rng

chance :: Rng -> Int -> IO Bool
chance rng percent = (< percent) <$> below rng 100

pick :: Rng -> [a] -> IO a
pick rng options = (options !!) <$> below rng (length options)

-- | The shuffle of the C++ tests: from the back, each element swaps with
-- one at or before it.
shuffle :: Rng -> [a] -> IO [a]
shuffle rng values = go (length values) (M.fromList (zip [0 :: Int ..] values))
  where
    go i m
      | i <= 1 = pure (M.elems m)
      | otherwise = do
          j <- below rng i
          let a = m M.! (i - 1)
              b = m M.! j
          go (i - 1) (M.insert j a (M.insert (i - 1) b m))

--------------------------------------------------------------------------------
-- Services

-- | Call a procedure of a service the way a connection does: the arguments
-- and the result pass through their wire encodings, and a handler that
-- suspends is run to its end.
callService :: HasCallStack => Service -> Procedure a r -> a -> IO r
callService service proc_ args = case M.lookup (procNumber proc_) (serviceHandlers service) of
  Nothing -> assertFailure (serviceName service ++ " has no procedure " ++ procName proc_)
  Just (Handler served run) -> do
    received <- wire "arguments" (procGetArgs served) (procPutArgs proc_ args)
    result <-
      run received >>= \case
        Now r -> pure r
        Later finish -> finish
    wire "result" (procGetResult proc_) (procPutResult served result)
  where
    wire what get put = case decodeWith get (BL.toStrict (B.toLazyByteString put)) of
      Right v -> pure v
      Left e -> assertFailure (procName proc_ ++ ": undecodable " ++ what ++ ": " ++ show e)
