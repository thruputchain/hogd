-- | Changes, contexts and assertions shared by the item lock tests: the
-- helpers the C++ test files each define at their top.
module Test.LockSupport
  ( -- * Cost model and contexts
    kTestCostModel
  , dummyKey
  , balanceKey
  , replayKey
  , contextFor
  , contextAt
  , withReason
    -- * Changes
  , makeNNIntChange
  , makeBytestringChange
  , emptyRcqDelta
  , rcqChange
  , makeRcqInsertChange
  , makeRcqObservationChange
  , consumeDelta
  , makeDeployedHash
  , makeDeployChange
  , makeBaseAuthData
  , makeAuthDataChange
  , makeTestKey
  , makeTestPkConfig
  , narrowed
    -- * Lock operations
  , lockNew
  , lockModify
  , lockRelease
  , commit
    -- * Assertions
  , expectRight
  , expectCode
  , expectConflict
  , expectPanic
  , isRight'
  ) where

import Control.Exception (try)
import Data.ByteString qualified as BS
import Data.IORef
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Base.Int128
import Hogd.Base.Panic (PanicException)
import Hogd.Protocol
import Hogdb.Dao (Dao)
import Hogdb.ItemChange
import Hogdb.ItemLock (ItemLock)
import Hogdb.ItemLock qualified as L
import Hogdb.ItemLock.Context
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Test.Tasty.HUnit

kTestCostModel :: StorageCostModel
kTestCostModel = Cost.testCostModel 12000 1 1 1 1234

dummyKey, balanceKey, replayKey :: ItemKey
dummyKey = makeItemKeyFromInt (makeAddressFromInt 0) 0
balanceKey = makeAddressBalanceItemKey (makeAddressFromInt 3809)
replayKey = makeReplayCacheItemKey (makeAddressFromInt 0)

-- | A context for a key at height zero under the test cost model.
contextFor :: Dao -> ItemKey -> LockContext
contextFor dao k = contextAt dao 0 k

contextAt :: Dao -> BlockHeight -> ItemKey -> LockContext
contextAt dao height k = mkLockContext dao height k kTestCostModel Params.defaultParams

-- | The context with a fresh place to record a conflict's reason.
withReason :: LockContext -> IO (LockContext, IORef (Maybe DbConflictCode))
withReason ctx = do
  sink <- newIORef Nothing
  pure (withConflictSink sink ctx, sink)

makeNNIntChange :: Int128 -> Int128 -> ItemChange
makeNNIntChange = nnint128Change

makeBytestringChange :: [Word8] -> ItemChange
makeBytestringChange = bytesChange . BS.pack

emptyRcqDelta :: RetrocausalQueueDelta
emptyRcqDelta =
  RetrocausalQueueDelta
    { consume = RetrocausalQueueConsume'kRcqNoConsume
    , insert = RetrocausalQueueInsertDelta {added_entries = V.empty}
    , observed_concurrent_entries = V.empty
    }

rcqChange :: RetrocausalQueueDelta -> IO ItemChange
rcqChange = retrocausalQueueChange

makeRcqInsertChange :: Word8 -> IO ItemChange
makeRcqInsertChange v =
  rcqChange (set @"insert" RetrocausalQueueInsertDelta {added_entries = V.singleton (BS.singleton v)} emptyRcqDelta)

-- | The observation-only delta a validator pushes to replay a concurrent
-- read.
makeRcqObservationChange :: Word8 -> IO ItemChange
makeRcqObservationChange v = rcqChange (set @"observed_concurrent_entries" (V.singleton (BS.singleton v)) emptyRcqDelta)

-- | An explicit consume up to a past-block position, taking the given
-- current-block entries.
consumeDelta :: Word64 -> Word64 -> [QueueEntry] -> RetrocausalQueueConsume
consumeDelta fully partial current =
  RetrocausalQueueConsume'kRcqConsume
    RetrocausalQueueConsumeDelta
      { past_block_consume =
          RetrocausalQueuePastBlockConsumeDelta
            { max_fully_consumed_block_number = fully
            , partial_consumed_number = partial
            }
      , current_block_consumed = V.fromList current
      }

makeDeployedHash :: Word8 -> Word32 -> DeployedContractHash
makeDeployedHash v size =
  DeployedContractHash {hash = BS.replicate 32 v, contract_size = size, contract_type = ContractType'kRv32}

makeDeployChange :: Word8 -> Word32 -> ItemChange
makeDeployChange v size = deployContractChange (makeDeployedHash v size)

-- | An auth row with the given signer slots filled and everything else as
-- value-initialisation leaves it.
makeBaseAuthData :: [(Int, PublicKeyConfigOpt)] -> AddressAuthData
makeBaseAuthData keys =
  AddressAuthData
    { public_keys = V.replicate kMaxSigners Nothing V.// keys
    , required_weight = 0
    , last_written_height = 0
    }

makeAuthDataChange :: [(Int, PublicKeyConfigOpt)] -> AuthDataItem
makeAuthDataChange = authDataItem . makeBaseAuthData

makeTestKey :: Word8 -> PublicKey
makeTestKey v = PublicKey'Ed25519 (BS.replicate 32 v)

makeTestPkConfig :: Word8 -> Weight -> PublicKeyConfigOpt
makeTestPkConfig v weight = Just PublicKeyConfig {key = makeTestKey v, max_weight = weight}

-- | @narrowed new old@: the new change narrowed by the old one, which must
-- succeed.
narrowed :: HasCallStack => ItemChange -> ItemChange -> IO ItemChange
narrowed new old = either (\e -> assertFailure ("narrow failed: " ++ hogDbMessage e)) pure (narrow new old)

lockNew :: ItemLock -> LockContext -> ItemChange -> IO (HogDbStatus Int128)
lockNew l ctx after = L.tryAtomicChangeLock l Nothing (Just after) ctx

lockModify :: ItemLock -> LockContext -> ItemChange -> ItemChange -> IO (HogDbStatus Int128)
lockModify l ctx before after = L.tryAtomicChangeLock l (Just before) (Just after) ctx

lockRelease :: ItemLock -> LockContext -> ItemChange -> IO (HogDbStatus Int128)
lockRelease l ctx before = L.tryAtomicChangeLock l (Just before) Nothing ctx

commit :: ItemLock -> LockContext -> ItemChange -> IO (HogDbStatus Int128)
commit l ctx change = L.commitChange l change ctx

expectRight :: HasCallStack => IO (HogDbStatus a) -> IO a
expectRight act = act >>= either (\e -> assertFailure ("unexpected error: " ++ hogDbMessage e)) pure

expectCode :: HasCallStack => HogDbCode -> IO (HogDbStatus a) -> IO ()
expectCode code act =
  act >>= \case
    Left e -> e @?= code
    Right _ -> assertFailure ("expected " ++ hogDbMessage code ++ ", but the call succeeded")

-- | The call conflicts, for the given reason.
expectConflict :: HasCallStack => DbConflictCode -> (LockContext -> IO (HogDbStatus a)) -> LockContext -> IO ()
expectConflict reason act ctx = do
  (ctx', sink) <- withReason ctx
  expectCode EConflict (act ctx')
  readIORef sink >>= (@?= Just reason)

-- | The action fails a CHECK.
expectPanic :: HasCallStack => IO a -> IO ()
expectPanic act =
  try act >>= \case
    Left (_ :: PanicException) -> pure ()
    Right _ -> assertFailure "expected a failed CHECK"

isRight' :: HogDbStatus a -> Bool
isRight' = either (const False) (const True)
