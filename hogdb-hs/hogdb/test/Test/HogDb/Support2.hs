-- | The fixture of the second half of the C++ @hog_db_test.cc@
-- (@HogDbTest@ and the helpers at the top of that file): a database in a
-- temporary directory, the two test cost models, and blocks that are
-- committed while checking that the incremental state hash matches a full
-- recomputation.
module Test.HogDb.Support2
  ( -- * Database and cost models
    withDb
  , costModel
  , costModelWithBalanceCost
    -- * Addresses and keys
  , kAddress
  , addressOf
  , makeKey
  , setupContractAddress
  , deployedHash
  , cString
    -- * Blocks
  , proposal
  , newBlock
  , newBlockWith
  , commitBlockExpectDbHashMatchesFull
  , commitBlockAndReturnDbHash
    -- * Requests
  , noFlags
  , exclusiveFlags
  , ok
  , fails
  , expectCode
  , syncOk
  , syncFails
  , expectLastConflict
    -- * Deltas
  , entry
  , rcqDelta
  , insertDelta
  , consume
  , uniquifier
  , requiredWeightArgs
  , signerArgs
    -- * Replay caches
  , heightCounts
  ) where

import Data.ByteString qualified as BS
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Crypto.Sha256 (sha256)
import Hogd.Protocol
import Hogdb.BlockTx (BlockTx)
import Hogdb.BlockTx qualified as BlockTx
import Hogdb.Dao (Dao)
import Hogdb.Dao qualified as Dao
import Hogdb.InvokeTx (InvokeTx, SyncFailure (..))
import Hogdb.InvokeTx qualified as InvokeTx
import Hogdb.NetworkConfigParams qualified as Params
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel)
import Hogdb.StorageCost qualified as Cost
import Hogdb.Types
import Test.LockSupport (consumeDelta, expectCode, expectRight)
import Test.Tasty.HUnit
import Test.TempDao (withDao)

-- | A fresh database for one test.
withDb :: (Dao -> IO a) -> IO a
withDb = withDao

-- | @cost_model_@: only the parameters the fixture names are nonzero.
costModel :: StorageCostModel
costModel =
  Cost.fromXdr
    StorageCostModelXdr
      { ext = ExtensionPoint'0
      , base_data_item_cost = 12000
      , bytestring_cost_per_byte = 10
      , base_contract_deployment_cost = 12000
      , contract_deployment_cost_per_byte = 10
      , auth_per_key_cost = 0
      , rcq_cost_per_entry = 0
      , replay_cache_cost_per_entry = 7
      , balance_cost = 0
      }

-- | @cost_model_with_balance_cost_@.
costModelWithBalanceCost :: StorageCostModel
costModelWithBalanceCost = costModel {Cost.balanceCostValue = 1000}

kAddress :: Word64
kAddress = 0xdeadbeef

-- | @make_address(n)@.
addressOf :: Word64 -> Address
addressOf = makeAddressFromInt

-- | @make_key(addr, item)@.
makeKey :: Word64 -> Word64 -> ItemKey
makeKey addr = makeItemKeyFromInt (addressOf addr)

-- | The bytes of a C string literal as @std::span("...")@ sees them: with
-- the terminating NUL.
cString :: ByteString -> ByteString
cString s = s `BS.snoc` 0

deployedHash :: SHA256Hash -> Word32 -> DeployedContractHash
deployedHash h size = DeployedContractHash {hash = h, contract_size = size, contract_type = ContractType'kRv32}

-- | Give an address a balance and a deployed contract.
setupContractAddress :: HasCallStack => Dao -> Address -> IO ()
setupContractAddress dao addr = do
  ok (Dao.writeAddressBalance dao addr 10000000)
  ok (Dao.writeAddressMetadata dao addr (deployedHash (sha256 (cString "seed")) 10))

proposal :: BlockExecutionMode
proposal = BlockExecutionMode'kBlockExecutionModeProposal

-- | A proposal block under 'costModel'.  The commit job goes nowhere: the
-- fixture's background worker has no scheduler and no subscribers.
newBlock :: Dao -> BlockHeight -> IO BlockTx
newBlock dao height = newBlockWith dao costModel height proposal

newBlockWith :: Dao -> StorageCostModel -> BlockHeight -> BlockExecutionMode -> IO BlockTx
newBlockWith dao model height mode =
  BlockTx.newBlockTx dao model (\_ -> pure ()) height mode Params.defaultParams

noFlags, exclusiveFlags :: StorageDeltaFlagSet
noFlags = 0
exclusiveFlags = 1

-- | @ASSERT_TRUE(status)@.
ok :: HasCallStack => IO (HogDbStatus a) -> IO a
ok = expectRight

-- | @ASSERT_FALSE(status)@, whatever the error.
fails :: HasCallStack => IO (HogDbStatus a) -> IO ()
fails act =
  act >>= \case
    Left _ -> pure ()
    Right _ -> assertFailure "expected an error, but the call succeeded"

-- | @ASSERT_TRUE(tx.sync_balance_locks())@.
syncOk :: HasCallStack => InvokeTx -> IO ()
syncOk tx =
  InvokeTx.syncBalanceLocks tx False >>= \case
    Right () -> pure ()
    Left failure -> assertFailure ("sync_balance_locks failed: " ++ hogDbMessage (syncError failure))

-- | @EXPECT_FALSE(tx.sync_balance_locks())@; the failure is returned.
syncFails :: HasCallStack => InvokeTx -> IO SyncFailure
syncFails tx =
  InvokeTx.syncBalanceLocks tx False >>= \case
    Left failure -> pure failure
    Right () -> assertFailure "sync_balance_locks succeeded"

-- | The transaction's last request conflicted for this reason.
expectLastConflict :: HasCallStack => InvokeTx -> DbConflictCode -> IO ()
expectLastConflict tx reason = InvokeTx.lastConflictReason tx >>= (@?= Just reason)

-- | Run one transaction in a block of its own, commit both, and require the
-- hash the block computed incrementally to equal a full rehash.
commitBlockExpectDbHashMatchesFull :: HasCallStack => Dao -> BlockHeight -> (InvokeTx -> IO ()) -> IO ()
commitBlockExpectDbHashMatchesFull dao height fn = () <$ commitBlockAndReturnDbHash dao height fn

-- | As 'commitBlockExpectDbHashMatchesFull', returning the block's hash.
commitBlockAndReturnDbHash :: HasCallStack => Dao -> BlockHeight -> (InvokeTx -> IO ()) -> IO StorageLongHash
commitBlockAndReturnDbHash dao height fn = do
  baseHash <- Dao.computeFullDbHash dao
  block <- newBlock dao height
  tx <- InvokeTx.newInvokeTx block
  fn tx
  syncOk tx
  ok (InvokeTx.commit tx)
  incremental <- ok (BlockTx.close block baseHash)
  ok (BlockTx.commit block)
  full <- Dao.computeFullDbHash dao
  incremental @?= full
  pure incremental

-- | @QueueEntry{b}@: an entry of one byte.
entry :: Word8 -> QueueEntry
entry = BS.singleton

-- | A queue delta from its consume part, the one-byte entries it inserts and
-- the one-byte concurrent entries it observed.
rcqDelta :: RetrocausalQueueConsume -> [Word8] -> [Word8] -> RetrocausalQueueDelta
rcqDelta consumed inserted observed =
  RetrocausalQueueDelta
    { consume = consumed
    , insert = RetrocausalQueueInsertDelta {added_entries = V.fromList (map entry inserted)}
    , observed_concurrent_entries = V.fromList (map entry observed)
    }

-- | A delta that only inserts.
insertDelta :: [Word8] -> RetrocausalQueueDelta
insertDelta inserted = rcqDelta RetrocausalQueueConsume'kRcqNoConsume inserted []

-- | An explicit consume: past blocks up to @fully@, @partial@ entries of the
-- next one, and the given one-byte entries of the current block.
consume :: Word64 -> Word64 -> [Word8] -> RetrocausalQueueConsume
consume fully partial current = consumeDelta fully partial (map entry current)

-- | @Uniquifier(expiry, nonce)@.
uniquifier :: BlockHeight -> Word64 -> Uniquifier
uniquifier expiry nonce = Uniquifier {block_expiry_height = expiry, nonce = nonce}

-- | Auth change arguments that only set the required weight.
requiredWeightArgs :: Weight -> AuthDataChangeArgs
requiredWeightArgs weight =
  AuthDataChangeArgs {auth_data_change_signers = V.empty, new_required_weight = Just weight}

-- | Auth change arguments that register an Ed25519 key, all bytes @fill@,
-- of weight 100 in a slot.
signerArgs :: Word32 -> Word8 -> AuthDataChangeArgs
signerArgs slot fill =
  AuthDataChangeArgs
    { auth_data_change_signers =
        V.singleton
          AuthDataChangeSigner
            { public_key_id = slot
            , public_key = Just PublicKeyConfig {key = PublicKey'Ed25519 (BS.replicate 32 fill), max_weight = 100}
            }
    , new_required_weight = Nothing
    }

-- | The heights of a replay cache's metadata with their nonce counts.
heightCounts :: ReplayCacheMetadata -> [(BlockHeight, Word32)]
heightCounts meta = [(h.height, h.nonce_count) | h <- V.toList meta.heights]
