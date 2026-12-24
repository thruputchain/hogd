#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <future>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "contract.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/container/flat_key_set.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/runtime/item/contract_load_key.h"
#include "hogd/hog_exec/runtime/item/database_proxy.h"
#include "hogd/hog_exec/runtime/item/frame_item_key.h"
#include "hogd/hog_exec/runtime/item/item_view_type.h"
#include "hogd/hog_exec/runtime/item/snapshot_storage_item.h"
#include "hogd/hog_exec/runtime/item/storage_snapshot_cache.h"
#include "hogd/hog_exec/runtime/test_util/block_snapshot_server.h"
#include "hogd/hog_exec/runtime/test_util/wire_item.h"
#include "hogd/hog_exec/shared.h"
#include "precompiles.hh"
#include "rpc_types.hh"
#include "storage_item.hh"
#include "types.hh"
#include "x23/serialize.h"

namespace hogd {
namespace {

ContractAddress
address_of(uint8_t seed)
{
  ContractAddress address{};
  for (size_t i = 0; i < address.size(); ++i) {
    address[i] = static_cast<uint8_t>(seed + i);
  }
  return address;
}

StorageKeyContractData
data_key_of(uint8_t seed)
{
  StorageKeyContractData key{};
  for (size_t i = 0; i < key.size(); ++i) {
    key[i] = static_cast<uint8_t>((seed * 3) + i);
  }
  return key;
}

AddressAndKey
contract_data_addrkey(uint8_t seed)
{
  StorageKey key(StorageKeyType::ContractData);
  key.contract_data_key() = data_key_of(seed);
  return AddressAndKey{.address = address_of(seed), .key = key};
}

Bytestring
make_bytestring(std::string_view str)
{
  Bytestring bytestring;
  bytestring.resize_uninitialized(str.size());
  std::memcpy(bytestring.data(), str.data(), str.size());
  return bytestring;
}

// The cache is keyed by FrameItemKey. The syscall path probes it with the key
// it built for the frame maps; tests and tooling probe it with the XDR
// AddressAndKey. Both must land on the same entry, or a first touch through
// one path would miss what the other loaded.
class StorageSnapshotCacheTest : public ::testing::Test {
protected:
  void SetUp() override
  {
    server_.start_server(/*port=*/0);
    db_proxy_ = std::make_unique<DatabaseProxy>(
        LocalMockDB{.read_port_number_ = server_.port()});
    cache_ = new_cache();
    auto res = cache_->load_db_tip()();
    if (!res.has_value()) [[unlikely]] {
      panic("StorageSnapshotCacheTest::SetUp: failed to load db tip: {}",
            res.error());
    }
  }

  constexpr static BlockID kBlock{1};
  constexpr static BlockExecutionContext kBlockExecution{.block_height = 1,
                                                         .block_timepoint = 0};

  // A cache for the server's block that holds nothing yet.
  std::unique_ptr<StorageSnapshotCache> new_cache()
  {
    return std::make_unique<StorageSnapshotCache>(kBlock, kBlockExecution,
                                                  *db_proxy_);
  }

  // Resets cache_ and opens it on the server's block again, as the executor
  // does with a recycled cache.
  void reset_and_reopen_cache()
  {
    // NOLINTNEXTLINE(readability-ambiguous-smartptr-reset-call)
    cache_->reset();
    cache_->set_block_id(kBlock);
    cache_->set_block_execution_context(kBlockExecution);
    CHECK(cache_->load_db_tip()().has_value());
  }

  void seed_bytestring(AddressAndKey const &addrkey, std::string_view text)
  {
    server_->impl()->setup_create_item(addrkey, make_bytestring_item(
                                                    make_bytestring(text)));
  }

  BlockSnapshotServer server_ = BlockSnapshotServer(/*block_id=*/1);
  std::unique_ptr<DatabaseProxy> db_proxy_;
  std::unique_ptr<StorageSnapshotCache> cache_;
};

TEST_F(StorageSnapshotCacheTest, FrameKeyAndXdrKeyShareOneEntry)
{
  const AddressAndKey addrkey = contract_data_addrkey(3);
  seed_bytestring(addrkey, "value-3");

  // The syscall path's key: built from the address and the 32-byte key with
  // no XDR union in between. This lookup fills the cache.
  auto via_frame = cache_->try_get_snapshot_item(
      FrameItemKey::contract_data(address_of(3), data_key_of(3)))();
  ASSERT_TRUE(via_frame.has_value());
  ASSERT_NE(via_frame.value(), nullptr);
  EXPECT_EQ(via_frame.value()->type(), ItemViewType::kBytestring);
  EXPECT_TRUE(std::ranges::equal(via_frame.value()->bytestring(),
                                 make_bytestring("value-3")));

  // The XDR path finds the same entry, not a second copy.
  auto via_xdr = cache_->try_get_snapshot_item(addrkey)();
  ASSERT_TRUE(via_xdr.has_value());
  EXPECT_EQ(via_xdr.value(), via_frame.value());
}

TEST_F(StorageSnapshotCacheTest, NegativeLookupIsCachedUnderTheFrameKey)
{
  const AddressAndKey addrkey = contract_data_addrkey(4);

  auto via_xdr = cache_->try_get_snapshot_item(addrkey)();
  ASSERT_TRUE(via_xdr.has_value());
  ASSERT_NE(via_xdr.value(), nullptr);
  EXPECT_EQ(via_xdr.value()->type(), std::nullopt);

  auto via_frame = cache_->try_get_snapshot_item(
      FrameItemKey::contract_data(address_of(4), data_key_of(4)))();
  ASSERT_TRUE(via_frame.has_value());
  EXPECT_EQ(via_frame.value(), via_xdr.value());
}

// Each bytestring's bytes stay valid until the cache is reset, whatever is
// loaded after it; after a reset the cache loads them again.
TEST_F(StorageSnapshotCacheTest, BytestringsSurviveUntilResetAndReload)
{
  constexpr size_t kItems = 4;
  constexpr size_t kItemBytes = 40'000;
  const auto value_of = [](size_t i) {
    return Bytestring(kItemBytes, static_cast<uint8_t>('a' + i));
  };
  for (size_t i = 0; i < kItems; ++i) {
    server_->impl()->setup_create_item(contract_data_addrkey(10 + i),
                                       make_bytestring_item(value_of(i)));
  }

  const auto expect_all_loaded = [&] {
    std::array<const SnapshotStorageItem *, kItems> items{};
    for (size_t i = 0; i < kItems; ++i) {
      auto item =
          cache_->try_get_snapshot_item(contract_data_addrkey(10 + i))();
      ASSERT_TRUE(item.has_value());
      ASSERT_NE(item.value(), nullptr);
      items[i] = item.value();
    }
    // Checked only once all are loaded: a later load must not disturb the
    // bytes of an earlier one.
    for (size_t i = 0; i < kItems; ++i) {
      ASSERT_EQ(items[i]->type(), ItemViewType::kBytestring);
      EXPECT_TRUE(std::ranges::equal(items[i]->bytestring(), value_of(i)));
    }
  };
  expect_all_loaded();

  reset_and_reopen_cache();
  expect_all_loaded();
}

// With enough keys that the cache's maps grow, every item stays where it was
// put until the reset, and the cache fills again after it.
TEST_F(StorageSnapshotCacheTest, ManyKeysSurviveUntilResetAndReload)
{
  constexpr uint32_t kKeys = 20'000;
  const auto key_of = [](uint32_t i) {
    StorageKey key(StorageKeyType::ContractData);
    std::memcpy(key.contract_data_key().data(), &i, sizeof(i));
    return AddressAndKey{.address = address_of(1), .key = key};
  };

  for (int round = 0; round < 2; ++round) {
    std::vector<const SnapshotStorageItem *> items;
    items.reserve(kKeys);
    for (uint32_t i = 0; i < kKeys; ++i) {
      auto item = cache_->try_get_snapshot_item(key_of(i))();
      ASSERT_TRUE(item.has_value());
      ASSERT_NE(item.value(), nullptr);
      items.push_back(item.value());
    }
    // Once all are loaded, each key still finds the item it first got.
    for (uint32_t i = 0; i < kKeys; ++i) {
      auto again = cache_->try_get_snapshot_item(key_of(i))();
      ASSERT_TRUE(again.has_value());
      ASSERT_EQ(again.value(), items[i]);
      ASSERT_EQ(items[i]->type(), std::nullopt);
    }

    reset_and_reopen_cache();
  }
}

// Two payload-less key types under one address are different entries: the
// key type is part of the flat key, so the cache cannot conflate them. (Both
// types here are ones the cache serves; Metadata is answered by the
// deployment cache instead and make_variant rejects it.)
TEST_F(StorageSnapshotCacheTest, PayloadlessKeyTypesAreDistinctEntries)
{
  const AddressAndKey auth{.address = address_of(5),
                           .key = StorageKey(StorageKeyType::AuthData)};
  const AddressAndKey meta{.address = address_of(5),
                           .key = StorageKey(
                               StorageKeyType::FreeNativeTokenBalance)};

  auto auth_item = cache_->try_get_snapshot_item(auth)();
  auto meta_item = cache_->try_get_snapshot_item(meta)();
  ASSERT_TRUE(auth_item.has_value());
  ASSERT_TRUE(meta_item.has_value());
  ASSERT_NE(auth_item.value(), nullptr);
  ASSERT_NE(meta_item.value(), nullptr);
  EXPECT_NE(auth_item.value(), meta_item.value());

  // And each is found again by its frame key.
  EXPECT_EQ(cache_->try_get_snapshot_item(FrameItemKey::from(auth))().value(),
            auth_item.value());
  EXPECT_EQ(cache_->try_get_snapshot_item(FrameItemKey::from(meta))().value(),
            meta_item.value());
}

// A key counts as loaded once per cache, however often it is read afterwards,
// a key with nothing under it included.
TEST_F(StorageSnapshotCacheTest, CountsItemLoadsNotLookups)
{
  const uint64_t loads = snapshot_cache_item_load_count_metric.value();
  const uint64_t bytes = snapshot_cache_item_load_bytes_metric.value();

  const AddressAndKey present = contract_data_addrkey(6);
  seed_bytestring(present, "value-6");
  const size_t present_bytes =
      x23::xdr_size(make_bytestring_item(make_bytestring("value-6")));
  ASSERT_GT(present_bytes, 0U);

  ASSERT_TRUE(cache_->try_get_snapshot_item(present)().has_value());
  EXPECT_EQ(snapshot_cache_item_load_count_metric.value(), loads + 1);
  EXPECT_EQ(snapshot_cache_item_load_bytes_metric.value(),
            bytes + present_bytes);

  // A hit, by either key form, loads nothing.
  ASSERT_TRUE(cache_->try_get_snapshot_item(present)().has_value());
  ASSERT_TRUE(
      cache_->try_get_snapshot_item(FrameItemKey::from(present))().has_value());
  EXPECT_EQ(snapshot_cache_item_load_count_metric.value(), loads + 1);

  // A key the snapshot holds nothing under is a load of no bytes.
  ASSERT_TRUE(
      cache_->try_get_snapshot_item(contract_data_addrkey(7))().has_value());
  EXPECT_EQ(snapshot_cache_item_load_count_metric.value(), loads + 2);
  EXPECT_EQ(snapshot_cache_item_load_bytes_metric.value(),
            bytes + present_bytes);
}

// try_get_deployed_contract() looks up a deployment and then its code, as far
// as the transaction's loads allow, and reports the loads it took. What it
// takes and what it returns must depend on the transaction alone, never on
// what other transactions left in the block's cache: the transaction is
// charged for the one and runs on the other.
class DeployedContractLookupTest : public StorageSnapshotCacheTest {
protected:
  // The contract seed_deployment() deploys.
  static Contract seeded_contract()
  {
    Contract contract(ContractType::kNative);
    contract.native_contract_id() =
        HogexecPrecompiledNativeContracts::kNativeContractNativeToken;
    return contract;
  }

  // Seeds a native contract deployed at [address], and returns its code's
  // hash.
  SHA256Hash seed_deployment(ContractAddress const &address)
  {
    const Contract contract = seeded_contract();
    const SHA256Hash code = sha256(contract);
    server_->impl()->setup_create_contract(contract);
    server_->impl()->setup_create_deployment(
        address, DeployedContractHash{.hash = code,
                                      .contract_size = 0,
                                      .contract_type = ContractType::kNative});
    return code;
  }

  // What other transactions can leave in the block's cache for a deployed
  // contract: its deployment (GetContractHash), its code (loaded for another
  // address), or both, linked (an invoke). A cache state is any combination.
  constexpr static unsigned kDeploymentCached = 1;
  constexpr static unsigned kCodeCached = 2;
  constexpr static unsigned kInvoked = 4;
  constexpr static unsigned kCacheStates = 8;

  // A new cache in [state], for the contract at [addr] whose code hashes to
  // [code].
  std::unique_ptr<StorageSnapshotCache>
  cache_in_state(ContractAddress const &addr, SHA256Hash const &code,
                 unsigned state)
  {
    auto cache = new_cache();
    if ((state & kDeploymentCached) != 0) {
      EXPECT_TRUE(cache->try_get_deployed_contract_hash(addr)().has_value());
    }
    if ((state & kCodeCached) != 0) {
      EXPECT_TRUE(cache->try_get_contract_entry(code)().has_value());
    }
    if ((state & kInvoked) != 0) {
      FlatKeySet<ContractLoadKey> other_transaction;
      EXPECT_TRUE(
          cache
              ->try_get_deployed_contract(addr, {.loaded = other_transaction,
                                                 .new_loads = 2})()
              .has_value());
    }
    return cache;
  }
};

// NOLINTBEGIN(bugprone-unchecked-optional-access)

// The lookup adds the loads it makes to the transaction's and is charged for
// them, whatever the cache holds.
TEST_F(DeployedContractLookupTest, RecordsItsLoads)
{
  const ContractAddress addr = address_of(1);
  const SHA256Hash code = seed_deployment(addr);

  FlatKeySet<ContractLoadKey> cold;
  auto first = cache_->try_get_deployed_contract(addr, {.loaded = cold,
                                                        .new_loads = 2})();
  ASSERT_TRUE(first.has_value());
  ASSERT_NE(first->deployed, nullptr);
  EXPECT_EQ(first->deployed->hash.hash, code);
  EXPECT_NE(first->deployed->entry, nullptr);
  EXPECT_FALSE(first->out_of_loads);
  EXPECT_EQ(first->db_rpcs, 2U);
  EXPECT_EQ(cold.size(), 2U);
  EXPECT_TRUE(cold.contains(ContractLoadKey::deployment(addr)));
  EXPECT_TRUE(cold.contains(ContractLoadKey::code(code)));

  FlatKeySet<ContractLoadKey> warm;
  auto second = cache_->try_get_deployed_contract(addr, {.loaded = warm,
                                                         .new_loads = 2})();
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second->deployed, first->deployed);
  EXPECT_FALSE(second->out_of_loads);
  EXPECT_EQ(second->db_rpcs, 2U);
  EXPECT_EQ(warm.size(), 2U);
  EXPECT_TRUE(warm.contains(ContractLoadKey::deployment(addr)));
  EXPECT_TRUE(warm.contains(ContractLoadKey::code(code)));
}

// A contract counts once it is loaded, not when a deployment naming it is, and
// not again when a second lookup finds it cached. A hash with no contract
// under it counts nothing.
TEST_F(DeployedContractLookupTest, CountsContractLoads)
{
  const uint64_t loads = snapshot_cache_contract_load_count_metric.value();
  const uint64_t bytes = snapshot_cache_contract_load_bytes_metric.value();

  const ContractAddress addr = address_of(1);
  const SHA256Hash code = seed_deployment(addr);
  const size_t contract_bytes = x23::xdr_size(seeded_contract());

  ASSERT_TRUE(cache_->try_get_deployed_contract_hash(addr)().has_value());
  EXPECT_EQ(snapshot_cache_contract_load_count_metric.value(), loads);

  ASSERT_TRUE(cache_->try_get_contract_entry(code)().has_value());
  EXPECT_EQ(snapshot_cache_contract_load_count_metric.value(), loads + 1);
  EXPECT_EQ(snapshot_cache_contract_load_bytes_metric.value(),
            bytes + contract_bytes);

  ASSERT_TRUE(cache_->try_get_contract_entry(code)().has_value());
  SHA256Hash missing = code;
  missing[0] ^= 0xff;
  auto none = cache_->try_get_contract_entry(missing)();
  ASSERT_TRUE(none.has_value());
  EXPECT_EQ(none.value(), nullptr);
  EXPECT_EQ(snapshot_cache_contract_load_count_metric.value(), loads + 1);
  EXPECT_EQ(snapshot_cache_contract_load_bytes_metric.value(),
            bytes + contract_bytes);
}

// With one new load the lookup stops at the code and returns no deployment;
// the load it took stays recorded, so the next lookup needs only the code's.
TEST_F(DeployedContractLookupTest, OneNewLoadLeavesTheCode)
{
  const ContractAddress addr = address_of(1);
  const SHA256Hash code = seed_deployment(addr);

  FlatKeySet<ContractLoadKey> loaded;
  auto first = cache_->try_get_deployed_contract(addr, {.loaded = loaded,
                                                        .new_loads = 1})();
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->deployed, nullptr);
  EXPECT_TRUE(first->out_of_loads);
  EXPECT_EQ(first->db_rpcs, 1U);
  EXPECT_EQ(loaded.size(), 1U);
  EXPECT_TRUE(loaded.contains(ContractLoadKey::deployment(addr)));

  auto second = cache_->try_get_deployed_contract(addr, {.loaded = loaded,
                                                         .new_loads = 1})();
  ASSERT_TRUE(second.has_value());
  ASSERT_NE(second->deployed, nullptr);
  EXPECT_NE(second->deployed->entry, nullptr);
  EXPECT_FALSE(second->out_of_loads);
  EXPECT_EQ(second->db_rpcs, 1U);
  EXPECT_EQ(loaded.size(), 2U);
  EXPECT_TRUE(loaded.contains(ContractLoadKey::code(code)));
}

// Code the transaction already loaded, say for another deployment of it,
// takes no new load, whatever the cache holds.
TEST_F(DeployedContractLookupTest, LoadedCodeTakesNoNewLoad)
{
  const ContractAddress addr = address_of(1);
  const SHA256Hash code = seed_deployment(addr);

  for (unsigned state = 0; state < kCacheStates; ++state) {
    SCOPED_TRACE(testing::Message() << "cache state " << state);
    auto cache = cache_in_state(addr, code, state);
    FlatKeySet<ContractLoadKey> loaded;
    loaded.insert(ContractLoadKey::code(code));
    auto lookup = cache->try_get_deployed_contract(addr, {.loaded = loaded,
                                                          .new_loads = 1})();
    ASSERT_TRUE(lookup.has_value());
    ASSERT_NE(lookup->deployed, nullptr);
    EXPECT_NE(lookup->deployed->entry, nullptr);
    EXPECT_FALSE(lookup->out_of_loads);
    EXPECT_EQ(lookup->db_rpcs, 1U);
    EXPECT_EQ(loaded.size(), 2U);
  }
}

// With no new load left, nothing is looked up.
TEST_F(DeployedContractLookupTest, NoNewLoadLooksUpNothing)
{
  const ContractAddress addr = address_of(1);
  seed_deployment(addr);

  FlatKeySet<ContractLoadKey> loaded;
  auto lookup = cache_->try_get_deployed_contract(addr, {.loaded = loaded,
                                                         .new_loads = 0})();
  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->deployed, nullptr);
  EXPECT_TRUE(lookup->out_of_loads);
  EXPECT_EQ(lookup->db_rpcs, 0U);
  EXPECT_TRUE(loaded.empty());
}

// What a lookup loads, and so what its transaction is charged, is the same
// whatever other transactions left in the block's cache: the deployment, then
// its code, as far as the new loads go. So is what it returns: the deployment
// only once both are loaded, even if the cache already holds it with its code.
TEST_F(DeployedContractLookupTest, ResultIgnoresCacheState)
{
  const ContractAddress addr = address_of(1);
  const SHA256Hash code = seed_deployment(addr);

  for (unsigned state = 0; state < kCacheStates; ++state) {
    for (size_t new_loads : {0U, 1U, 2U, 3U}) {
      SCOPED_TRACE(testing::Message() << "cache state " << state << ", "
                                      << new_loads << " new loads");
      auto cache = cache_in_state(addr, code, state);
      FlatKeySet<ContractLoadKey> loaded;
      auto lookup =
          cache->try_get_deployed_contract(addr, {.loaded = loaded,
                                                  .new_loads = new_loads})();
      ASSERT_TRUE(lookup.has_value());
      const size_t taken = std::min<size_t>(new_loads, 2);
      EXPECT_EQ(lookup->db_rpcs, taken);
      EXPECT_EQ(loaded.size(), taken);
      EXPECT_EQ(loaded.contains(ContractLoadKey::deployment(addr)), taken >= 1);
      EXPECT_EQ(loaded.contains(ContractLoadKey::code(code)), taken == 2);
      EXPECT_EQ(lookup->out_of_loads, taken < 2);
      EXPECT_EQ(lookup->deployed != nullptr, taken == 2);
      if (lookup->deployed != nullptr) {
        EXPECT_NE(lookup->deployed->entry, nullptr);
      }
    }
  }
}

// Loads the transaction has already made cost it nothing, even on a cache
// that holds none of them.
TEST_F(DeployedContractLookupTest, LoadedKeysAreFreeInAnyCacheState)
{
  const ContractAddress addr = address_of(1);
  const SHA256Hash code = seed_deployment(addr);

  for (unsigned state = 0; state < kCacheStates; ++state) {
    SCOPED_TRACE(testing::Message() << "cache state " << state);
    auto cache = cache_in_state(addr, code, state);
    FlatKeySet<ContractLoadKey> loaded;
    loaded.insert(ContractLoadKey::deployment(addr));
    loaded.insert(ContractLoadKey::code(code));
    auto lookup = cache->try_get_deployed_contract(addr, {.loaded = loaded,
                                                          .new_loads = 0})();
    ASSERT_TRUE(lookup.has_value());
    ASSERT_NE(lookup->deployed, nullptr);
    EXPECT_NE(lookup->deployed->entry, nullptr);
    EXPECT_FALSE(lookup->out_of_loads);
    EXPECT_EQ(lookup->db_rpcs, 0U);
    EXPECT_EQ(loaded.size(), 2U);
  }
}

// The same holds for a lookup whose deployment read is in flight while another
// transaction resolves the address: it finds the deployment cached with its
// code, and still returns it only if it has a new load for the code.
TEST_F(DeployedContractLookupTest, ResultIgnoresCodeCachedDuringItsRead)
{
  const ContractAddress addr = address_of(1);
  const SHA256Hash code = seed_deployment(addr);

  for (size_t new_loads : {1U, 2U}) {
    SCOPED_TRACE(testing::Message() << new_loads << " new loads");
    auto cache = new_cache();
    server_->impl()->setup_stall_deployment(addr);
    FlatKeySet<ContractLoadKey> loaded;
    auto in_flight = std::async(std::launch::async, [&] {
      return cache->try_get_deployed_contract(addr, {.loaded = loaded,
                                                     .new_loads = new_loads})();
    });
    server_->impl()->wait_for_stalled_deployment(addr);

    // No ASSERT until the read is released: the lookup would never finish.
    FlatKeySet<ContractLoadKey> other_transaction;
    auto other =
        cache->try_get_deployed_contract(addr, {.loaded = other_transaction,
                                                .new_loads = 2})();
    EXPECT_TRUE(other.has_value() && other->deployed != nullptr &&
                other->deployed->entry != nullptr);
    server_->impl()->release_stalled_deployment(addr);

    auto lookup = in_flight.get();
    ASSERT_TRUE(lookup.has_value());
    EXPECT_EQ(lookup->db_rpcs, new_loads);
    EXPECT_EQ(loaded.size(), new_loads);
    EXPECT_TRUE(loaded.contains(ContractLoadKey::deployment(addr)));
    EXPECT_EQ(loaded.contains(ContractLoadKey::code(code)), new_loads == 2);
    EXPECT_EQ(lookup->out_of_loads, new_loads < 2);
    EXPECT_EQ(lookup->deployed != nullptr, new_loads == 2);
    if (lookup->deployed != nullptr) {
      EXPECT_NE(lookup->deployed->entry, nullptr);
    }
  }
}

// An address with nothing deployed is charged for its deployment load alone,
// whether or not the cache already knows it is empty.
TEST_F(DeployedContractLookupTest, EmptyAddressChargeIgnoresCacheState)
{
  const ContractAddress addr = address_of(1);

  for (bool known_empty : {false, true}) {
    for (size_t new_loads : {0U, 1U, 2U}) {
      SCOPED_TRACE(testing::Message() << "known empty " << known_empty << ", "
                                      << new_loads << " new loads");
      auto cache = new_cache();
      if (known_empty) {
        ASSERT_TRUE(cache->try_get_deployed_contract_hash(addr)().has_value());
      }
      FlatKeySet<ContractLoadKey> loaded;
      auto lookup =
          cache->try_get_deployed_contract(addr, {.loaded = loaded,
                                                  .new_loads = new_loads})();
      ASSERT_TRUE(lookup.has_value());
      const size_t taken = std::min<size_t>(new_loads, 1);
      EXPECT_EQ(lookup->deployed, nullptr);
      EXPECT_EQ(lookup->out_of_loads, taken == 0);
      EXPECT_EQ(lookup->db_rpcs, taken);
      EXPECT_EQ(loaded.size(), taken);
      EXPECT_EQ(loaded.contains(ContractLoadKey::deployment(addr)), taken == 1);
    }
  }
}

// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
} // namespace hogd
