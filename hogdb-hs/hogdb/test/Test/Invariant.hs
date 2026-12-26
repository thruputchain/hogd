-- | The debug invariants (@invariant_*.cc@), driven through the DAO the way
-- @shard_ownership_test.cc@ and the invariant cases of @hog_db_test.cc@
-- drive them, plus cases that feed each invariant directly.
module Test.Invariant (tests) where

import Control.Exception (evaluate, try)
import Control.Monad (forM_)
import Data.ByteString qualified as BS
import Data.List (find)
import Data.Maybe (fromJust)
import Data.Vector qualified as V
import Data.Word (Word8)
import Hogd.Base.Int128
import Hogd.Base.Panic (PanicException (..))
import Hogd.Protocol
import Hogdb.ChangeSet qualified as ChangeSet
import Hogdb.Dao
import Hogdb.Genesis (kNativeTokenContractAddress, kNativeTokenTotalSupplyKey)
import Hogdb.Invariant
import Hogdb.Status
import Hogdb.StorageCost (StorageCostModel (..))
import Hogdb.StorageCost qualified as Cost
import Hogdb.Store
import Hogdb.Types
import Hogdb.XdrUtil
import Test.Tasty
import Test.Tasty.HUnit
import Test.TempDao

tests :: TestTree
tests = testGroup "Invariant" [shardTests, daoTests, conservationTests, ageTests]

ok :: IO (HogDbStatus a) -> IO a
ok act = act >>= either (\e -> assertFailure ("unexpected error: " ++ hogDbMessage e)) pure

-- The first test address a shard holds when there are this many shards.
addressOnShard :: Int -> Int -> Address
addressOnShard shard total =
  fromJust (find (\a -> shardOfAddress (addressBytes a) total == shard) (map makeAddressFromInt [1 ..]))

emptyAge :: Address -> NativeTokenAge
emptyAge addr =
  NativeTokenAge
    { address = addressBytes addr
    , num_native_tokens = V.replicate 3 (word128ToXdr 0)
    , average_ages = V.replicate 3 0
    }

--------------------------------------------------------------------------------
-- shard_ownership_test.cc

shardTests :: TestTree
shardTests =
  testGroup
    "shard ownership"
    [ testCase "owning shard routes address keys by address" $
        forM_ [1 .. 64] $ \n -> do
          let addr = makeAddressFromInt n
              expected = shardOfAddress (addressBytes addr) 4
              contractData = makeItemKeyFromInt addr n
              keys =
                [ makeAddressKey addr PrefixNativeTokenAge
                , makeAddressKey addr PrefixBalance
                , makeAddressKey addr PrefixAddressAuthData
                , makeAddressKey addr PrefixAddressMetadata
                , makeContractDataKey contractData
                , makeReplayCacheDataKey addr 7
                , makeRetrocausalQueueBlockKey contractData 3
                ]
          forM_ keys $ \key -> owningShard key 4 @?= Just expected
    , testCase "owning shard puts contract code on shard zero" $ do
        let h = BS.replicate 32 0x5a
            keys = [makeContractCodeKey h, makeContractCodeChunkKey h 2, makeContractRefcountKey h]
        forM_ keys $ \key -> owningShard key 4 @?= Just kContractCodeShard
    , testCase "owning shard skips global metadata" $
        owningShard "<DBTIP" 4 @?= Nothing
    , testCase "owning shard panics on an unknown prefix" $
        try (evaluate (owningShard (BS.pack [0x5a, 0]) 4)) >>= \case
          Left (PanicException msg) -> msg @?= "owning_shard: unknown key prefix 90"
          Right r -> assertFailure ("returned " ++ show r)
    , testCase "ownership invariant rejects a key of another shard" $
        withDao $ \dao -> do
          let identity = ShardIdentity {shard_id = 0, total_shards = 2}
          enableDebugInvariants dao Cost.defaultCostModel identity
          ok (writeNNInt128 dao (makeItemKeyFromInt (addressOnShard 0 2) 1) 5)
          checkInvariants dao >>= (@?= True)
          clearInvariants dao
          enableDebugInvariants dao Cost.defaultCostModel identity
          ok (writeNNInt128 dao (makeItemKeyFromInt (addressOnShard 1 2) 1) 5)
          checkInvariants dao >>= (@?= False)
    , -- Creating a balance from nothing changes the token supply.  The
      -- conservation check catches this only when there is one shard.
      testCase "conservation check runs on a single shard only" $
        withDao $ \dao -> do
          let mint addr = do
                ok (writeAddressBalance dao addr 1000)
                ok (writeAddressAverageNativeTokenAge dao (emptyAge addr))
          enableDebugInvariants dao Cost.defaultCostModel kSingleShardIdentity
          mint (makeAddressFromInt 11)
          checkInvariants dao >>= (@?= False)
          clearInvariants dao
          enableDebugInvariants dao Cost.defaultCostModel ShardIdentity {shard_id = 1, total_shards = 2}
          mint (addressOnShard 1 2)
          checkInvariants dao >>= (@?= True)
    , testCase "installing invariants twice is a bug" $
        withDao $ \dao -> do
          enableDebugInvariants dao Cost.defaultCostModel kSingleShardIdentity
          try (enableDebugInvariants dao Cost.defaultCostModel kSingleShardIdentity) >>= \case
            Left (PanicException _) -> pure ()
            Right () -> assertFailure "installed twice"
    , testCase "checking uninstalls" $
        withDao $ \dao -> do
          enableDebugInvariants dao Cost.defaultCostModel kSingleShardIdentity
          checkInvariants dao >>= (@?= True)
          -- With nothing installed, unbalanced writes go unobserved.
          ok (writeAddressBalance dao (makeAddressFromInt 3) 5)
          checkInvariants dao >>= (@?= True)
    ]

--------------------------------------------------------------------------------
-- hog_db_test.cc: the invariants as block commit feeds them

-- The fixture's cost model: no balance cost unless given one.
fixtureModel :: Word64 -> StorageCostModel
fixtureModel balance =
  StorageCostModel
    { baseItemCost = 12000
    , bytestringCostPerByte = 10
    , baseContractDeploymentCost = 12000
    , contractDeploymentCostPerByte = 10
    , authPerKeyCost = 0
    , rcqCostPerEntry = 0
    , replayCacheCostPerEntry = 7
    , balanceCostValue = balance
    }

-- Stage changes through one writer and apply them, as block commit does.
applyChanges :: Dao -> (ChangeSet.Writer -> IO ()) -> IO ()
applyChanges dao stage = do
  changes <- createChangeSet dao True
  writer <- ChangeSet.newWriter changes
  stage writer
  ok (apply dao changes)

supplyDbKey :: BS.ByteString
supplyDbKey = makeContractDataKey (mkContractDataKey (mkAddress kNativeTokenContractAddress) kNativeTokenTotalSupplyKey)

daoTests :: TestTree
daoTests =
  testGroup
    "fed by apply"
    [ -- A balance created with no offsetting transfer is a conservation
      -- violation; applying it must reach the invariant.  If the feed from
      -- apply were disconnected, the check would trivially pass.
      testCase "apply feeds the invariants" $
        withDao $ \dao -> do
          enableDebugInvariants dao (fixtureModel 0) kSingleShardIdentity
          let addr = makeAddressFromInt (0xdeadbeef + 71)
          applyChanges dao $ \w ->
            ChangeSet.put w (makeAddressKey addr PrefixBalance) kNNInt128 (int128ToXdrBytes 1000)
          checkInvariants dao >>= (@?= False)
    , -- The running sum only has to end at zero, but a single term can be as
      -- large as the whole supply: once the sum sits at minus the maximum,
      -- any further negative term leaves the 128-bit range.
      --
      --   1. mint the whole supply   sum = nnint_cost - MAX
      --   2. refund a bytestring     sum = nnint_cost - MAX - victim_cost < MIN
      --   3. credit it to a whale    sum = 0
      testCase "the accumulator survives a partial sum beyond 128 bits" $
        withDao $ \dao -> do
          let model = fixtureModel 1000
              supply = int128Max
              nnintCost = Cost.nnintCost model
              balanceCost = Cost.balanceCost model
              victimKey = makeContractDataKey (makeItemKeyFromInt (makeAddressFromInt (0xdeadbeef + 73)) 1)
              victimValue = BS.replicate 8 0
              victimCost = Cost.bytestringCost model (BS.length victimValue)
              whaleBalance = supply - (nnintCost + balanceCost - victimCost)
              whale = makeAddressFromInt (0xdeadbeef + 74)
          -- Step 2 has to land strictly below the minimum, and the whale's
          -- balance has to stay a legal nonnegative amount.
          assertBool "step 2 leaves the range" (victimCost > nnintCost + 1)
          assertBool "whale balance is legal" (victimCost <= nnintCost + balanceCost)
          -- Seeded before the invariants are enabled, so only its deletion,
          -- the storage refund, reaches the running sum.
          applyChanges dao $ \w -> ChangeSet.put w victimKey kBytes victimValue
          enableDebugInvariants dao model kSingleShardIdentity
          applyChanges dao $ \w -> ChangeSet.put w supplyDbKey kNNInt128 (int128ToXdrBytes supply)
          applyChanges dao $ \w -> ChangeSet.remove w victimKey
          applyChanges dao $ \w -> do
            ChangeSet.put w (makeAddressKey whale PrefixBalance) kNNInt128 (int128ToXdrBytes whaleBalance)
            -- The age row accompanies every balance creation; without it the
            -- native-token age invariant reports the balance as unpaired.
            ChangeSet.put w (makeAddressKey whale PrefixNativeTokenAge) 0 (nativeTokenAgeValue (emptyAge whale))
          checkInvariants dao >>= (@?= True)
    ]

--------------------------------------------------------------------------------
-- Each invariant, fed directly

absent :: HogDbStatus DBItem
absent = Left ENotFound

row :: Word8 -> BS.ByteString -> HogDbStatus DBItem
row ty value = Right (DBItem ty value)

-- Whether the conservation tally over these changes ends at zero.
conserved :: StorageCostModel -> [(BS.ByteString, HogDbStatus DBItem, HogDbStatus DBItem)] -> IO Bool
conserved model changes = do
  inv <- nativeTokenConservationInvariant model
  forM_ changes $ \(key, old, new) -> invLogItemChange inv key old new
  invCheck inv

conservationTests :: TestTree
conservationTests =
  testGroup
    "native token conservation"
    [ testCase "a transfer conserves" $
        conserved
          model
          [ (balanceKey 1, row kNNInt128 (int128ToXdrBytes 500), row kNNInt128 (int128ToXdrBytes 200))
          , (balanceKey 2, row kNNInt128 (int128ToXdrBytes 0), row kNNInt128 (int128ToXdrBytes 300))
          ]
          >>= (@?= True)
    , testCase "a new balance row locks the balance cost" $ do
        -- 5000 leaves one address; the new row holds 5000 less its own cost.
        conserved
          model
          [ (balanceKey 1, row kNNInt128 (int128ToXdrBytes 10000), row kNNInt128 (int128ToXdrBytes 5000))
          , (balanceKey 2, absent, row kNNInt128 (int128ToXdrBytes (5000 - Cost.balanceCost model)))
          ]
          >>= (@?= True)
        conserved
          model
          [ (balanceKey 1, row kNNInt128 (int128ToXdrBytes 10000), row kNNInt128 (int128ToXdrBytes 5000))
          , (balanceKey 2, absent, row kNNInt128 (int128ToXdrBytes 5000))
          ]
          >>= (@?= False)
    , testCase "storage paid from a balance conserves, item by item type" $ do
        let paid cost key old new =
              conserved
                model
                [ (balanceKey 1, row kNNInt128 (int128ToXdrBytes 1000000), row kNNInt128 (int128ToXdrBytes (1000000 - cost)))
                , (key, old, new)
                ]
        paid (Cost.nnintCost model) (dataKey 1) absent (row kNNInt128 (int128ToXdrBytes 7)) >>= (@?= True)
        paid (Cost.bytestringCost model 5) (dataKey 2) absent (row kBytes "hello") >>= (@?= True)
        paid (Cost.bytestringCost model 5 - Cost.bytestringCost model 2) (dataKey 2) (row kBytes "hi") (row kBytes "hello")
          >>= (@?= True)
        paid (Cost.retrocausalQueueCost model 3) (dataKey 3) absent (row kRetrocausalQueue (encode (queue 3)))
          >>= (@?= True)
        -- An empty queue costs nothing.
        paid 0 (dataKey 3) absent (row kRetrocausalQueue (encode (queue 0))) >>= (@?= True)
        paid (Cost.authDataCost model 2) (makeAddressKey (makeAddressFromInt 9) PrefixAddressAuthData) absent (row 0 (encode (auth 2)))
          >>= (@?= True)
        paid (Cost.deploymentCost model deployment) (makeAddressKey (makeAddressFromInt 9) PrefixAddressMetadata) absent (row 0 (encode deployment))
          >>= (@?= True)
        paid (Cost.replayCacheCost model 4) (makeAddressKey (makeAddressFromInt 9) PrefixReplayCache) absent (row 0 (encode (replayMeta 4)))
          >>= (@?= True)
        -- Paying too little is caught.
        paid 1 (dataKey 1) absent (row kNNInt128 (int128ToXdrBytes 7)) >>= (@?= False)
    , testCase "rows that pay no storage cost are ignored" $
        conserved
          model
          [ (makeContractCodeKey (BS.replicate 32 1), absent, row 0 "code")
          , (makeContractRefcountKey (BS.replicate 32 1), absent, row kContractRefcount (BS.replicate 8 1))
          , ("<DBTIP", absent, row 0 "tip")
          , (makeAddressKey (makeAddressFromInt 9) PrefixNativeTokenAge, absent, row 0 "age")
          , (makeRetrocausalQueueBlockKey (makeItemKeyFromInt (makeAddressFromInt 9) 1) 4, absent, row 0 "block")
          , -- A replay cache's cost is charged on its metadata row alone.
            (makeReplayCacheDataKey (makeAddressFromInt 9) 12, absent, row 0 "nonces")
          ]
          >>= (@?= True)
    , testCase "minting raises the supply counter and a balance together" $ do
        let minted = 1000 + Cost.nnintCost model + Cost.balanceCost model
            mint counter =
              conserved
                model
                [ (supplyDbKey, absent, row kNNInt128 (int128ToXdrBytes counter))
                , (balanceKey 1, absent, row kNNInt128 (int128ToXdrBytes 1000))
                ]
        -- The counter covers the balance and the storage both rows lock.
        mint minted >>= (@?= True)
        mint (minted - 1) >>= (@?= False)
    , testCase "an imbalance beyond 128 bits is still an imbalance" $
        conserved
          model
          [ (supplyDbKey, absent, row kNNInt128 (int128ToXdrBytes int128Max))
          , (supplyDbKey, row kNNInt128 (int128ToXdrBytes 0), row kNNInt128 (int128ToXdrBytes int128Max))
          ]
          >>= (@?= False)
    ]
  where
    model = Cost.defaultCostModel
    balanceKey n = makeAddressKey (makeAddressFromInt n) PrefixBalance
    dataKey n = makeContractDataKey (makeItemKeyFromInt (makeAddressFromInt 5) n)
    queue live =
      RetrocausalQueueMetadata
        { consume_state = RetrocausalQueuePastBlockConsumeDelta {max_fully_consumed_block_number = 0, partial_consumed_number = 0}
        , max_live_block_num = if live == 0 then 0 else 1
        , live_entries = live
        }
    key32 = PublicKey'Ed25519 (BS.replicate 32 7)
    auth n =
      AddressAuthData
        { public_keys = V.generate 21 (\i -> if i < (n :: Int) then Just PublicKeyConfig {key = key32, max_weight = 1} else Nothing)
        , required_weight = 1
        , last_written_height = 0
        }
    deployment = DeployedContractHash {hash = BS.replicate 32 3, contract_size = 100, contract_type = ContractType'kRv32}
    replayMeta n = ReplayCacheMetadata {size = n, heights = V.empty}

ageTests :: TestTree
ageTests =
  testGroup
    "native token age"
    [ testCase "rows created together hold" $ paired [(bal 1, absent, present), (age 1, absent, present)] >>= (@?= True)
    , testCase "rows deleted together hold" $ paired [(bal 1, present, absent), (age 1, present, absent)] >>= (@?= True)
    , testCase "a balance created alone is a violation" $ paired [(bal 1, absent, present)] >>= (@?= False)
    , testCase "an age row created alone is a violation" $ paired [(age 1, absent, present)] >>= (@?= False)
    , testCase "an age row deleted alone is a violation" $
        paired [(bal 1, present, present), (age 1, present, absent)] >>= (@?= False)
    , testCase "rewrites of existing rows are not existence changes" $
        paired [(bal 1, present, present), (age 2, present, present)] >>= (@?= True)
    , testCase "addresses are judged separately" $
        paired [(bal 1, absent, present), (age 2, absent, present)] >>= (@?= False)
    , testCase "other rows are ignored" $
        paired [(makeAddressKey (makeAddressFromInt 1) PrefixAddressAuthData, absent, present)] >>= (@?= True)
    ]
  where
    present = row 0 "x"
    bal n = makeAddressKey (makeAddressFromInt n) PrefixBalance
    age n = makeAddressKey (makeAddressFromInt n) PrefixNativeTokenAge
    paired changes = do
      inv <- nativeTokenAgeInvariant
      forM_ changes $ \(key, old, new) -> invLogItemChange inv key old new
      invCheck inv
