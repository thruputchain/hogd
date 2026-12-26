-- | The fixture of @hog_db_test.cc@ (@HogDbTest@ and the helpers in its
-- anonymous namespace), for the tests ported from the first half of that
-- file.
module Test.HogDb.Support1
  ( -- * Fixture
    withDb
  , costModel
  , costModelWithBalanceCost
  , kAddress
  , addressOf
  , makeKey
  , noFlags
  , exclusiveLock
    -- * Blocks and transactions
  , newBlock
  , newBlockWith
  , commitBlockExpectDbHashMatchesFull
  , commitBlockAndReturnDbHash
  , setupContractAddress
  , sync
  , syncFails
  , requestBalance
    -- * Values
  , cString
  , makeNativeTokenAge
  , makeCodeBytes
  , maxInlineContractCodeSize
  , makeKeyRegistration
  , keyRemoval
  , authArgs
  , rawInt128LeBytes
  , deployedHash
  , rcqInsert
  , rcqConsumeUpTo
    -- * Staging a single lock
  , stageAndApply
    -- * Assertions
  , ok
  , fails
  , bytesShouldDiffer
  ) where

import Control.Monad (void)
import Data.ByteString qualified as BS
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Base.Bytes (putLE64)
import Hogd.Base.Int128
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.BlockTx (BlockTx)
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.ChangeSet (Writer)
import Hogdb.ChangeSet qualified as ChangeSet
import Hogdb.Dao
import Hogdb.InvokeTx (InvokeTx, SyncFailure (..))
import Hogdb.InvokeTx qualified as InvokeTx
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel (..))
import Hogdb.Store
import Hogdb.Types
import Hogdb.XdrUtil
import Test.Tasty.HUnit
import Test.TempDao (withDao)

-- | A fresh database, as @HogDbTest::SetUp@ opens one.
withDb :: (Dao -> IO a) -> IO a
withDb = withDao

-- | @cost_model_@: the fields the fixture names, the rest zero.
costModel :: StorageCostModel
costModel =
  StorageCostModel
    { baseItemCost = 12000
    , bytestringCostPerByte = 10
    , baseContractDeploymentCost = 12000
    , contractDeploymentCostPerByte = 10
    , authPerKeyCost = 0
    , rcqCostPerEntry = 0
    , replayCacheCostPerEntry = 7
    , balanceCostValue = 0
    }

-- | @cost_model_with_balance_cost_@.
costModelWithBalanceCost :: StorageCostModel
costModelWithBalanceCost = costModel {balanceCostValue = 1000}

kAddress :: Word64
kAddress = 0xdeadbeef

-- | @make_address(n)@.
addressOf :: Word64 -> Address
addressOf = makeAddressFromInt

-- | @make_key(addr, item)@.
makeKey :: Word64 -> Word64 -> ItemKey
makeKey addr item = makeItemKeyFromInt (addressOf addr) item

noFlags, exclusiveLock :: StorageDeltaFlagSet
noFlags = 0
exclusiveLock = 1

-- | A proposal block at a height over the fixture's cost model, publishing
-- to nobody.
newBlock :: Dao -> BlockHeight -> IO BlockTx
newBlock dao = newBlockWith dao costModel

newBlockWith :: Dao -> StorageCostModel -> BlockHeight -> IO BlockTx
newBlockWith dao model height =
  BlockTx.newBlockTx dao model (\_ -> pure ()) height BlockExecutionMode'kBlockExecutionModeProposal Params.defaultParams

-- | @ASSERT_TRUE(invoke_tx.sync_balance_locks())@.
sync :: HasCallStack => InvokeTx -> IO ()
sync tx =
  InvokeTx.syncBalanceLocks tx False >>= \case
    Right () -> pure ()
    Left f -> assertFailure ("sync_balance_locks failed: " ++ hogDbMessage (syncError f))

-- | A sync that must fail, collecting every conflict.
syncFails :: HasCallStack => InvokeTx -> IO SyncFailure
syncFails tx =
  InvokeTx.syncBalanceLocks tx True >>= \case
    Right () -> assertFailure "sync_balance_locks succeeded, expected a failure"
    Left f -> pure f

-- | @request_nnint128(make_address_balance_item_key(addr), delta, None)@,
-- which must succeed.
requestBalance :: HasCallStack => InvokeTx -> Address -> Int128 -> IO ()
requestBalance tx addr delta = ok (InvokeTx.requestNNInt128Add tx (makeAddressBalanceItemKey addr) delta noFlags)

-- | Run one transaction as a whole block and check that the state hash the
-- block reports equals the hash of the database computed from scratch.
commitBlockExpectDbHashMatchesFull :: HasCallStack => Dao -> BlockHeight -> (InvokeTx -> IO ()) -> IO ()
commitBlockExpectDbHashMatchesFull dao height fn = void (commitBlockAndReturnDbHash dao height fn)

commitBlockAndReturnDbHash :: HasCallStack => Dao -> BlockHeight -> (InvokeTx -> IO ()) -> IO StorageLongHash
commitBlockAndReturnDbHash dao height fn = do
  baseHash <- computeFullDbHash dao
  block <- newBlock dao height
  tx <- InvokeTx.newInvokeTx block
  fn tx
  sync tx
  ok (InvokeTx.commit tx)
  incremental <- ok (BlockTx.close block baseHash)
  ok (BlockTx.commit block)
  full <- computeFullDbHash dao
  assertBool "the block's state hash equals the hash of the whole database" (incremental == full)
  pure incremental

-- | The NUL-terminated bytes of a C string literal: what
-- @std::as_bytes(std::span("..."))@ views.
cString :: ByteString -> ByteString
cString s = BS.snoc s 0

deployedHash :: ByteString -> Word32 -> DeployedContractHash
deployedHash h size = DeployedContractHash {hash = h, contract_size = size, contract_type = ContractType'kRv32}

-- | @setup_contract_address@: a funded address with a deployed contract.
setupContractAddress :: HasCallStack => Dao -> Address -> IO ()
setupContractAddress dao addr = do
  ok (writeAddressBalance dao addr 10000000)
  ok (writeAddressMetadata dao addr (deployedHash (sha256 (cString "seed")) 10))

-- | @make_native_token_age@: counts and ages in group order (to schedule,
-- already scheduled, received).
makeNativeTokenAge :: Address -> (Word128, Word128, Word128) -> (BlockHeight, BlockHeight, BlockHeight) -> NativeTokenAge
makeNativeTokenAge addr (toSchedule, alreadyScheduled, received) (toScheduleAge, alreadyScheduledAge, receivedAge) =
  NativeTokenAge
    { address = addressBytes addr
    , num_native_tokens = V.fromList (map word128ToXdr [toSchedule, alreadyScheduled, received])
    , average_ages = V.fromList [toScheduleAge, alreadyScheduledAge, receivedAge]
    }

-- | A deterministic non-trivial payload, so chunk reassembly errors show.
makeCodeBytes :: Int -> ByteString
makeCodeBytes size = fst (BS.unfoldrN size (\i -> Just (fromIntegral (i * 31 + 7 :: Int), i + 1)) 0)

-- | The largest value that stores inline under the 33-byte contract code
-- key.
maxInlineContractCodeSize :: Int
maxInlineContractCodeSize = go (64 * 1024)
  where
    keyLen = BS.length (makeContractCodeKey (BS.replicate 32 0))
    go size
      | itemFits keyLen size = size
      | otherwise = go (size - 1)

-- | Registers an Ed25519 key filled with one byte at a signer slot.
makeKeyRegistration :: Word32 -> Word8 -> AuthDataChangeSigner
makeKeyRegistration slot fill =
  AuthDataChangeSigner
    { public_key_id = slot
    , public_key = Just PublicKeyConfig {key = PublicKey'Ed25519 (BS.replicate 32 fill), max_weight = 100}
    }

-- | Removes the key at a signer slot.
keyRemoval :: Word32 -> AuthDataChangeSigner
keyRemoval slot = AuthDataChangeSigner {public_key_id = slot, public_key = Nothing}

authArgs :: [AuthDataChangeSigner] -> Maybe Weight -> AuthDataChangeArgs
authArgs signers weight = AuthDataChangeArgs {auth_data_change_signers = V.fromList signers, new_required_weight = weight}

-- | The in-memory bytes of an @int128_t@ on a little-endian machine: what a
-- row would hold if it were written without going through XDR.
rawInt128LeBytes :: Int128 -> ByteString
rawInt128LeBytes v = let (hi, lo) = int128HiLo v in putLE64 lo <> putLE64 (fromIntegral hi)

-- | A queue delta that only inserts.
rcqInsert :: [QueueEntry] -> RetrocausalQueueDelta
rcqInsert entries =
  RetrocausalQueueDelta
    { consume = RetrocausalQueueConsume'kRcqNoConsume
    , insert = RetrocausalQueueInsertDelta {added_entries = V.fromList entries}
    , observed_concurrent_entries = V.empty
    }

-- | A queue delta that consumes whole past blocks up to a block number.
rcqConsumeUpTo :: Word64 -> RetrocausalQueueDelta
rcqConsumeUpTo blockNumber =
  RetrocausalQueueDelta
    { consume =
        RetrocausalQueueConsume'kRcqConsume
          RetrocausalQueueConsumeDelta
            { past_block_consume =
                RetrocausalQueuePastBlockConsumeDelta
                  { max_fully_consumed_block_number = blockNumber
                  , partial_consumed_number = 0
                  }
            , current_block_consumed = V.empty
            }
    , insert = RetrocausalQueueInsertDelta {added_entries = V.empty}
    , observed_concurrent_entries = V.empty
    }

-- | Stage through one writer of a fresh change set and apply it:
-- @create_changeset@, staging, @apply@.
stageAndApply :: HasCallStack => Dao -> (Writer -> IO (HogDbStatus ())) -> IO ()
stageAndApply dao stage = do
  changes <- createChangeSet dao True
  writer <- ChangeSet.newWriter changes
  ok (stage writer)
  ok (apply dao changes)

-- | @ASSERT_TRUE(status)@.
ok :: HasCallStack => IO (HogDbStatus a) -> IO a
ok act = act >>= either (\e -> assertFailure ("unexpected error: " ++ hogDbMessage e)) pure

-- | The call fails with this code.
fails :: HasCallStack => HogDbCode -> IO (HogDbStatus a) -> IO ()
fails code act =
  act >>= \case
    Left e -> e @?= code
    Right _ -> assertFailure ("expected " ++ hogDbMessage code ++ ", but the call succeeded")

bytesShouldDiffer :: HasCallStack => ByteString -> ByteString -> IO ()
bytesShouldDiffer a b = assertBool "the two encodings differ" (a /= b)
