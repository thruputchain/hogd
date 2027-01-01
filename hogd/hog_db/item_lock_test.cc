#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <format>
#include <limits>
#include <memory>
#include <new> // NOLINT(misc-include-cleaner)
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "db_conflict.hh"

#include "address_auth.hh"
#include "auth_claim.hh"
#include "contract.hh"
#include "hogd/base/io.h"
#include "hogd/base/log.h"
#include "hogd/base/test_support/alloc_fault.h"
#include "hogd/base/types.h"
#include "hogd/container/merkle/allocator.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock.h"
#include "hogd/hog_db/item_lock/balance_lock.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/item_lock/new_deployment_lock.h"
#include "hogd/hog_db/item_lock/nnint128_lock.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "retrocausal_queue.hh"
#include "transaction.hh" // NOLINT(misc-include-cleaner)
#include "types.hh"
#include "x23/cleanup.h"
#include "x23/vec.h"
#include "x23/x23.h"

namespace hogd {

namespace {
ItemChange
make_nnint_change(int128_t set, int128_t add)
{
  return NNInt128(set, add);
}

ItemChange
make_bytestring_change(std::vector<uint8_t> data)
{
  return Bytes(std::as_bytes(std::span(data)));
}

ItemChange
make_new_contract_change(size_t len)
{
  Contract contract(ContractType::kRv32);
  contract.rv32_contract().data.resize_uninitialized(len);
  std::ranges::fill(contract.rv32_contract().data, uint8_t{5});
  return NewContractData(std::move(contract));
}

ItemChange
make_rcq_insert_change(uint8_t value)
{
  RetrocausalQueueDelta delta;
  delta.insert.added_entries.push_back(QueueEntry{value});
  return ItemChange(RetrocausalQueueIt(std::move(delta)));
}

// The observation-only delta a validator pushes to replay a concurrent read.
ItemChange
make_rcq_observation_change(uint8_t value)
{
  RetrocausalQueueDelta delta;
  delta.observed_concurrent_entries.push_back(QueueEntry{value});
  return ItemChange(RetrocausalQueueIt(std::move(delta)));
}

ItemChange
make_deletion_change()
{
  return Deletion();
}

DeployedContractHash
make_deployed_hash(uint8_t value, uint32_t contract_size)
{
  DeployedContractHash hash{};
  hash.hash.fill(value);
  hash.contract_size = contract_size;
  hash.contract_type = ContractType::kRv32;
  return hash;
}

ItemChange
make_deploy_change(uint8_t value, uint32_t contract_size)
{
  return DeployedContractData(make_deployed_hash(value, contract_size));
}

AddressAuthData
make_base_auth_data(
    std::unordered_map<uint32_t, PublicKeyConfigOpt> public_keys)
{
  AddressAuthData base_auth_data{};
  for (auto &[key_id, pk] : public_keys) {
    base_auth_data.public_keys[key_id] = std::move(pk);
  }
  return base_auth_data;
}

// An ItemLock snapshot of an auth row holding public_keys. The lock borrows
// the row, as from a BlockTX; the row lives until the test binary exits.
std::pair<int128_t, ItemLockCacheData>
make_auth_snapshot(std::unordered_map<uint32_t, PublicKeyConfigOpt> public_keys)
{
  static std::vector<std::unique_ptr<const AddressAuthData>> rows;
  auto cache = ItemLockCacheData::from_auth_row(
      make_base_auth_data(std::move(public_keys)));
  rows.push_back(cache.take_cached_auth_row());
  return {0, std::move(cache)};
}

// Helper to create a PublicKey
PublicKey
make_test_key(uint8_t value)
{
  PublicKey key;
  key.ed25519().fill(value);
  return key;
}

// Helper to create a PublicKeyConfig
PublicKeyConfigOpt
make_test_pk_config(uint8_t value, Weight weight = 100)
{
  PublicKey key = make_test_key(value);
  return x23::Ptr<PublicKeyConfig>(
      new PublicKeyConfig{.key = key, .max_weight = weight});
}

constexpr StorageCostModel kTestCostModel =
    StorageCostModel(12000, 1, 1, 1, 1234);

// Like the context BlockTX passes to lock() and modify_lock(): no arena.
inline LockContext
make_lock_context()
{
  // These are never dereferenced in most lock implementations
  static HogDbDAO *dummy_dao = nullptr;
  static ItemKey dummy_key = make_item_key(make_address(0), 0);
  return LockContext(dummy_dao, 0, dummy_key, &kTestCostModel, nullptr);
}

// Like the context BlockTX passes to commit_change(), with [arena].
inline LockContext
make_commit_context(ValueArena &arena)
{
  LockContext ctx = make_lock_context();
  ctx.arena = &arena;
  return ctx;
}

// With an arena that stands in for BlockTX's lock-map arena; never reset.
inline LockContext
make_dummy_context()
{
  static ValueArena shared_arena;
  return make_commit_context(shared_arena);
}

inline LockContext
make_balance_context()
{
  static HogDbDAO *dummy_dao = nullptr;
  static ItemKey balance_key =
      make_address_balance_item_key(make_address(3809));
  return LockContext(dummy_dao, 0, balance_key, &kTestCostModel, nullptr);
}

// A real DAO over a temporary RAMDB, for lock types that read storage during
// admission (RCQ, replay cache).
inline HogDbDAO *
test_dao()
{
  static std::optional<Directory> dir;
  static std::optional<HogDbDAO> dao;
  if (!dao.has_value()) {
    auto dir_status = Directory::open_temporary();
    CHECK(static_cast<bool>(dir_status));
    dir.emplace(std::move(*dir_status));

    constexpr size_t kHeapSize = 10_MiB;
    auto db = Database::open(dir->get_path(),
                             Database::estimate_heap_size(kHeapSize), 0);
    CHECK(static_cast<bool>(db));
    dao.emplace(RAMDB(std::move(*db)));
  }
  return &*dao;
}

// [ctx] as BlockTX passes it to commit_change(): with the lock map's arena,
// which this shared one stands in for.
inline LockContext
committing(LockContext ctx)
{
  static ValueArena shared_arena;
  ctx.arena = &shared_arena;
  return ctx;
}

inline LockContext
make_rcq_context()
{
  static ItemKey dummy_key = make_item_key(make_address(0), 0);
  return LockContext(test_dao(), 0, dummy_key, &kTestCostModel, nullptr);
}

[[maybe_unused]] inline LockContext
make_replay_cache_context()
{
  static ItemKey replay_key = make_replay_cache_item_key(make_address(0));
  return LockContext(test_dao(), 0, replay_key, &kTestCostModel, nullptr);
}

// A deployment's first commit appends its code hash to [refcount_bumps].
inline LockContext
make_deploy_context(std::vector<const SHA256Hash *> &refcount_bumps)
{
  auto ctx = make_dummy_context();
  ctx.refcount_bumps = &refcount_bumps;
  return ctx;
}

} // namespace

TEST(ItemLockTest, BasicUsage)
{
  ItemLock lock(0); // creating item from empty storage slot
  auto first = make_nnint_change(100, 10);
  auto second = make_nnint_change(100, 20);

  // conflicting type
  auto conflicting = make_nnint_change(50, 30);

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), kTestCostModel.kBaseItemCost);

  auto r2 = lock.try_atomic_change_lock(nullptr, &second, make_dummy_context());
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value(), kTestCostModel.kBaseItemCost);

  auto r3 =
      lock.try_atomic_change_lock(nullptr, &conflicting, make_dummy_context());
  EXPECT_FALSE(r3.has_value());

  EXPECT_EQ(lock.commit_change(second, make_dummy_context()),
            kTestCostModel.kBaseItemCost);
  EXPECT_EQ(lock.commit_change(first, make_dummy_context()), 0);
}

TEST(ItemLockTest, CommitChangeWithSnapshotCost)
{
  ItemLock lock(10000); // creating item from empty storage slot
  auto first = make_nnint_change(100, 10);
  auto second = make_nnint_change(100, 20);
  auto third = make_nnint_change(100, 30);

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  EXPECT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), kTestCostModel.kBaseItemCost - 10000);

  auto r2 = lock.try_atomic_change_lock(nullptr, &second, make_dummy_context());
  EXPECT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value(), kTestCostModel.kBaseItemCost - 10000);

  EXPECT_EQ(lock.commit_change(second, make_dummy_context()),
            kTestCostModel.kBaseItemCost - 10000);

  // storage cost should be deterministic
  auto r4 = lock.try_atomic_change_lock(nullptr, &third, make_dummy_context());
  EXPECT_TRUE(r4.has_value());
  EXPECT_EQ(r4.value(), kTestCostModel.kBaseItemCost - 10000);

  EXPECT_EQ(lock.commit_change(third, make_dummy_context()), 0);
  EXPECT_EQ(lock.commit_change(first, make_dummy_context()), 0);
}

TEST(ItemLockTest, CommitChangeWithSnapshotCostReleaseNonPermamnentExclusive)
{
  ItemLock lock(kTestCostModel.kBaseItemCost +
                1000); // creating item from empty storage slot
  auto first = make_nnint_change(100, 10);
  auto second = make_nnint_change(100, 20);
  auto third = make_nnint_change(100, 30);

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), 0);

  auto r2 = lock.try_atomic_change_lock(nullptr, &second, make_dummy_context());
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value(), 0);

  EXPECT_EQ(lock.commit_change(second, make_dummy_context()), -1000);

  // storage cost should be deterministic
  auto r4 = lock.try_atomic_change_lock(nullptr, &third, make_dummy_context());
  ASSERT_TRUE(r4.has_value());
  EXPECT_EQ(r4.value(), 0);

  EXPECT_EQ(lock.commit_change(third, make_dummy_context()), 0);
  EXPECT_EQ(lock.commit_change(first, make_dummy_context()), 0);
}

TEST(ItemLockTest, NNIntChangeBase)
{
  ItemLock lock(0); // creating item from empty storage slot
  auto first = make_nnint_change(100, 10);
  auto second = make_nnint_change(200, 20);

  auto second_compat = make_nnint_change(200, 30);

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), kTestCostModel.kBaseItemCost);

  auto r2 = lock.try_atomic_change_lock(nullptr, &second, make_dummy_context());
  ASSERT_FALSE(r2.has_value());

  r2 = lock.try_atomic_change_lock(&first, &second, make_dummy_context());
  ASSERT_FALSE(r2.has_value());
  EXPECT_TRUE(second.narrow(first).has_value());
  ASSERT_TRUE(second.is_exclusive());
  r2 = lock.try_atomic_change_lock(&first, &second, make_dummy_context());
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value(), kTestCostModel.kBaseItemCost);

  EXPECT_FALSE(
      lock.try_atomic_change_lock(nullptr, &second_compat, make_dummy_context())
          .has_value());

  EXPECT_EQ(lock.commit_change(second, make_dummy_context()),
            kTestCostModel.kBaseItemCost);

  auto r3 = lock.try_atomic_change_lock(nullptr, &second_compat,
                                        make_dummy_context());
  ASSERT_TRUE(r3.has_value());
  EXPECT_EQ(r3.value(), kTestCostModel.kBaseItemCost);
  EXPECT_EQ(lock.commit_change(second_compat, make_dummy_context()), 0);
}

TEST(ItemLockTest, NNIntChangeExclusiveAfterCommit)
{
  ItemLock lock(0); // creating item from empty storage slot
  auto first = make_nnint_change(100, 10);
  auto first2 = make_nnint_change(100, 20);
  auto second = make_nnint_change(200, 20);

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), kTestCostModel.kBaseItemCost);

  EXPECT_EQ(lock.commit_change(first, make_dummy_context()),
            kTestCostModel.kBaseItemCost);

  // Now we can acquire a shared lock but not an exclusive lock

  ASSERT_FALSE(
      lock.try_atomic_change_lock(nullptr, &second, make_dummy_context())
          .has_value());

  auto r2 = lock.try_atomic_change_lock(nullptr, &first2, make_dummy_context());
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value(), kTestCostModel.kBaseItemCost);

  EXPECT_FALSE(
      lock.try_atomic_change_lock(&first2, &second, make_dummy_context())
          .has_value());

  ItemChange first2_copy = first2;
  EXPECT_TRUE(first2.narrow(second).has_value());

  ASSERT_TRUE(first2.is_exclusive());
  EXPECT_FALSE(
      lock.try_atomic_change_lock(&first2_copy, &first2, make_dummy_context())
          .has_value());
}

TEST(ItemLockTest, ChangeItemType)
{
  ItemLock lock(0); // creating item from empty storage slot
  auto first = make_nnint_change(100, 10);
  auto second = make_bytestring_change({1, 2, 3});

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), kTestCostModel.kBaseItemCost);

  ASSERT_FALSE(
      lock.try_atomic_change_lock(nullptr, &second, make_dummy_context())
          .has_value());

  EXPECT_TRUE(second.narrow(first).has_value());
  ASSERT_TRUE(second.is_exclusive());
  ASSERT_FALSE(
      lock.try_atomic_change_lock(nullptr, &second, make_dummy_context())
          .has_value());
  auto r2 = lock.try_atomic_change_lock(&first, &second, make_dummy_context());
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value(), kTestCostModel.get_bytestring_cost(3));

  EXPECT_EQ(lock.commit_change(second, make_dummy_context()),
            kTestCostModel.get_bytestring_cost(3));
}

TEST(ItemLockTest, SeveralBytestringAcquires)
{
  ItemLock lock(0); // creating item from empty storage slot
  auto first = make_bytestring_change({1, 2, 3});                 // 3 bytes
  auto second = make_bytestring_change({4, 5, 6, 7, 8});          // 5 bytes
  auto third = make_bytestring_change({7, 8, 9, 10, 11, 12, 13}); // 7 bytes

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), kTestCostModel.get_bytestring_cost(3));

  EXPECT_TRUE(second.narrow(first).has_value());
  ASSERT_TRUE(second.is_exclusive());
  auto r2 = lock.try_atomic_change_lock(&first, &second, make_dummy_context());
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value(), kTestCostModel.get_bytestring_cost(5));

  EXPECT_TRUE(third.narrow(second).has_value());
  auto r3 = lock.try_atomic_change_lock(&second, &third, make_dummy_context());
  ASSERT_TRUE(r3.has_value());
  EXPECT_EQ(r3.value(), kTestCostModel.get_bytestring_cost(7));

  EXPECT_EQ(lock.commit_change(third, make_dummy_context()),
            kTestCostModel.get_bytestring_cost(7));

  // same as third
  auto post_commit = make_bytestring_change({7, 8, 9, 10, 11, 12, 13});
  auto r4 =
      lock.try_atomic_change_lock(nullptr, &post_commit, make_dummy_context());
  ASSERT_TRUE(r4.has_value());
  EXPECT_EQ(r4.value(), kTestCostModel.get_bytestring_cost(7));
  EXPECT_EQ(lock.commit_change(post_commit, make_dummy_context()), 0);

  // can't acaquire exclusive lock now
  auto post_commit_exclusive = post_commit;
  EXPECT_TRUE(post_commit_exclusive.narrow(first).has_value());
  ASSERT_TRUE(post_commit_exclusive.is_exclusive());
  ASSERT_TRUE(
      lock.try_atomic_change_lock(nullptr, &post_commit, make_dummy_context())
          .has_value());
  ASSERT_FALSE(lock.try_atomic_change_lock(&post_commit, &post_commit_exclusive,
                                           make_dummy_context())
                   .has_value());
}

TEST(ItemLockTest, PermamentExclusiveInitial)
{
  ItemLock lock(kTestCostModel.kBaseItemCost + 1000);
  auto first = make_nnint_change(100, 10);
  first.set_permanent_exclusive();

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), -1000);

  EXPECT_EQ(lock.commit_change(first, make_dummy_context()), -1000);
}

TEST(ItemLockTest, PermamentExclusiveDowngrade)
{
  ItemLock lock(kTestCostModel.kBaseItemCost + 1000);
  auto first = make_nnint_change(100, 10);
  first.set_permanent_exclusive();
  auto second = make_nnint_change(200, 20);
  EXPECT_TRUE(second.narrow(first).has_value());

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), -1000);

  auto r2 = lock.try_atomic_change_lock(&first, &second, make_dummy_context());
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value(), 0);

  EXPECT_EQ(lock.commit_change(second, make_dummy_context()), -1000);
}

TEST(ItemLockTest, PermamentExclusiveUpgradeDowngrade)
{
  ItemLock lock(kTestCostModel.kBaseItemCost + 1000);
  auto first = make_nnint_change(100, 10);
  auto second = make_nnint_change(200, 20);
  EXPECT_TRUE(second.narrow(first).has_value());
  auto third = second;
  second.set_permanent_exclusive();

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), 0);

  auto r2 = lock.try_atomic_change_lock(&first, &second, make_dummy_context());
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value(), -1000);

  auto r3 = lock.try_atomic_change_lock(&second, &third, make_dummy_context());
  ASSERT_TRUE(r3.has_value());
  EXPECT_EQ(r3.value(), 0);

  EXPECT_EQ(lock.commit_change(third, make_dummy_context()), -1000);
}

TEST(ItemLockTest, PermamentExclusiveKeepsLock)
{
  ItemLock lock(kTestCostModel.kBaseItemCost + 1000);
  auto first = make_nnint_change(100, 10);
  first.set_permanent_exclusive();
  auto second = make_nnint_change(100, 20);

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), -1000);

  ASSERT_FALSE(
      lock.try_atomic_change_lock(nullptr, &second, make_dummy_context())
          .has_value());

  EXPECT_EQ(lock.commit_change(first, make_dummy_context()), -1000);

  // second should not conflict with first, except that first is permanent
  // exclusive
  ASSERT_FALSE(
      lock.try_atomic_change_lock(nullptr, &second, make_dummy_context())
          .has_value());
}

TEST(ItemLockTest, DeletionChange)
{
  ItemLock lock(0); // creating item from empty storage slot
  auto first = make_deletion_change();
  auto second = make_deletion_change();
  auto third = make_deletion_change();

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), 0);

  r1 = lock.try_atomic_change_lock(&first, &third, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), 0);

  auto r2 = lock.try_atomic_change_lock(nullptr, &second, make_dummy_context());
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value(), 0);

  EXPECT_EQ(lock.commit_change(second, make_dummy_context()), 0);
  EXPECT_EQ(lock.commit_change(third, make_dummy_context()), 0);
}

TEST(ItemLockTest, DeletionChangeReleaseCost)
{
  ItemLock lock(100); // creating item from empty storage slot
  auto first = make_deletion_change();
  auto second = make_deletion_change();

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), 0);

  auto r2 = lock.try_atomic_change_lock(nullptr, &second, make_dummy_context());
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value(), 0);

  EXPECT_EQ(lock.commit_change(second, make_dummy_context()), -100);
  EXPECT_EQ(lock.commit_change(first, make_dummy_context()), 0);
}

TEST(ItemLockTest, DeletionChangePermamentExclusiveRelease)
{
  ItemLock lock(100);
  auto first = make_deletion_change();
  first.set_permanent_exclusive();
  auto second = make_deletion_change();

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), -100);

  auto r2 = lock.try_atomic_change_lock(nullptr, &second, make_dummy_context());
  ASSERT_FALSE(r2.has_value());

  EXPECT_EQ(lock.commit_change(first, make_dummy_context()), -100);
}

TEST(ItemLockTest, AuthAddKey)
{
  // start with 1 initial key
  ItemLock lock(make_auth_snapshot({{0, make_test_pk_config(1)}}));
  AuthDataItem first;
  first.set_new_pk(1, make_test_pk_config(2));
  ItemChange first_change(std::move(first));

  auto r1 =
      lock.try_atomic_change_lock(nullptr, &first_change, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), kTestCostModel.get_auth_data_cost(2));

  EXPECT_EQ(lock.commit_change(first_change, make_dummy_context()),
            kTestCostModel.get_auth_data_cost(2));
}

TEST(ItemLockTest, ChangeKey)
{
  ItemLock lock(make_auth_snapshot({{0, make_test_pk_config(1)}}));
  AuthDataItem first;
  first.set_new_pk(0, make_test_pk_config(2));
  ItemChange first_change(std::move(first));

  auto r1 =
      lock.try_atomic_change_lock(nullptr, &first_change, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), kTestCostModel.get_auth_data_cost(1));

  EXPECT_EQ(lock.commit_change(first_change, make_dummy_context()),
            kTestCostModel.get_auth_data_cost(1));
}

TEST(ItemLockTest, DISABLED_AuthAddKeyMultiple)
{
  ItemLock lock(make_auth_snapshot({{0, make_test_pk_config(1)}}));
  AuthDataItem first;
  first.set_new_pk(1, make_test_pk_config(2));
  ItemChange first_change(std::move(first));

  // NOLINTBEGIN(performance-unnecessary-copy-initialization)
  ItemChange second_change = first_change;
  ItemChange third_change = first_change;
  // NOLINTEND(performance-unnecessary-copy-initialization)

  auto r1 =
      lock.try_atomic_change_lock(nullptr, &first_change, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), kTestCostModel.get_auth_data_cost(2));

  auto r2 = lock.try_atomic_change_lock(nullptr, &second_change,
                                        make_dummy_context());
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value(), kTestCostModel.get_auth_data_cost(2));

  auto r3 =
      lock.try_atomic_change_lock(nullptr, &third_change, make_dummy_context());
  ASSERT_TRUE(r3.has_value());
  EXPECT_EQ(r3.value(), kTestCostModel.get_auth_data_cost(2));

  EXPECT_EQ(lock.commit_change(second_change, make_dummy_context()),
            kTestCostModel.get_auth_data_cost(2));
  EXPECT_EQ(lock.commit_change(third_change, make_dummy_context()), 0);
  EXPECT_EQ(lock.commit_change(first_change, make_dummy_context()), 0);
}

TEST(ItemLockTest, DISABLED_MoveKeys)
{
  // This test starts with 1 initial key.  Each transaction deletes that key and
  // creates another key elsewhere.
  auto pk = make_test_pk_config(1);
  ItemLock lock(make_auth_snapshot({{0, pk}}));
  AuthDataItem first;
  AuthDataItem second;
  AuthDataItem third;

  first.set_new_pk(0, nullptr);
  second.set_new_pk(0, nullptr);
  third.set_new_pk(0, nullptr);

  first.set_new_pk(1, make_test_pk_config(2));
  second.set_new_pk(2, make_test_pk_config(2));
  third.set_new_pk(3, make_test_pk_config(2));

  ItemChange first_change(std::move(first));
  ItemChange second_change(std::move(second));
  ItemChange third_change(std::move(third));

  auto r1 =
      lock.try_atomic_change_lock(nullptr, &first_change, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), kTestCostModel.get_auth_data_cost(2));

  auto r2 = lock.try_atomic_change_lock(nullptr, &second_change,
                                        make_dummy_context());
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value(), kTestCostModel.get_auth_data_cost(2));

  auto r3 =
      lock.try_atomic_change_lock(nullptr, &third_change, make_dummy_context());
  ASSERT_TRUE(r3.has_value());
  EXPECT_EQ(r3.value(), kTestCostModel.get_auth_data_cost(2));

  EXPECT_EQ(lock.commit_change(second_change, make_dummy_context()),
            kTestCostModel.get_auth_data_cost(1));
  EXPECT_EQ(lock.commit_change(third_change, make_dummy_context()),
            kTestCostModel.get_auth_data_cost(2) -
                kTestCostModel.get_auth_data_cost(1));
  EXPECT_EQ(lock.commit_change(first_change, make_dummy_context()),
            kTestCostModel.get_auth_data_cost(3) -
                kTestCostModel.get_auth_data_cost(2));
}

TEST(ItemLockTest, FinalizeExclusive)
{
  // Reproducing for clarity an error case from
  // TryInvokeTest.NNIntAddSimpleInterleavings
  ItemLock lock(0);
  auto first = make_nnint_change(100, 10);
  auto second = make_nnint_change(200, 20);
  EXPECT_TRUE(second.narrow(first).has_value());

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_dummy_context());
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value(), kTestCostModel.kBaseItemCost);

  auto r2 = lock.try_atomic_change_lock(&first, &second, make_dummy_context());
  ASSERT_TRUE(r2.has_value());

  EXPECT_EQ(lock.commit_change(second, make_dummy_context()),
            kTestCostModel.kBaseItemCost);

  auto const *inner = lock.get_inner<NNInt128Lock>();
  ASSERT_TRUE(inner != nullptr);
  EXPECT_EQ(inner->get_base_and_delta(),
            (std::pair<int128_t, int128_t>(200, 20)));
}

// Regression test for #3809. A missing snapshot balance is cached as the
// INT128_MIN sentinel; prepare_lock_contents must decode it to an absent
// balance so the BalanceLock reserves aggregate credit capacity against a
// logical base of 0 (add capacity INT128_MAX). Previously the sentinel leaked
// through as a present base, granting near-unlimited capacity so that two
// individually valid credits could wrap the aggregate delta and overflow at
// block close.
TEST(ItemLockTest, MissingBalanceSnapshotIsFresh)
{
  ItemLock lock({0, ItemLockCacheData::from_balance(std::nullopt)});

  // A fresh balance can absorb at most INT128_MAX in aggregate credits.
  ItemChange max_credit = Balance(std::numeric_limits<int128_t>::max());
  ASSERT_TRUE(
      lock.try_atomic_change_lock(nullptr, &max_credit, make_balance_context())
          .has_value());

  // A concurrent second credit would push the aggregate delta past INT128_MAX
  // and must be rejected.
  ItemChange extra_credit = Balance(kTestCostModel.get_balance_cost());
  EXPECT_FALSE(lock.try_atomic_change_lock(nullptr, &extra_credit,
                                           make_balance_context())
                   .has_value());
}

// ItemLock::commit_balance_credit credits a storage refund to a balance. A
// refund is not a reservation (#4095): it is the first change to commit on a
// lock that no transaction has committed on, whatever others hold there.
TEST(ItemLockTest, BalanceCreditIsTheFirstCommitOnALockNobodyHolds)
{
  constexpr int128_t kMax = std::numeric_limits<int128_t>::max();
  ItemLock lock({0, ItemLockCacheData::from_balance(1000)});
  auto ctx = make_balance_context();
  ASSERT_FALSE(lock.is_finalized());

  ASSERT_TRUE(lock.commit_balance_credit(50, ctx).has_value());

  ASSERT_TRUE(lock.is_finalized());
  auto const *balance = lock.get_inner<BalanceLock>();
  ASSERT_TRUE(balance != nullptr);
  EXPECT_EQ(balance->build_result(ctx), 1050);
  // It reserved nothing: everything up to INT128_MAX is left for transfers.
  EXPECT_EQ(balance->get_add_capacity(), kMax - 1000);

  // Later transactions take the lock as after any other first commit.
  ItemChange debit = Balance(-1000);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &debit, ctx).has_value());
  ASSERT_TRUE(lock.commit_change(debit, ctx).has_value());
  EXPECT_EQ(balance->build_result(ctx), 50);
}

// The reported case of #3014: another transaction's credit has taken all the
// room under INT128_MAX, and nothing has committed on the lock.
TEST(ItemLockTest, BalanceCreditIgnoresWhatOtherTransactionsReserved)
{
  constexpr int128_t kMax = std::numeric_limits<int128_t>::max();
  ItemLock lock({0, ItemLockCacheData::from_balance(kMax - 100)});
  auto ctx = make_balance_context();

  ItemChange reserved = Balance(100);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &reserved, ctx).has_value());
  ItemChange as_reservation = Balance(60);
  ASSERT_FALSE(
      lock.try_atomic_change_lock(nullptr, &as_reservation, ctx).has_value());
  ASSERT_FALSE(lock.is_finalized());

  ASSERT_TRUE(lock.commit_balance_credit(60, ctx).has_value());
  ASSERT_TRUE(lock.is_finalized());

  // The other transaction gives its reservation back, as a rollback does.
  ASSERT_TRUE(lock.try_atomic_change_lock(&reserved, nullptr, ctx).has_value());
  auto const *balance = lock.get_inner<BalanceLock>();
  ASSERT_TRUE(balance != nullptr);
  EXPECT_EQ(balance->build_result(ctx), kMax - 40);
  EXPECT_EQ(balance->get_add_capacity(), 100);
}

// Supply, which includes what is locked in storage, stays within INT128_MAX,
// so only a block that reads a balance its sibling has already refunded gets
// here (#4899).
TEST(ItemLockTest, BalanceCreditPastTheMaximumIsRefused)
{
  constexpr int128_t kMax = std::numeric_limits<int128_t>::max();
  ItemLock lock({0, ItemLockCacheData::from_balance(kMax - 9)});
  std::optional<DbConflictCode> reason;
  auto ctx = make_balance_context();
  ctx.conflict_reason = &reason;

  auto refused = lock.commit_balance_credit(10, ctx);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), HogDbCode::kConflict);
  EXPECT_EQ(reason, DbConflictCode::Overflow);
  ASSERT_FALSE(lock.is_finalized());

  ASSERT_TRUE(lock.commit_balance_credit(9, ctx).has_value());
  auto const *balance = lock.get_inner<BalanceLock>();
  ASSERT_TRUE(balance != nullptr);
  EXPECT_EQ(balance->build_result(ctx), kMax);
}

// The same on a lock that another transaction holds: the refused credit leaves
// that transaction's reservation as it was.
TEST(ItemLockTest, BalanceCreditPastTheMaximumLeavesWhatOthersReserved)
{
  constexpr int128_t kMax = std::numeric_limits<int128_t>::max();
  ItemLock lock({0, ItemLockCacheData::from_balance(kMax - 9)});
  std::optional<DbConflictCode> reason;
  auto ctx = make_balance_context();
  ctx.conflict_reason = &reason;

  ItemChange reserved = Balance(-5);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &reserved, ctx).has_value());

  auto refused = lock.commit_balance_credit(10, ctx);
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code(), HogDbCode::kConflict);
  EXPECT_EQ(reason, DbConflictCode::Overflow);
  ASSERT_FALSE(lock.is_finalized());

  ASSERT_TRUE(lock.commit_change(reserved, ctx).has_value());
  auto const *balance = lock.get_inner<BalanceLock>();
  ASSERT_TRUE(balance != nullptr);
  EXPECT_EQ(balance->build_result(ctx), kMax - 14);
}

// A lock under a balance key that holds something other than a balance refuses
// the credit, before and after a change has committed on it (#3079).
TEST(ItemLockTest, BalanceCreditOnALockOfAnotherTypeIsRefused)
{
  ItemLock lock({0, ItemLockCacheData::from_balance(1000)});
  std::optional<DbConflictCode> reason;
  auto ctx = make_balance_context();
  ctx.conflict_reason = &reason;

  // Requested with the context of another key: with the balance key, a debug
  // build stops at the request.
  auto bytes = make_bytestring_change({1, 2, 3});
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &bytes, make_dummy_context())
                  .has_value());

  auto held = lock.commit_balance_credit(50, ctx);
  ASSERT_FALSE(held.has_value());
  EXPECT_EQ(held.error().code(), HogDbCode::kConflict);
  EXPECT_EQ(reason, DbConflictCode::TypeMismatch);
  ASSERT_FALSE(lock.is_finalized());

  ASSERT_TRUE(lock.commit_change(bytes, make_dummy_context()).has_value());
  ASSERT_TRUE(lock.is_finalized());
  reason.reset();
  auto committed = lock.commit_balance_credit(50, ctx);
  ASSERT_FALSE(committed.has_value());
  EXPECT_EQ(committed.error().code(), HogDbCode::kConflict);
  EXPECT_EQ(reason, DbConflictCode::TypeMismatch);
}

namespace {
// get_concurrent_entry hands back a view; own the bytes to compare.
QueueEntry
as_entry(x23::BufView view)
{
  return QueueEntry(view.begin(), view.end());
}
} // namespace

// NOLINTBEGIN(bugprone-unchecked-optional-access)
// Whether [p] was allocated from the arena between the two probe allocations,
// which bracket everything allocated on this thread in between.
bool
allocated_between(const void *p, const std::byte *before,
                  const std::byte *after)
{
  return static_cast<const std::byte *>(p) > before &&
         static_cast<const std::byte *>(p) < after;
}

// A pending RCQ lock lives on the heap; its first commit moves it, and the
// entries it commits, into the arena.
TEST(ItemLockTest, RCQCommitKeepsTheLockAndItsEntriesInTheArena)
{
  ValueArena arena;
  auto lock_ctx = make_rcq_context();
  ItemLock lock(0);
  auto change = make_rcq_insert_change(0x42);
  ASSERT_TRUE(
      lock.try_atomic_change_lock(nullptr, &change, lock_ctx).has_value());
  EXPECT_FALSE(lock.owns_nothing());

  auto *before = static_cast<std::byte *>(arena.alloc_bytes(1, 1));
  auto ctx = lock_ctx;
  ctx.arena = &arena;
  ASSERT_TRUE(lock.commit_change(change, ctx).has_value());
  auto *after = static_cast<std::byte *>(arena.alloc_bytes(1, 1));

  EXPECT_TRUE(lock.owns_nothing());
  auto const *inner = lock.get_inner<PointerLock<RetrocausalQueueLock>>();
  ASSERT_NE(inner, nullptr);
  EXPECT_TRUE(allocated_between(inner->get(), before, after));
  auto entry = lock.get_concurrent_entry(0);
  ASSERT_TRUE(entry.has_value());
  EXPECT_TRUE(allocated_between(entry->data(), before, after));
  EXPECT_EQ(std::vector<uint8_t>(entry->begin(), entry->end()),
            std::vector<uint8_t>{0x42});
}

// An exclusive commit builds the RCQ lock straight in the arena.
TEST(ItemLockTest, ExclusiveRCQCommitBuildsTheLockInTheArena)
{
  ValueArena arena;
  auto lock_ctx = make_rcq_context();
  ItemLock lock(0);
  auto deletion = make_deletion_change();
  auto inserted = make_rcq_insert_change(0x42);
  ASSERT_TRUE(inserted.narrow(deletion).has_value());
  ASSERT_TRUE(inserted.is_exclusive());
  ASSERT_TRUE(
      lock.try_atomic_change_lock(nullptr, &deletion, lock_ctx).has_value());
  ASSERT_TRUE(
      lock.try_atomic_change_lock(&deletion, &inserted, lock_ctx).has_value());

  auto *before = static_cast<std::byte *>(arena.alloc_bytes(1, 1));
  auto ctx = lock_ctx;
  ctx.arena = &arena;
  ASSERT_TRUE(lock.commit_change(inserted, ctx).has_value());
  auto *after = static_cast<std::byte *>(arena.alloc_bytes(1, 1));

  EXPECT_TRUE(lock.owns_nothing());
  auto const *inner = lock.get_inner<PointerLock<RetrocausalQueueLock>>();
  ASSERT_NE(inner, nullptr);
  EXPECT_TRUE(allocated_between(inner->get(), before, after));
}

// A pending replay-cache lock lives on the heap; its first commit moves it into
// the arena.
TEST(ItemLockTest, ReplayCacheCommitKeepsTheLockInTheArena)
{
  ValueArena arena;
  auto lock_ctx = make_replay_cache_context();
  ItemLock lock(0);
  ItemChange change(ReplayCacheIt(Uniquifier(1, 101)));
  ASSERT_TRUE(
      lock.try_atomic_change_lock(nullptr, &change, lock_ctx).has_value());
  EXPECT_FALSE(lock.owns_nothing());

  auto *before = static_cast<std::byte *>(arena.alloc_bytes(1, 1));
  auto ctx = lock_ctx;
  ctx.arena = &arena;
  ASSERT_TRUE(lock.commit_change(change, ctx).has_value());
  auto *after = static_cast<std::byte *>(arena.alloc_bytes(1, 1));

  EXPECT_TRUE(lock.owns_nothing());
  auto const *inner = lock.get_inner<PointerLock<ReplayCacheLock>>();
  ASSERT_NE(inner, nullptr);
  EXPECT_TRUE(allocated_between(inner->get(), before, after));
}

TEST(ItemLockTest, ConcurrentRCQReadReturnsNulloptUntilCommit)
{
  ItemLock lock(0);
  auto first = make_rcq_insert_change(0x01);
  auto second = make_rcq_insert_change(0x02);

  auto r1 = lock.try_atomic_change_lock(nullptr, &first, make_rcq_context());
  ASSERT_TRUE(r1.has_value());
  auto r2 = lock.try_atomic_change_lock(nullptr, &second, make_rcq_context());
  ASSERT_TRUE(r2.has_value());

  EXPECT_EQ(lock.get_concurrent_entry(0), std::nullopt);
  EXPECT_EQ(lock.get_concurrent_entry(1), std::nullopt);

  EXPECT_EQ(lock.commit_change(first, committing(make_rcq_context())),
            kTestCostModel.get_retrocausal_queue_cost(1));

  auto entry0 = lock.get_concurrent_entry(0);
  ASSERT_TRUE(entry0.has_value());
  EXPECT_EQ(as_entry(*entry0), QueueEntry{0x01});
  EXPECT_EQ(lock.get_concurrent_entry(1), std::nullopt);

  EXPECT_EQ(lock.commit_change(second, committing(make_rcq_context())), 1);

  auto entry0_after = lock.get_concurrent_entry(0);
  ASSERT_TRUE(entry0_after.has_value());
  EXPECT_EQ(as_entry(*entry0_after), QueueEntry{0x01});

  auto entry1 = lock.get_concurrent_entry(1);
  ASSERT_TRUE(entry1.has_value());
  EXPECT_EQ(as_entry(*entry1), QueueEntry{0x02});
}

// A permanently exclusive commit refuses every later lock request on the item
// for the rest of the block, including the observation-only delta a validator
// pushes to replay a concurrent read. Its inserts must therefore be invisible
// to that read: the proposer would otherwise commit a transaction that observed
// an entry, and every validator would reject the same transaction because it
// cannot lock the queue to record the observation.
TEST(ItemLockTest, ConcurrentRCQReadHidesPermanentExclusiveInsert)
{
  auto ctx = make_rcq_context();
  ItemLock lock(0);
  auto insert = make_rcq_insert_change(0x01);
  insert.set_permanent_exclusive();

  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &insert, ctx).has_value());
  ASSERT_TRUE(lock.commit_change(insert, committing(ctx)).has_value());

  EXPECT_EQ(lock.get_concurrent_entry(0), std::nullopt)
      << "no later transaction in the block can observe this entry";

  auto observation = make_rcq_observation_change(0x01);
  EXPECT_FALSE(
      lock.try_atomic_change_lock(nullptr, &observation, ctx).has_value());
}

// Control: an exclusive commit that did not keep the block-long freeze (the
// flagged reservation was narrowed by an unflagged one) finalizes an ordinary
// lock, so its inserts stay readable and an observation of them is admitted.
TEST(ItemLockTest, ConcurrentRCQReadShowsOrdinaryExclusiveInsert)
{
  auto ctx = make_rcq_context();
  ItemLock lock(0);
  auto flagged = make_rcq_insert_change(0x01);
  flagged.set_permanent_exclusive();
  auto narrowed = make_rcq_insert_change(0x01);
  ASSERT_TRUE(narrowed.narrow(flagged).has_value());
  ASSERT_TRUE(narrowed.is_exclusive());
  ASSERT_FALSE(narrowed.is_permanent_exclusive());

  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &flagged, ctx).has_value());
  ASSERT_TRUE(
      lock.try_atomic_change_lock(&flagged, &narrowed, ctx).has_value());
  ASSERT_TRUE(lock.commit_change(narrowed, committing(ctx)).has_value());

  auto entry0 = lock.get_concurrent_entry(0);
  ASSERT_TRUE(entry0.has_value());
  EXPECT_EQ(as_entry(*entry0), QueueEntry{0x01});

  auto observation = make_rcq_observation_change(0x01);
  EXPECT_TRUE(
      lock.try_atomic_change_lock(nullptr, &observation, ctx).has_value());
}

TEST(ItemLockTest, ConcurrentRCQReadDoesNotTouchUncommittedVariant)
{
  for (int iter = 0; iter < 1000; ++iter) {
    ItemLock lock(0);
    std::atomic<bool> stop = false;
    std::atomic<bool> writer_failed = false;

    std::thread reader([&]() {
      while (!stop.load(std::memory_order_relaxed)) {
        auto entry = lock.get_concurrent_entry(0);
        (void)entry;
      }
    });

    std::thread writer([&]() {
      auto ctx = make_rcq_context();
      auto finish = [&]() { stop.store(true, std::memory_order_relaxed); };
      auto guard = x23::Defer(finish);

      for (int j = 0; j < 200; ++j) {
        auto change = make_rcq_insert_change(0x42);
        auto res = lock.try_atomic_change_lock(nullptr, &change, ctx);
        if (!res.has_value()) {
          continue;
        }
        auto release = lock.try_atomic_change_lock(&change, nullptr, ctx);
        if (!release.has_value()) {
          writer_failed.store(true, std::memory_order_relaxed);
          ADD_FAILURE() << "RCQ release path unexpectedly failed";
          return;
        }
      }
    });

    reader.join();
    writer.join();
    ASSERT_FALSE(writer_failed.load(std::memory_order_relaxed));
  }
}
// NOLINTEND(bugprone-unchecked-optional-access)

TEST(ItemLockTest, FinalizedFastPathRelaxedLoadDataRace)
{
  for (int i = 0; i < 10000; ++i) {
    ItemLock lock(0);
    auto change_a = make_nnint_change(100, 10);
    auto change_b = make_nnint_change(100, 20);

    std::atomic<bool> finalized_ready = false;
    std::atomic<bool> committed = false;

    std::thread thread_a([&]() {
      auto ctx = make_dummy_context();
      auto res = lock.try_atomic_change_lock(nullptr, &change_a, ctx);
      if (res.has_value()) {
        committed.store(true, std::memory_order_relaxed);
        ASSERT_TRUE(lock.commit_change(change_a, committing(ctx)).has_value());
      }
      finalized_ready.store(true, std::memory_order_relaxed);
    });

    std::thread thread_b([&]() {
      while (!finalized_ready.load(std::memory_order_relaxed)) {
      }
      auto ctx = make_dummy_context();
      auto ignored = lock.try_atomic_change_lock(nullptr, &change_b, ctx);
      (void)ignored;
    });

    thread_a.join();
    thread_b.join();
    ASSERT_TRUE(committed.load(std::memory_order_relaxed));
  }
}

TEST(ItemLockTest, EmptyRCQEntryCommitDoesNotCrash)
{
  RetrocausalQueueDelta delta;
  QueueEntry empty_entry;
  ASSERT_EQ(empty_entry.size(), 0U);
  ASSERT_EQ(empty_entry.data(), nullptr);
  delta.insert.added_entries.push_back(empty_entry);

  ItemChange change(RetrocausalQueueIt(std::move(delta)));

  ItemLock lock(0);
  auto ctx = make_rcq_context();
  auto lock_status = lock.try_atomic_change_lock(nullptr, &change, ctx);
  ASSERT_TRUE(lock_status.has_value());

  auto cost = lock.commit_change(change, committing(ctx));
  EXPECT_EQ(cost, kTestCostModel.get_retrocausal_queue_cost(1));
}

TEST(ItemLockTest, RCQNarrowAcceptsShrinkingInserts)
{
  // Sub1 inserts [A, B], sub2 inserts [B] (self-consumed A).
  // narrow() must accept the shrink.
  RetrocausalQueueDelta delta1;
  delta1.insert.added_entries.push_back(QueueEntry{0x0A});
  delta1.insert.added_entries.push_back(QueueEntry{0x0B});
  auto first = ItemChange(RetrocausalQueueIt(std::move(delta1)));

  RetrocausalQueueDelta delta2;
  delta2.insert.added_entries.push_back(QueueEntry{0x0B});
  auto second = ItemChange(RetrocausalQueueIt(std::move(delta2)));

  auto result = second.narrow(first);
  EXPECT_TRUE(result.has_value());
}

TEST(ItemLockTest, RCQNarrowAcceptsShrinkToEmpty)
{
  // Sub1 inserts [A], sub2 inserts nothing (fully self-consumed).
  RetrocausalQueueDelta delta1;
  delta1.insert.added_entries.push_back(QueueEntry{0x0A});
  auto first = ItemChange(RetrocausalQueueIt(std::move(delta1)));

  RetrocausalQueueDelta delta2;
  auto second = ItemChange(RetrocausalQueueIt(std::move(delta2)));

  auto result = second.narrow(first);
  EXPECT_TRUE(result.has_value());
}

TEST(ItemLockTest, RCQNarrowAcceptsReplaceAfterPastConsume)
{
  // Sub1 consumed past entries; sub2 deleted and recreated the queue. The
  // replacement subsumes the past consume and may carry no consume itself.
  RetrocausalQueueDelta delta1;
  delta1.consume.status(RetrocausalQueueConsume::kRcqConsume);
  delta1.consume.delta()->past_block_consume.max_fully_consumed_block_number =
      3;
  delta1.consume.delta()->past_block_consume.partial_consumed_number = 1;
  auto first = ItemChange(RetrocausalQueueIt(std::move(delta1)));

  RetrocausalQueueDelta delta2;
  delta2.consume.status(RetrocausalQueueConsume::kRcqReplace);
  delta2.insert.added_entries.push_back(QueueEntry{0x0A});
  auto second = ItemChange(RetrocausalQueueIt(std::move(delta2)));

  auto result = second.narrow(first);
  EXPECT_TRUE(result.has_value());
}

TEST(ItemLockTest, RCQNarrowAcceptsReplaceDroppingSelfConsume)
{
  // A replacement that self-consumed is replaced again: the second has no
  // consume of its own.
  RetrocausalQueueDelta delta1;
  delta1.consume.status(RetrocausalQueueConsume::kRcqReplaceConsume);
  auto first = ItemChange(RetrocausalQueueIt(std::move(delta1)));

  RetrocausalQueueDelta delta2;
  delta2.consume.status(RetrocausalQueueConsume::kRcqReplace);
  auto second = ItemChange(RetrocausalQueueIt(std::move(delta2)));

  auto result = second.narrow(first);
  EXPECT_TRUE(result.has_value());
}

TEST(ItemLockTest, RCQNarrowRejectsUndoingReplace)
{
  RetrocausalQueueDelta delta1;
  delta1.consume.status(RetrocausalQueueConsume::kRcqReplace);
  auto first = ItemChange(RetrocausalQueueIt(std::move(delta1)));

  RetrocausalQueueDelta delta2;
  auto second = ItemChange(RetrocausalQueueIt(std::move(delta2)));

  auto result = second.narrow(first);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), HogDbCode::kInvalidExecutorBehavior);
}

TEST(ItemLockTest, RCQNarrowRejectsReplaceDroppingConcurrentConsumes)
{
  // Concurrent entries consumed before the replacement carry into it.
  RetrocausalQueueDelta delta1;
  delta1.consume.status(RetrocausalQueueConsume::kRcqConsume);
  delta1.consume.delta()->current_block_consumed.push_back(QueueEntry{0x0A});
  auto first = ItemChange(RetrocausalQueueIt(std::move(delta1)));

  RetrocausalQueueDelta delta2;
  delta2.consume.status(RetrocausalQueueConsume::kRcqReplace);
  auto second = ItemChange(RetrocausalQueueIt(std::move(delta2)));

  auto result = second.narrow(first);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), HogDbCode::kInvalidExecutorBehavior);
}

TEST(ItemLockTest, RCQNarrowMaxInsertCountTracksAcrossMultipleNarrows)
{
  // Sub1: 3 inserts, Sub2: 1 insert (shrink), Sub3: 4 inserts (grow past peak).
  RetrocausalQueueDelta d1;
  d1.insert.added_entries.push_back(QueueEntry{0x01});
  d1.insert.added_entries.push_back(QueueEntry{0x02});
  d1.insert.added_entries.push_back(QueueEntry{0x03});
  auto c1 = ItemChange(RetrocausalQueueIt(std::move(d1)));

  RetrocausalQueueDelta d2;
  d2.insert.added_entries.push_back(QueueEntry{0x03});
  auto c2 = ItemChange(RetrocausalQueueIt(std::move(d2)));

  auto r1 = c2.narrow(c1);
  ASSERT_TRUE(r1.has_value());

  RetrocausalQueueDelta d3;
  d3.insert.added_entries.push_back(QueueEntry{0x03});
  d3.insert.added_entries.push_back(QueueEntry{0x04});
  d3.insert.added_entries.push_back(QueueEntry{0x05});
  d3.insert.added_entries.push_back(QueueEntry{0x06});
  auto c3 = ItemChange(RetrocausalQueueIt(std::move(d3)));

  auto r2 = c3.narrow(c2);
  ASSERT_TRUE(r2.has_value());
}

// A TryInvoke frame inserts an entry, consumes it again, and is pushed; the
// transaction then deletes the queue and inserts into it again, so the root's
// push describes a new queue with no consume. The earlier consume removed no
// current-block entry, so narrow() must accept the later push as the executor
// sends it rather than report executor misbehaviour.
TEST(ItemLockTest, RCQNarrowAcceptsDroppingAConsumeOfNoCurrentBlockEntries)
{
  RetrocausalQueueDelta d1;
  d1.consume.status(RetrocausalQueueConsume::kRcqConsume).delta() =
      RetrocausalQueueConsumeDelta{
          .past_block_consume = {.max_fully_consumed_block_number = 0,
                                 .partial_consumed_number = 0},
          .current_block_consumed = {},
      };
  auto first = ItemChange(RetrocausalQueueIt(std::move(d1)));

  RetrocausalQueueDelta d2;
  d2.insert.added_entries.push_back(QueueEntry{0x0B});
  auto second = ItemChange(RetrocausalQueueIt(std::move(d2)));

  auto result = second.narrow(first);
  ASSERT_TRUE(result.has_value());
  EXPECT_FALSE(second.is_exclusive());
}

// The executor carries concurrent entries it consumed across a delete and
// recreate (ItemView::retrocausally_consumed_count_), so a later push that
// drops them is still executor misbehaviour.
TEST(ItemLockTest, RCQNarrowRejectsDroppingCurrentBlockConsumes)
{
  RetrocausalQueueDelta d1;
  d1.consume.status(RetrocausalQueueConsume::kRcqConsume).delta() =
      RetrocausalQueueConsumeDelta{
          .past_block_consume = {.max_fully_consumed_block_number = 0,
                                 .partial_consumed_number = 0},
          .current_block_consumed = {},
      };
  d1.consume.delta()->current_block_consumed.push_back(QueueEntry{0x0A});
  auto first = ItemChange(RetrocausalQueueIt(std::move(d1)));

  RetrocausalQueueDelta d2;
  d2.insert.added_entries.push_back(QueueEntry{0x0B});
  auto second = ItemChange(RetrocausalQueueIt(std::move(d2)));

  auto result = second.narrow(first);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), HogDbError{HogDbCode::kInvalidExecutorBehavior});
}

// A push that drops the consume keeps the consumer slot, so rolling back to
// the push that consumed cannot lose it to another transaction. Committing
// without a consume then frees the slot.
TEST(ItemLockTest, RCQDroppedConsumeKeepsConsumerSlotUntilCommit)
{
  auto make_consume = [] {
    RetrocausalQueueDelta delta;
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume).delta() =
        RetrocausalQueueConsumeDelta{};
    return ItemChange(RetrocausalQueueIt(std::move(delta)));
  };
  auto make_dropped = [](ItemChange const &earlier) {
    ItemChange later = make_rcq_insert_change(0x02);
    auto narrowed = later.narrow(earlier);
    EXPECT_TRUE(narrowed.has_value());
    return later;
  };

  ItemLock lock(0);
  auto ctx = make_rcq_context();

  // The TryInvoke child's push: a consume that removed only its own insert.
  ItemChange child = make_consume();
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &child, ctx).has_value());

  // The root's push after deleting and recreating the queue.
  ItemChange root = make_dropped(child);
  ASSERT_TRUE(lock.try_atomic_change_lock(&child, &root, ctx).has_value());

  ItemChange other = make_consume();
  EXPECT_FALSE(lock.try_atomic_change_lock(nullptr, &other, ctx).has_value())
      << "the slot was released while a savepoint still consumes";

  // Rolling the root's push back restores the child's consume.
  ASSERT_TRUE(lock.try_atomic_change_lock(&root, &child, ctx).has_value());
  EXPECT_FALSE(lock.try_atomic_change_lock(nullptr, &other, ctx).has_value());

  ItemChange root_again = make_dropped(child);
  ASSERT_TRUE(
      lock.try_atomic_change_lock(&child, &root_again, ctx).has_value());
  ASSERT_TRUE(lock.commit_change(root_again, committing(ctx)).has_value());

  EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &other, ctx).has_value())
      << "a transaction that committed without consuming kept the slot";
}

TEST(ItemLockTest, ConcurrentNonexclusiveCommitSingleFinalizer)
{
  constexpr size_t kThreads = 64;
  constexpr size_t kAttempts = 500;
  constexpr int128_t kSnapshotCost = 50'000;

  auto ctx = make_dummy_context();

  for (size_t attempt = 0; attempt < kAttempts; ++attempt) {
    ItemLock lock(kSnapshotCost);

    auto deletion = make_deletion_change();
    for (size_t i = 0; i < kThreads; ++i) {
      auto res = lock.try_atomic_change_lock(nullptr, &deletion, ctx);
      ASSERT_TRUE(res.has_value());
      ASSERT_EQ(*res, 0);
    }

    std::barrier sync(static_cast<std::ptrdiff_t>(kThreads));
    std::vector<int128_t> costs(kThreads);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);

    for (size_t i = 0; i < kThreads; ++i) {
      threads.emplace_back([&, i]() {
        sync.arrive_and_wait();
        auto r = lock.commit_change(deletion, ctx);
        ASSERT_TRUE(r.has_value());
        costs[i] = *r;
      });
    }

    for (auto &t : threads) {
      t.join();
    }

    int finalizer_count = 0;
    for (size_t i = 0; i < kThreads; ++i) {
      if (costs[i] == -kSnapshotCost) {
        ++finalizer_count;
      }
      else {
        EXPECT_EQ(costs[i], 0) << "attempt=" << attempt << " thread=" << i;
      }
    }
    EXPECT_EQ(finalizer_count, 1) << "attempt=" << attempt;
  }
}

// The first commit copies the bytes into the arena, once.
TEST(ItemLockTest, BytestringCommitCopiesTheBytesIntoTheArenaOnce)
{
  ValueArena arena;
  auto lock_ctx = make_lock_context();
  auto ctx = make_commit_context(arena);
  ItemLock lock(0);
  auto change = make_bytestring_change(std::vector<uint8_t>(1000, 7));
  ASSERT_TRUE(
      lock.try_atomic_change_lock(nullptr, &change, lock_ctx).has_value());
  ASSERT_TRUE(
      lock.try_atomic_change_lock(nullptr, &change, lock_ctx).has_value());

  EXPECT_FALSE(lock.owns_nothing());

  auto *probe = static_cast<std::byte *>(arena.alloc_bytes(1, 1));
  ASSERT_TRUE(lock.commit_change(change, ctx).has_value());
  ASSERT_TRUE(lock.commit_change(change, ctx).has_value());
  EXPECT_EQ(arena.alloc_bytes(1, 1), probe + 1 + 1000);
  EXPECT_TRUE(lock.owns_nothing());

  // The committed bytes are what later changes are checked against.
  auto same = make_bytestring_change(std::vector<uint8_t>(1000, 7));
  EXPECT_TRUE(
      lock.try_atomic_change_lock(nullptr, &same, lock_ctx).has_value());
  auto other = make_bytestring_change(std::vector<uint8_t>(1000, 8));
  EXPECT_FALSE(
      lock.try_atomic_change_lock(nullptr, &other, lock_ctx).has_value());
}

// A lock every holder rolls back owns nothing, as the block drops it without
// destroying it.
TEST(ItemLockTest, RolledBackBytestringLockOwnsNothing)
{
  auto lock_ctx = make_lock_context();
  ItemLock lock(0);
  auto change = make_bytestring_change(std::vector<uint8_t>(1000, 7));
  ASSERT_TRUE(
      lock.try_atomic_change_lock(nullptr, &change, lock_ctx).has_value());
  EXPECT_FALSE(lock.owns_nothing());

  ASSERT_TRUE(
      lock.try_atomic_change_lock(&change, nullptr, lock_ctx).has_value());
  EXPECT_TRUE(lock.owns_nothing());
}

// An exclusive commit builds the lock with its bytes already in the arena.
TEST(ItemLockTest, ExclusiveBytestringCommitCopiesTheBytesIntoTheArenaOnce)
{
  constexpr size_t kLen = 1000;
  const std::vector<uint8_t> value(kLen, 8);
  ValueArena arena;
  auto lock_ctx = make_lock_context();
  ItemLock lock(0);
  auto first = make_bytestring_change(std::vector<uint8_t>(kLen, 7));
  auto second = make_bytestring_change(value);
  ASSERT_TRUE(second.narrow(first).has_value());
  ASSERT_TRUE(second.is_exclusive());
  ASSERT_TRUE(
      lock.try_atomic_change_lock(nullptr, &first, lock_ctx).has_value());
  ASSERT_TRUE(
      lock.try_atomic_change_lock(&first, &second, lock_ctx).has_value());

  auto *probe = static_cast<std::byte *>(arena.alloc_bytes(1, 1));
  ASSERT_TRUE(
      lock.commit_change(second, make_commit_context(arena)).has_value());
  EXPECT_EQ(arena.alloc_bytes(1, 1), probe + 1 + kLen);

  auto same = make_bytestring_change(value);
  EXPECT_TRUE(
      lock.try_atomic_change_lock(nullptr, &same, lock_ctx).has_value());
  EXPECT_FALSE(
      lock.try_atomic_change_lock(nullptr, &first, lock_ctx).has_value());
}

// The first commit publishes the contract's RAMDB items into the arena, once.
TEST(ItemLockTest, NewContractCommitPublishesIntoTheArenaOnce)
{
  constexpr size_t kLen = 1000;
  ValueArena arena;
  auto change = make_new_contract_change(kLen);
  auto key = make_contract_code_item_key(
      sha256(change.get_inner<NewContractData>()->new_contract()));
  LockContext lock_ctx(nullptr, 0, key, &kTestCostModel, nullptr);
  LockContext ctx(nullptr, 0, key, &kTestCostModel, nullptr, &arena);
  ItemLock lock(0);
  ASSERT_TRUE(
      lock.try_atomic_change_lock(nullptr, &change, lock_ctx).has_value());
  ASSERT_TRUE(
      lock.try_atomic_change_lock(nullptr, &change, lock_ctx).has_value());

  auto *before = static_cast<std::byte *>(arena.alloc_bytes(1, 1));
  ASSERT_TRUE(lock.commit_change(change, ctx).has_value());
  auto *after = static_cast<std::byte *>(arena.alloc_bytes(1, 1));
  // The items hold at least the contract's bytes.
  EXPECT_GT(after - before, static_cast<std::ptrdiff_t>(kLen));
  ASSERT_TRUE(lock.commit_change(change, ctx).has_value());
  EXPECT_EQ(arena.alloc_bytes(1, 1), after + 1);
}

// Concurrent committers of the same bytestring: exactly one finalizes and
// moves the bytes into the arena, while the others read them.
TEST(ItemLockTest, ConcurrentBytestringCommitSingleFinalizer)
{
  constexpr size_t kThreads = 16;
  constexpr size_t kAttempts = 100;
  const std::vector<uint8_t> value(300, 9);

  for (size_t attempt = 0; attempt < kAttempts; ++attempt) {
    ValueArena arena;
    auto lock_ctx = make_lock_context();
    auto ctx = make_commit_context(arena);
    ItemLock lock(0);

    auto change = make_bytestring_change(value);
    for (size_t i = 0; i < kThreads; ++i) {
      ASSERT_TRUE(
          lock.try_atomic_change_lock(nullptr, &change, lock_ctx).has_value());
    }

    std::barrier sync(static_cast<std::ptrdiff_t>(kThreads));
    std::vector<int128_t> costs(kThreads);
    // Not std::vector<bool>: threads write their own elements.
    std::vector<uint8_t> matched(kThreads);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (size_t i = 0; i < kThreads; ++i) {
      threads.emplace_back([&, i]() {
        sync.arrive_and_wait();
        auto r = lock.commit_change(change, ctx);
        ASSERT_TRUE(r.has_value());
        costs[i] = *r;
        // A new holder compares against the (possibly just published) bytes.
        auto same = make_bytestring_change(value);
        matched[i] =
            lock.try_atomic_change_lock(nullptr, &same, lock_ctx).has_value();
      });
    }
    for (auto &t : threads) {
      t.join();
    }

    int finalizers = 0;
    for (size_t i = 0; i < kThreads; ++i) {
      EXPECT_TRUE(matched[i]) << "attempt=" << attempt << " thread=" << i;
      if (costs[i] != 0) {
        EXPECT_EQ(costs[i], kTestCostModel.get_bytestring_cost(value.size()));
        ++finalizers;
      }
    }
    EXPECT_EQ(finalizers, 1) << "attempt=" << attempt;
  }
}

TEST(ItemLockTest, ExclusiveCommitBasic)
{
  auto ctx = make_dummy_context();

  auto first = make_nnint_change(100, 10);
  auto second = make_nnint_change(200, 20);
  EXPECT_TRUE(second.narrow(first).has_value());
  ASSERT_TRUE(second.is_exclusive());

  ItemLock lock(0);
  auto r1 = lock.try_atomic_change_lock(nullptr, &first, ctx);
  ASSERT_TRUE(r1.has_value());
  auto r2 = lock.try_atomic_change_lock(&first, &second, ctx);
  ASSERT_TRUE(r2.has_value());

  EXPECT_EQ(lock.commit_change(second, ctx), kTestCostModel.kBaseItemCost);
}

TEST(ItemLockTest, PermanentExclusiveCommitBasic)
{
  auto ctx = make_dummy_context();

  auto change = make_nnint_change(100, 10);
  change.set_permanent_exclusive();
  ASSERT_TRUE(change.is_permanent_exclusive());

  ItemLock lock(kTestCostModel.kBaseItemCost + 1000);
  auto r = lock.try_atomic_change_lock(nullptr, &change, ctx);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, -1000);

  EXPECT_EQ(lock.commit_change(change, ctx), -1000);
}

TEST(ItemLockTest, ExclusiveCommitWhileReservationsRace)
{
  constexpr size_t kReaders = 32;
  constexpr size_t kAttempts = 200;

  auto ctx = make_dummy_context();

  for (size_t attempt = 0; attempt < kAttempts; ++attempt) {
    ItemLock lock(0);

    auto first = make_nnint_change(100, 10);
    auto second = make_nnint_change(200, 20);
    EXPECT_TRUE(second.narrow(first).has_value());
    ASSERT_TRUE(second.is_exclusive());

    auto r1 = lock.try_atomic_change_lock(nullptr, &first, ctx);
    ASSERT_TRUE(r1.has_value());
    auto r2 = lock.try_atomic_change_lock(&first, &second, ctx);
    ASSERT_TRUE(r2.has_value());

    std::atomic<bool> stop = false;
    std::atomic<size_t> reservation_attempts = 0;
    std::vector<std::thread> readers;
    readers.reserve(kReaders);

    for (size_t i = 0; i < kReaders; ++i) {
      readers.emplace_back([&]() {
        auto probe = make_nnint_change(50, 5);
        while (!stop.load(std::memory_order_acquire)) {
          auto res = lock.try_atomic_change_lock(nullptr, &probe, ctx);
          reservation_attempts.fetch_add(1, std::memory_order_relaxed);
          if (res.has_value()) {
            [[maybe_unused]] auto release =
                lock.try_atomic_change_lock(&probe, nullptr, ctx);
          }
        }
      });
    }

    auto cost = lock.commit_change(second, ctx);
    stop.store(true, std::memory_order_release);

    for (auto &t : readers) {
      t.join();
    }

    EXPECT_EQ(cost, kTestCostModel.kBaseItemCost) << "attempt=" << attempt;
  }
}

TEST(ItemLockTest, PermanentExclusiveCommitWhileReservationsRace)
{
  constexpr size_t kReaders = 32;
  constexpr size_t kAttempts = 200;

  auto ctx = make_dummy_context();

  for (size_t attempt = 0; attempt < kAttempts; ++attempt) {
    ItemLock lock(kTestCostModel.kBaseItemCost + 1000);

    auto change = make_nnint_change(100, 10);
    change.set_permanent_exclusive();

    auto r = lock.try_atomic_change_lock(nullptr, &change, ctx);
    ASSERT_TRUE(r.has_value());

    std::atomic<bool> stop = false;
    std::vector<std::thread> readers;
    readers.reserve(kReaders);

    for (size_t i = 0; i < kReaders; ++i) {
      readers.emplace_back([&]() {
        auto probe = make_nnint_change(50, 5);
        while (!stop.load(std::memory_order_acquire)) {
          auto res = lock.try_atomic_change_lock(nullptr, &probe, ctx);
          if (res.has_value()) {
            [[maybe_unused]] auto release =
                lock.try_atomic_change_lock(&probe, nullptr, ctx);
          }
        }
      });
    }

    auto cost = lock.commit_change(change, ctx);
    stop.store(true, std::memory_order_release);

    for (auto &t : readers) {
      t.join();
    }

    EXPECT_EQ(cost, -1000) << "attempt=" << attempt;
  }
}

TEST(ItemLockTest, StaleUncommittedReadCannotBypassPermanentExclusive)
{
  constexpr size_t kPayloadBytes = 1024;
  constexpr size_t kAttempts = 500;

  auto const hardware_threads =
      std::max(4U, std::thread::hardware_concurrency());
  auto const racers = std::min(64U, hardware_threads * 4U);

  std::vector<uint8_t> payload(kPayloadBytes, 0x5a);
  auto ctx = make_dummy_context();

  for (size_t attempt = 0; attempt < kAttempts; ++attempt) {
    ItemLock lock(0);
    auto exclusive = make_bytestring_change(payload);
    exclusive.set_permanent_exclusive();

    auto initial_lock = lock.try_atomic_change_lock(nullptr, &exclusive, ctx);
    ASSERT_TRUE(initial_lock.has_value());

    std::atomic<bool> any_accepted{false};
    std::atomic<bool> stop{false};
    std::barrier<> start(static_cast<std::ptrdiff_t>(racers + 1));

    std::vector<std::thread> threads;
    threads.reserve(racers);
    for (unsigned i = 0; i < racers; ++i) {
      threads.emplace_back([&]() {
        auto nonexclusive = make_bytestring_change(payload);
        start.arrive_and_wait();

        while (!stop.load(std::memory_order_acquire)) {
          auto res = lock.try_atomic_change_lock(nullptr, &nonexclusive, ctx);
          if (res.has_value()) {
            any_accepted.store(true, std::memory_order_release);
            stop.store(true, std::memory_order_release);
            return;
          }

          if (lock.is_finalized()) {
            return;
          }
          std::this_thread::yield();
        }
      });
    }

    start.arrive_and_wait();
    auto commit_res = lock.commit_change(exclusive, ctx);
    ASSERT_TRUE(commit_res.has_value());

    stop.store(true, std::memory_order_release);
    for (auto &thread : threads) {
      thread.join();
    }

    EXPECT_FALSE(any_accepted.load())
        << "stale nonexclusive reservation accepted after permanent-exclusive "
           "finalization on attempt "
        << attempt;
  }
}

// Regression test for issue #3152: a failed RCQ exclusive upgrade used to
// call set_exclusive_lock() -- replacing lock_contents_ with an ExclusiveLock
// -- before the fallible exclusive validation, and never restored the prior
// DeletionLock when validation failed. That poisoned the pending lock: the
// transaction still retained its deletion change while the lock variant had
// become an ExclusiveLock, so a later deletion modification spuriously
// conflicted. The upgrade must now be failure-atomic: on a rejected change
// the lock is left equivalent to its prior deletion reservation.
TEST(ItemLockTest, FailedRCQExclusiveUpgradeIsFailureAtomic)
{
  auto dir_status = Directory::open_temporary();
  ASSERT_TRUE(dir_status.has_value());
  auto dir = std::move(*dir_status);

  auto db_status =
      Database::open(dir.get_path(), Database::estimate_heap_size(10_MiB), 0);
  ASSERT_TRUE(db_status.has_value());
  HogDbDAO dao(RAMDB(std::move(*db_status)));

  auto key = make_item_key(make_address(42), 3152);
  QueueEntry consumed_entry{0x11};
  QueueEntry inserted_entry{0x22};

  RetrocausalQueueMetadata metadata{};
  metadata.live_entries = 1;
  metadata.max_live_block_num = 1;
  RetrocausalQueueBlock block{};
  block.block_number = 1;
  block.entries.push_back(consumed_entry);
  ASSERT_TRUE(dao.write_retrocausal_queue_metadata(key, metadata).has_value());
  ASSERT_TRUE(dao.write_retrocausal_queue_block(key, block).has_value());
  ASSERT_TRUE(dao.commit().has_value());

  const int128_t snapshot_cost = kTestCostModel.get_retrocausal_queue_cost(1);
  LockContext ctx(&dao, 1, key, &kTestCostModel, nullptr);

  ItemLock lock({snapshot_cost, ItemLockCacheData::from_rcq()});
  auto deletion = make_deletion_change();
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &deletion, ctx).has_value());

  // Build a recreated-RCQ change whose current-block consume references a
  // reloaded snapshot entry that this delta does not add. The change is
  // permanently exclusive: only such a queue change gets the exclusive
  // validation (one that is exclusive by narrowing alone is validated and
  // priced as on a shared lock).
  RetrocausalQueueDelta delta;
  delta.insert.added_entries.push_back(inserted_entry);
  delta.consume.status(RetrocausalQueueConsume::kRcqConsume).delta() =
      RetrocausalQueueConsumeDelta{
          .past_block_consume = {.max_fully_consumed_block_number = 1,
                                 .partial_consumed_number = 0},
          .current_block_consumed = {consumed_entry}};

  ItemChange recreated_rcq(RetrocausalQueueIt(std::move(delta)));
  recreated_rcq.set_permanent_exclusive();
  ASSERT_TRUE(recreated_rcq.narrow(deletion).has_value());
  ASSERT_TRUE(recreated_rcq.is_permanent_exclusive());

  // The exclusive upgrade is rejected by RCQ exclusive validation (a
  // current-block consumed entry that this delta does not add).
  auto upgrade = lock.try_atomic_change_lock(&deletion, &recreated_rcq, ctx);
  ASSERT_FALSE(upgrade.has_value());
  EXPECT_EQ(upgrade.error(), HogDbError{HogDbCode::kInvalidExecutorBehavior});

  // The lock must not be poisoned: the prior deletion reservation is intact,
  // so re-applying a deletion modification succeeds (as it would on a fresh
  // lock) instead of seeing a spurious conflict.
  auto retained_deletion = make_deletion_change();
  auto retry = lock.try_atomic_change_lock(&deletion, &retained_deletion, ctx);
  EXPECT_TRUE(retry.has_value());
}

// Coverage for the crash class of hogd issue #1641 (filed against the legacy
// db_interface, wontfixed there because db_interface is replaced by hog_db).
// In db_interface, the exclusive-lock reservation path accepted NNInt deltas
// without semantic validation, and the commit-time downgrade asserted that
// replaying the deferred delta could not fail -- so a semantically invalid
// exclusive NNInt delta aborted the node at commit (assert(res) in Debug,
// std::bad_variant_access in Release).
//
// hog_db has the same structural shape: exclusive acquisition only prices the
// change (ExclusiveLock::try_atomic_change_lock performs no type-specific
// validation), and the type-specific check runs at commit time, when
// ItemLock::commit_change re-prepares the typed lock and runs a fallible
// admission. The invariant this test pins is that a failed admission surfaces
// as a structured error -- never an assert or an unchecked variant access.
// Covers all three NNInt variants from the issue: negative add against
// implicit base 0 (fresh key), negative add against a negative base, and
// explicit set-add overflow past INT128_MAX.
//
// In production these changes cannot reach an ItemLock, because
// InvokeTX::request_nnint128 validates the delta before constructing the
// change (regardless of the ExclusiveLock flag); this test hand-builds them
// to prove the commit path stays structured even if a caller bypasses that
// validation.
TEST(ItemLockTest, ExclusiveNNIntFailedCommitAdmissionReturnsError)
{
  struct Case {
    const char *name;
    int128_t base;
    int128_t delta;
  };
  const Case cases[] = {
      {.name = "fresh key: implicit base 0, add -1", .base = 0, .delta = -1},
      {.name = "negative base -1, add -1", .base = -1, .delta = -1},
      {.name = "set INT128_MAX, add 1 overflows",
       .base = std::numeric_limits<int128_t>::max(),
       .delta = 1},
  };

  for (const auto &c : cases) {
    SCOPED_TRACE(c.name);

    // Control: the ordinary (non-exclusive) reservation path rejects the
    // same delta outright, proving it is semantically invalid.
    {
      ItemLock lock(0);
      auto change = make_nnint_change(c.base, c.delta);
      std::optional<DbConflictCode> reason;
      auto ctx = make_dummy_context();
      ctx.conflict_reason = &reason;
      auto res = lock.try_atomic_change_lock(nullptr, &change, ctx);
      ASSERT_FALSE(res.has_value());
      EXPECT_EQ(res.error(), HogDbError{HogDbCode::kConflict});
      EXPECT_EQ(reason, DbConflictCode::BoundsExceeded);
    }

    // Exclusive acquisition accepts the same change without semantic
    // validation -- the same precondition that made the db_interface bug
    // reachable.
    ItemLock lock(0);
    auto change = make_nnint_change(c.base, c.delta);
    change.set_permanent_exclusive();
    auto acquired =
        lock.try_atomic_change_lock(nullptr, &change, make_dummy_context());
    ASSERT_TRUE(acquired.has_value());

    // Commit-time admission replays the delta and must fail with a
    // structured conflict, leaving the lock unfinalized. In db_interface the
    // equivalent path was assert(res) / std::bad_variant_access.
    std::optional<DbConflictCode> reason;
    auto ctx = make_dummy_context();
    ctx.conflict_reason = &reason;
    auto commit_res = lock.commit_change(change, ctx);
    ASSERT_FALSE(commit_res.has_value());
    EXPECT_EQ(commit_res.error(), HogDbError{HogDbCode::kConflict});
    EXPECT_EQ(reason, DbConflictCode::BoundsExceeded);
    EXPECT_FALSE(lock.is_finalized());
  }
}

// Companion to the issue #1641 coverage above: the pre-commit downgrade path.
// Within a transaction an NNInt reservation can go regular -> exclusive
// (narrow() promotes on a conflicting base, as a savepoint's writes can) and
// back to regular when rollback_to_savepoint restores the pre-savepoint
// change via modify_lock(exclusive_before, regular_after). This is the hog_db
// analog of db_interface's revert_exclusive_lock_to_set_typeclass, whose
// unvalidated replay was the #1641 crash site. Pins that the downgrade
// replaces the ExclusiveLock variant with a fresh typed lock, re-admits the
// restored change from scratch, and leaves a fully regular lock: a second
// holder can reserve alongside and the change commits non-exclusively.
TEST(ItemLockTest, ExclusiveNNIntDowngradeToRegularRevalidates)
{
  auto ctx = make_dummy_context();
  ItemLock lock(0);

  auto regular = make_nnint_change(100, 10);
  auto r1 = lock.try_atomic_change_lock(nullptr, &regular, ctx);
  ASSERT_TRUE(r1.has_value());

  // A conflicting base forces narrow() to promote to exclusive -- the same
  // implicit promotion a savepoint's later writes produce.
  auto exclusive = make_nnint_change(200, 20);
  EXPECT_TRUE(exclusive.narrow(regular).has_value());
  ASSERT_TRUE(exclusive.is_exclusive());
  auto r2 = lock.try_atomic_change_lock(&regular, &exclusive, ctx);
  ASSERT_TRUE(r2.has_value());

  // While exclusive, no other transaction can reserve.
  auto peer = make_nnint_change(100, 5);
  {
    std::optional<DbConflictCode> reason;
    auto peer_ctx = make_dummy_context();
    peer_ctx.conflict_reason = &reason;
    auto blocked = lock.try_atomic_change_lock(nullptr, &peer, peer_ctx);
    ASSERT_FALSE(blocked.has_value());
    EXPECT_EQ(reason, DbConflictCode::ExclusiveLockDenied);
  }

  // Downgrade: restore the original regular change, as rollback_to_savepoint
  // does. The re-admission runs from scratch and returns a fresh cost bound.
  auto r3 = lock.try_atomic_change_lock(&exclusive, &regular, ctx);
  ASSERT_TRUE(r3.has_value());
  EXPECT_EQ(r3.value(), kTestCostModel.kBaseItemCost);

  // The lock is a regular NNInt lock again: a second holder with the same
  // base can now reserve alongside, which the ExclusiveLock variant would
  // have rejected.
  auto r4 = lock.try_atomic_change_lock(nullptr, &peer, ctx);
  ASSERT_TRUE(r4.has_value());
  auto released = lock.try_atomic_change_lock(&peer, nullptr, ctx);
  ASSERT_TRUE(released.has_value());

  // The restored change commits through the ordinary non-exclusive path.
  auto commit_res = lock.commit_change(regular, ctx);
  ASSERT_TRUE(commit_res.has_value());
  EXPECT_EQ(*commit_res, kTestCostModel.kBaseItemCost);

  auto const *inner = lock.get_inner<NNInt128Lock>();
  ASSERT_TRUE(inner != nullptr);
  EXPECT_EQ(inner->get_base_and_delta(),
            (std::pair<int128_t, int128_t>(100, 10)));
}

// Issue #1189: a DeployContract change can now carry the exclusive-lock flag,
// which routes it through ExclusiveLock -- a path that previously reached
// panic("unimplemented") because it priced only the bytes/nnint/deletion/
// auth/rcq item types. Pins that the deploy change is admitted, priced
// identically to the regular NewDeploymentLock reservation, and locks
// everyone else out both before and after it finalizes.
TEST(ItemLockTest, ExclusiveDeployContractIsPricedAndBlocksPeers)
{
  constexpr uint32_t kContractSize = 40;
  const auto deployed = make_deployed_hash(0xD0, kContractSize);
  const int128_t kDeployCost = kTestCostModel.get_deployment_cost(deployed);
  // Guard the fixture rather than the code under test: a free deployment
  // would make the cost assertions below vacuous.
  ASSERT_GT(kDeployCost, 0);

  ItemLock lock(0);
  ItemChange exclusive = DeployedContractData(deployed);
  exclusive.set_permanent_exclusive();

  auto acquired =
      lock.try_atomic_change_lock(nullptr, &exclusive, make_dummy_context());
  ASSERT_TRUE(acquired.has_value());
  EXPECT_EQ(acquired.value(), kDeployCost);

  // A peer deploying the very same hash -- which the regular
  // NewDeploymentLock admits alongside -- is now locked out.
  {
    auto peer = make_deploy_change(0xD0, kContractSize);
    std::optional<DbConflictCode> reason;
    auto peer_ctx = make_dummy_context();
    peer_ctx.conflict_reason = &reason;
    auto blocked = lock.try_atomic_change_lock(nullptr, &peer, peer_ctx);
    ASSERT_FALSE(blocked.has_value());
    EXPECT_EQ(blocked.error(), HogDbError{HogDbCode::kConflict});
    EXPECT_EQ(reason, DbConflictCode::ExclusiveLockDenied);
  }

  // Committing installs a real NewDeploymentLock and finalizes permanently.
  std::vector<const SHA256Hash *> refcount_bumps;
  auto committed =
      lock.commit_change(exclusive, make_deploy_context(refcount_bumps));
  ASSERT_TRUE(committed.has_value());
  EXPECT_EQ(committed.value(), kDeployCost);
  EXPECT_TRUE(lock.is_finalized());
  ASSERT_TRUE(lock.get_inner<NewDeploymentLock>() != nullptr);
  ASSERT_EQ(refcount_bumps.size(), 1U);
  EXPECT_EQ(*refcount_bumps[0], deployed.hash);

  // The permanent exclusive lock outlives the commit: nothing else in the
  // block may touch the key, not even an identical deploy.
  {
    auto peer = make_deploy_change(0xD0, kContractSize);
    std::optional<DbConflictCode> reason;
    auto peer_ctx = make_dummy_context();
    peer_ctx.conflict_reason = &reason;
    auto blocked = lock.try_atomic_change_lock(nullptr, &peer, peer_ctx);
    ASSERT_FALSE(blocked.has_value());
    EXPECT_EQ(reason, DbConflictCode::ExclusiveLockDenied);
  }
}

// The exclusive upgrade is refused while another transaction already holds a
// (regular) reservation on the deployment key -- the contended direction of
// the case above.
TEST(ItemLockTest, ExclusiveDeployContractBlockedByExistingHolder)
{
  ItemLock lock(0);
  auto held = make_deploy_change(0xD3, 8);
  auto r1 = lock.try_atomic_change_lock(nullptr, &held, make_dummy_context());
  ASSERT_TRUE(r1.has_value());

  auto exclusive = make_deploy_change(0xD3, 8);
  exclusive.set_permanent_exclusive();
  std::optional<DbConflictCode> reason;
  auto ctx = make_dummy_context();
  ctx.conflict_reason = &reason;
  auto blocked = lock.try_atomic_change_lock(nullptr, &exclusive, ctx);
  ASSERT_FALSE(blocked.has_value());
  EXPECT_EQ(reason, DbConflictCode::ExclusiveLockDenied);

  // The refusal is a no-op: the original holder still commits normally.
  std::vector<const SHA256Hash *> refcount_bumps;
  auto committed =
      lock.commit_change(held, make_deploy_context(refcount_bumps));
  ASSERT_TRUE(committed.has_value());
  EXPECT_TRUE(lock.is_finalized());
}

// A permanent exclusive lock reports the true (signed) marginal cost rather
// than clamping at zero, so a deployment that shrinks an address's stored
// contract refunds the difference. Pins that deploy changes take the same
// snapshot_cost_transform branch as the other exclusive item types.
TEST(ItemLockTest, ExclusiveDeployContractReportsRefundAgainstSnapshotCost)
{
  constexpr uint32_t kSmallSize = 4;
  const int128_t kDeployCost =
      kTestCostModel.get_deployment_cost(make_deployed_hash(0xD4, kSmallSize));
  const int128_t kSnapshotCost = kDeployCost + 5000;

  ItemLock lock(kSnapshotCost);
  auto exclusive = make_deploy_change(0xD4, kSmallSize);
  exclusive.set_permanent_exclusive();

  auto acquired =
      lock.try_atomic_change_lock(nullptr, &exclusive, make_dummy_context());
  ASSERT_TRUE(acquired.has_value());
  EXPECT_EQ(acquired.value(), -5000);

  std::vector<const SHA256Hash *> refcount_bumps;
  auto committed =
      lock.commit_change(exclusive, make_deploy_context(refcount_bumps));
  ASSERT_TRUE(committed.has_value());
  EXPECT_EQ(committed.value(), -5000);
}

#if !HOGD_SANITIZER_OWNS_OPERATOR_NEW && defined(__cpp_exceptions)

namespace {

// Faults the Nth allocation of a first admission for every N until admission
// stops reaching the fault, and after each fault requires the same lock to
// admit and commit a valid change. Returns how many allocations were faulted.
template<typename MakeChange, typename MakeContext>
int
sweep_first_admission_allocation_faults(MakeChange make_change,
                                        MakeContext make_context)
{
  int faulted = 0;
  for (int nth = 0;; nth++) {
    ItemLock lock(0);
    ItemChange change = make_change();
    const LockContext ctx = make_context();

    bool threw = false;
    try {
      test::ScopedAllocationFailure fail_nth_allocation(nth);
      HogDbStatus<int128_t> res =
          lock.try_atomic_change_lock(nullptr, &change, ctx);
      if (res.has_value()) {
        // Admission made fewer than nth+1 allocations: every allocation on
        // the path has now been faulted once.
        return faulted;
      }
      ADD_FAILURE() << "allocation " << nth << ": " << res.error();
      return faulted;
    } catch (const std::bad_alloc &) {
      threw = true;
    }
    EXPECT_TRUE(threw);
    faulted++;

    // The failed admission must leave the lock as it found it. A same-key
    // retry in the same block is the case that used to abort the node.
    ItemChange retry = make_change();
    auto retried = lock.try_atomic_change_lock(nullptr, &retry, ctx);
    if (!retried.has_value()) {
      ADD_FAILURE() << "retry after faulting allocation " << nth << ": "
                    << retried.error();
      return faulted;
    }
    EXPECT_TRUE(lock.commit_change(retry, committing(ctx)).has_value())
        << "commit after faulting allocation " << nth;
  }
}

} // namespace

#endif // !HOGD_SANITIZER_OWNS_OPERATOR_NEW

// Regression test for issue #3000.
TEST(ItemLockTest, FirstAdmissionAllocationFailureLeavesLockReusable)
{
#if HOGD_SANITIZER_OWNS_OPERATOR_NEW || !defined(__cpp_exceptions)
  GTEST_SKIP() << "faulting an allocation means replacing the global operator "
                  "new, which the sanitizer runtime already defines";
#else
  // Expect at least two fault points: the PointerLock itself and one inside
  // the installed sub-lock.
  EXPECT_GE(sweep_first_admission_allocation_faults(
                [] { return make_rcq_insert_change(0x01); }, make_rcq_context),
            2);
  EXPECT_GE(sweep_first_admission_allocation_faults(
                [] { return ItemChange(ReplayCacheIt(Uniquifier(1, 101))); },
                make_replay_cache_context),
            2);
#endif
}

// Regression test for issue #4444.
TEST(ItemLockTest, RCQConsumeAllocationFailureWithSiblingLeavesConsumerFree)
{
#if HOGD_SANITIZER_OWNS_OPERATOR_NEW || !defined(__cpp_exceptions)
  GTEST_SKIP() << "faulting an allocation means replacing the global operator "
                  "new, which the sanitizer runtime already defines";
#else
  auto make_consume = [] {
    RetrocausalQueueDelta delta;
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume).delta() =
        RetrocausalQueueConsumeDelta{};
    return ItemChange(RetrocausalQueueIt(std::move(delta)));
  };

  // A sibling's pending reservation keeps the RCQ subtype installed, so a
  // failed consume admission must undo its own consumer bit.
  for (int nth = 0;; nth++) {
    ItemLock lock(0);
    auto ctx = make_rcq_context();
    ItemChange sibling(RetrocausalQueueIt(RetrocausalQueueDelta{}));
    ASSERT_TRUE(
        lock.try_atomic_change_lock(nullptr, &sibling, ctx).has_value());

    ItemChange consume = make_consume();
    bool threw = false;
    try {
      test::ScopedAllocationFailure fail_nth_allocation(nth);
      if (lock.try_atomic_change_lock(nullptr, &consume, ctx).has_value()) {
        break;
      }
      FAIL() << "allocation " << nth;
    } catch (const std::bad_alloc &) {
      threw = true;
    }
    EXPECT_TRUE(threw);

    ItemChange retry = make_consume();
    EXPECT_TRUE(lock.try_atomic_change_lock(nullptr, &retry, ctx).has_value())
        << "retry after faulting allocation " << nth;
  }
#endif
}

// A change that became exclusive by narrowing publishes kFinalized when it
// commits, and from then on other transactions reach the typed lock without
// taking the ItemLock's mutex. The exclusive transaction's own commit on the
// typed lock must come before that: it reserved as the only holder of the
// item, and a retrocausal queue lock books the snapshot price against
// whichever commit reaches it first.
//
// Here the item is a 40-byte bytestring at block start (12000 + 40 * 10 =
// 12400). The exclusive transaction deletes it and then inserts one queue
// entry; the other transaction inserts one queue entry as soon as it sees the
// lock finalized. The exclusive commit replaces the bytestring with a
// one-entry queue (12008 - 12400 = -392) and the other commit adds an entry to
// that queue (8). If the other commit could reach the queue lock first, the
// two amounts would swap: the other transaction would be booked the type
// change, and the exclusive one an entry added to a queue that already exists.
//
// Only a thread held up between publishing the state and committing on the
// typed lock would open that window, so the test can only try: it races the
// two commits over and over, bounded in attempts and in time. A run that
// finds nothing does not prove the window is closed.
TEST(ItemLockTest, ExclusiveCommitIsFirstOnTheTypedLock)
{
  if (std::thread::hardware_concurrency() < 2) {
    GTEST_SKIP() << "needs two threads that run at the same time";
  }

  static constexpr StorageCostModel kCostModel =
      StorageCostModel(12000, 10, 8, 7, 1234);
  constexpr int128_t kSnapshotCost = 12400;
  constexpr int128_t kExclusiveCharge = 12008 - 12400;
  constexpr int128_t kSharedCharge = 8;
  ASSERT_TRUE(kCostModel.get_bytestring_cost(40) == kSnapshotCost);

  static const ItemKey key = make_item_key(make_address(4983), 0);
  auto *dao = test_dao();
  auto make_context = [dao] {
    return LockContext(dao, 0, key, &kCostModel, nullptr);
  };

  // The other transaction: waits for each lock to be finalized, then takes it
  // and commits at once.
  std::atomic<ItemLock *> target{nullptr};
  std::atomic<bool> waiting{false};
  std::atomic<bool> stop{false};
  std::atomic<int64_t> shared_charged{0};
  std::thread other([&] {
    auto ctx = make_context();
    for (;;) {
      ItemLock *lock = nullptr;
      while ((lock = target.load(std::memory_order_acquire)) == nullptr) {
        if (stop.load(std::memory_order_acquire)) {
          return;
        }
      }
      waiting.store(true, std::memory_order_release);
      while (!lock->is_finalized()) {
      }
      auto shared = make_rcq_insert_change(0xb2);
      auto reserved = lock->try_atomic_change_lock(nullptr, &shared, ctx);
      CHECK(reserved.has_value());
      auto charged = lock->commit_change(std::move(shared), committing(ctx));
      CHECK(charged.has_value());
      shared_charged.store(static_cast<int64_t>(*charged),
                           std::memory_order_relaxed);
      waiting.store(false, std::memory_order_release);
      target.store(nullptr, std::memory_order_release);
    }
  });

  // Each attempt hands over between two spinning threads, which is slow on a
  // machine with every core busy, so the attempts are also bounded in time.
  constexpr size_t kAttempts = 200'000;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  auto ctx = make_context();
  std::string overtaken;
  for (size_t i = 0; i < kAttempts && overtaken.empty() &&
                     std::chrono::steady_clock::now() < deadline;
       ++i) {
    ItemLock lock(kSnapshotCost);
    auto deletion = make_deletion_change();
    CHECK(lock.try_atomic_change_lock(nullptr, &deletion, ctx).has_value());
    auto inserted = make_rcq_insert_change(0xa1);
    CHECK(inserted.narrow(deletion).has_value());
    CHECK(inserted.is_exclusive());
    CHECK(!inserted.is_permanent_exclusive());
    auto reserved = lock.try_atomic_change_lock(&deletion, &inserted, ctx);
    CHECK(reserved.has_value());

    target.store(&lock, std::memory_order_release);
    while (!waiting.load(std::memory_order_acquire)) {
    }
    auto charged = lock.commit_change(inserted, committing(ctx));
    CHECK(charged.has_value());
    while (target.load(std::memory_order_acquire) != nullptr) {
    }

    const auto exclusive_charged = static_cast<int64_t>(*charged);
    const auto other_charged = shared_charged.load(std::memory_order_relaxed);
    if (exclusive_charged != kExclusiveCharge ||
        other_charged != kSharedCharge) {
      overtaken = std::format(
          "attempt {}: the exclusive commit returned {} (expected {}) against "
          "a reservation of {}; the other commit returned {} (expected {})",
          i, exclusive_charged, static_cast<int64_t>(kExclusiveCharge),
          static_cast<int64_t>(*reserved), other_charged,
          static_cast<int64_t>(kSharedCharge));
    }
  }
  stop.store(true, std::memory_order_release);
  other.join();

  EXPECT_TRUE(overtaken.empty()) << overtaken;
}

// The order that ExclusiveCommitIsFirstOnTheTypedLock races for, checked on
// one thread: an exclusive commit publishes kFinalized, which lets other
// transactions onto the typed lock, only after it has committed there.
//
// Each round fails one more allocation of the commit and requires the lock to
// be unpublished afterwards. The queue lock allocates to store the inserted
// entry, so a commit that publishes first fails here in every run.
TEST(ItemLockTest, ExclusiveCommitAllocationFailureLeavesLockUnpublished)
{
#if HOGD_SANITIZER_OWNS_OPERATOR_NEW || !defined(__cpp_exceptions)
  GTEST_SKIP() << "faulting an allocation means replacing the global operator "
                  "new, which the sanitizer runtime already defines";
#else
  static constexpr StorageCostModel kCostModel =
      StorageCostModel(12000, 10, 8, 7, 1234);
  constexpr int128_t kSnapshotCost = 12400;
  constexpr int128_t kExclusiveCharge = 12008 - 12400;

  static const ItemKey key = make_item_key(make_address(4987), 0);
  const LockContext ctx(test_dao(), 0, key, &kCostModel, nullptr);

  int faulted = 0;
  for (int nth = 0;; nth++) {
    ItemLock lock(kSnapshotCost);
    auto deletion = make_deletion_change();
    ASSERT_TRUE(
        lock.try_atomic_change_lock(nullptr, &deletion, ctx).has_value());
    auto inserted = make_rcq_insert_change(0xa1);
    ASSERT_TRUE(inserted.narrow(deletion).has_value());
    ASSERT_TRUE(inserted.is_exclusive());
    ASSERT_FALSE(inserted.is_permanent_exclusive());
    ASSERT_TRUE(
        lock.try_atomic_change_lock(&deletion, &inserted, ctx).has_value());

    try {
      test::ScopedAllocationFailure fail_nth_allocation(nth);
      auto charged = lock.commit_change(std::move(inserted), committing(ctx));
      // The commit made fewer than nth+1 allocations: each has now failed
      // once.
      ASSERT_TRUE(charged.has_value());
      EXPECT_TRUE(lock.is_finalized());
      EXPECT_EQ(charged.value(), kExclusiveCharge);
      break;
    } catch (const std::bad_alloc &) {
      faulted++;
    }
    ASSERT_FALSE(lock.is_finalized()) << "the commit failed at allocation "
                                      << nth << " and left the lock published";
  }
  EXPECT_GT(faulted, 0);
#endif
}

} // namespace hogd
