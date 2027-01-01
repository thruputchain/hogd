#include <gtest/gtest.h>

#include <memory>
#include <utility>
#include <vector>

#include "address_auth.hh"
#include "auth_claim.hh"
#include "hogd/base/types.h"
#include "hogd/container/merkle/allocator.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/item_lock/pointer_lock.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "storage_cost.hh"
#include "types.hh"
#include "x23/x23.h"

namespace hogd {

namespace {
PublicKeyConfigOpt
make_pk_config(Weight w)
{
  auto [pk, _] = ed25519_keygen();
  PublicKey pk_wrapper(CryptographicScheme::Ed25519);
  pk_wrapper.ed25519() = pk;
  return x23::Ptr<PublicKeyConfig>(
      new PublicKeyConfig{.key = pk_wrapper, .max_weight = w});
}

// Helper to create a dummy LockContext for testing
inline LockContext
make_dummy_context(const StorageCostModel &cost_model)
{
  // These are never dereferenced in most lock implementations
  static HogDbDAO *dummy_dao = nullptr;
  static ItemKey dummy_key = make_item_key(make_address(0), 0);
  return LockContext(dummy_dao, 0, dummy_key, &cost_model, nullptr);
}

// Like the context BlockTX passes to commit_change(), with [arena].
inline LockContext
make_commit_context(const StorageCostModel &cost_model, ValueArena &arena)
{
  LockContext ctx = make_dummy_context(cost_model);
  ctx.arena = &arena;
  return ctx;
}

} // namespace

class ItemChangeAuthTest : public testing::Test {
protected:
  ItemChangeAuthTest() = default;
  ~ItemChangeAuthTest() override = default;

  void SetUp() override
  {
    base_data_ = AddressAuthData{.public_keys = {
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                     make_pk_config(Weight{1}),
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                     make_pk_config(Weight{2}),
                                     nullptr,
                                     make_pk_config(Weight{3}),
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                     nullptr,
                                 }};
  }

  // An ItemLock snapshot whose committed auth row is base_data_. The lock
  // borrows the row, as from a BlockTX.
  std::pair<int128_t, ItemLockCacheData> snapshot()
  {
    auto cache = ItemLockCacheData::from_auth_row(base_data_);
    rows_.push_back(cache.take_cached_auth_row());
    return {0, std::move(cache)};
  }

  // Commits [change] on a lock over base_data_, and checks that the lock and
  // the row it writes, [expected], end up in the arena.
  void commit_into_arena(ItemChange change, const AddressAuthData &expected)
  {
    ValueArena arena;
    ItemLock lock(snapshot());
    ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &change,
                                            make_dummy_context(cost_model_))
                    .has_value());
    // An exclusive lock has no state until it commits.
    EXPECT_EQ(lock.owns_nothing(), change.is_exclusive());

    auto *probe = static_cast<std::byte *>(arena.alloc_bytes(1, 1));
    ASSERT_TRUE(lock.commit_change(std::move(change),
                                   make_commit_context(cost_model_, arena))
                    .has_value());
    auto used = static_cast<size_t>(
        static_cast<std::byte *>(arena.alloc_bytes(1, 1)) - (probe + 1));
    size_t lock_and_row = sizeof(AuthLock) + x23::serialize(expected).size();
    EXPECT_GE(used, lock_and_row);
    EXPECT_LT(used, lock_and_row + alignof(AuthLock));

    EXPECT_TRUE(lock.owns_nothing());
    auto const *inner = lock.get_inner<PointerLock<AuthLock>>();
    ASSERT_NE(inner, nullptr);
    EXPECT_EQ(inner->get()->written_row(), expected);
  }

  AddressAuthData base_data_;
  std::vector<std::unique_ptr<const AddressAuthData>> rows_;
  StorageCostModel cost_model_ = StorageCostModel(StorageCostModelXdr{
      .ext = ExtensionPoint(0),
      .base_data_item_cost = 1000,
      .bytestring_cost_per_byte = 10,
      .base_contract_deployment_cost = 1000,
      .contract_deployment_cost_per_byte = 10,
  });
};

/*
TEST_F(ItemChangeAuthTest, MergeConflict)
{
  AuthDataItem auth_data_item(base_data_);

  auto pk_1 = make_pk_config(Weight{10});

  auth_data_item.set_new_pk(0, pk_1);

  AuthDataItem auth_data_2(base_data_);
  auth_data_2.set_new_pk(0, make_pk_config(Weight{10}));

  auto r = auth_data_item.merge(auth_data_2, &cost_model_);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), HogDbError(HogDbCode::kConflict));

  AuthDataItem auth_data_3(base_data_);
  auth_data_3.set_new_pk(0, pk_1);

  EXPECT_TRUE(auth_data_item.merge(auth_data_3, &cost_model_).has_value());
}

*/

/*

TEST_F(ItemChangeAuthTest, NarrowExclusiveConflict)
{
  AuthDataItem auth_data_item(base_data_);
  auth_data_item.set_new_pk(0, make_pk_config(Weight{10}));
  AuthDataItem auth_data_2(base_data_);
  auth_data_2.set_new_pk(0, nullptr);
  EXPECT_TRUE(auth_data_item.narrow(auth_data_2));

  AuthDataItem auth_data_3(base_data_);
  auth_data_3.set_new_pk(0, make_pk_config(Weight{10}));

  EXPECT_FALSE(auth_data_item.merge(auth_data_3, &cost_model_).has_value());
}

TEST_F(ItemChangeAuthTest, MergeAndUndo)
{
  AuthDataItem auth_data_item(base_data_);

  auto pk_1 = make_pk_config(Weight{10});
  AuthDataItem auth_data_2(base_data_);
  auth_data_2.set_new_pk(0, pk_1);

  EXPECT_TRUE(auth_data_item.merge(auth_data_2, &cost_model_).has_value());

  AuthDataItem auth_data_3(base_data_);
  auth_data_3.set_new_pk(0, nullptr);

  EXPECT_FALSE(auth_data_item.merge(auth_data_3, &cost_model_).has_value());

  auth_data_item.undo_merge(auth_data_2);

  EXPECT_TRUE(auth_data_item.merge(auth_data_3, &cost_model_).has_value());
}

*/

TEST_F(ItemChangeAuthTest, CommitAndBuild)
{
  AuthDataItem auth_data_item;

  auto pk_1 = make_pk_config(Weight{10});
  auth_data_item.set_new_pk(0, pk_1);
  auth_data_item.set_new_pk(1, nullptr);

  ItemLock lock(snapshot());
  ItemChange change = ItemChange(std::move(auth_data_item));
  auto r = lock.try_atomic_change_lock(nullptr, &change,
                                       make_dummy_context(cost_model_));
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r.value(), cost_model_.get_auth_data_cost(3));

  ValueArena arena;
  EXPECT_EQ(lock.commit_change(change, make_commit_context(cost_model_, arena)),
            cost_model_.get_auth_data_cost(3));

  auto const *inner = lock.get_inner<PointerLock<AuthLock>>();
  ASSERT_TRUE(inner != nullptr);
  auto res = inner->get()->written_row();

  EXPECT_EQ(res.public_keys[0], pk_1);
  EXPECT_EQ(res.public_keys[1], nullptr);
}

TEST_F(ItemChangeAuthTest, DeleteKey)
{
  AuthDataItem auth_data_item;

  auth_data_item.set_new_pk(3, nullptr);

  ItemLock lock(snapshot());
  ItemChange change = ItemChange(std::move(auth_data_item));
  auto r = lock.try_atomic_change_lock(nullptr, &change,
                                       make_dummy_context(cost_model_));
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r.value(), cost_model_.get_auth_data_cost(3));

  ValueArena arena;
  EXPECT_EQ(lock.commit_change(change, make_commit_context(cost_model_, arena)),
            cost_model_.get_auth_data_cost(2));

  auto const *inner = lock.get_inner<PointerLock<AuthLock>>();
  ASSERT_TRUE(inner != nullptr);
  auto res = inner->get()->written_row();

  EXPECT_EQ(res.public_keys[3], nullptr);
}

// A commit moves the lock into the arena and writes the row there once.
TEST_F(ItemChangeAuthTest, CommitWritesTheRowIntoTheArena)
{
  auto pk = make_pk_config(Weight{10});
  AuthDataItem auth_data_item;
  auth_data_item.set_new_pk(0, pk);
  auth_data_item.set_new_pk(3, nullptr);
  auth_data_item.set_new_required_weight(Weight{5});

  AddressAuthData expected = base_data_;
  expected.public_keys[0] = pk;
  expected.public_keys[3] = nullptr;
  expected.required_weight = Weight{5};
  expected.last_written_height = make_dummy_context(cost_model_).block_height;

  commit_into_arena(ItemChange(std::move(auth_data_item)), expected);
}

// An exclusive commit builds the lock in the arena and writes the row there.
TEST_F(ItemChangeAuthTest, ExclusiveCommitWritesTheRowIntoTheArena)
{
  auto pk = make_pk_config(Weight{10});
  AuthDataItem auth_data_item;
  auth_data_item.set_new_pk(0, pk);
  ItemChange change(std::move(auth_data_item));
  change.set_permanent_exclusive();

  AddressAuthData expected = base_data_;
  expected.public_keys[0] = pk;
  expected.last_written_height = make_dummy_context(cost_model_).block_height;

  commit_into_arena(std::move(change), expected);
}

} // namespace hogd
