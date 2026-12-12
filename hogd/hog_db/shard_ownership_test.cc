#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>

#include "db_sched.hh"
#include "sched_db.hh"
#include "types.hh"

#include "hogd/base/io.h"
#include "hogd/base/status.h"
#include "hogd/base/types.h"
#include "hogd/db_shard_routing/shard_routing.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/ramdb/db.h"
#include "hogd/ramdb/db_status.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "x23/tests/death_test.h"

namespace hogd {
namespace {

class ShardOwnershipTest : public testing::Test {
protected:
  void SetUp() override
  {
    ErrnoStatus<Directory> dir = Directory::open_temporary();
    ASSERT_TRUE(static_cast<bool>(dir));

    constexpr size_t kHeapSize = 10_MiB;
    DBStatus<std::unique_ptr<Database>> db =
        Database::open(dir->get_path(), Database::estimate_heap_size(kHeapSize),
                       0);
    ASSERT_TRUE(db);
    db_ = HogDbDAO(RAMDB(std::move(*db)));
  }

  // Returns the first test address that `shard` holds when the validator has
  // `total_shards` shards.
  static Address address_on_shard(size_t shard, size_t total_shards)
  {
    for (std::uint64_t n = 1;; ++n) {
      Address addr = make_address(n);
      if (shard_of_address(addr.as_bytes().first<kAddressSize>(),
                           total_shards) == shard) {
        return addr;
      }
    }
  }

  HogDbDAO db_;
};

TEST_F(ShardOwnershipTest, OwningShardRoutesAddressKeysByAddress)
{
  constexpr size_t kShards = 4;
  for (std::uint64_t n = 1; n <= 64; ++n) {
    const Address addr = make_address(n);
    const size_t expected =
        shard_of_address(addr.as_bytes().first<kAddressSize>(), kShards);
    const ItemKey contract_data = make_item_key(addr, n);

    auto age = make_address_key(addr, Prefix::kNativeTokenAge);
    auto balance = make_address_key(addr, Prefix::kBalance);
    auto auth = make_address_key(addr, Prefix::kAddressAuthData);
    auto metadata = make_address_key(addr, Prefix::kAddressMetadata);
    auto data = make_contract_data_key(contract_data);
    auto replay = make_replay_cache_data_key(addr, BlockHeight{7});
    auto rcq = make_retrocausal_queue_block_key(contract_data, 3);

    const std::array<std::span<const std::byte>, 7> keys = {
        std::as_bytes(std::span(age)),  std::as_bytes(std::span(balance)),
        std::as_bytes(std::span(auth)), std::as_bytes(std::span(metadata)),
        std::as_bytes(std::span(data)), std::as_bytes(std::span(replay)),
        std::as_bytes(std::span(rcq))};
    for (std::span<const std::byte> key : keys) {
      EXPECT_EQ(owning_shard(key, kShards), std::optional<size_t>(expected))
          << "prefix " << std::to_integer<int>(key[0]);
    }
  }
}

TEST_F(ShardOwnershipTest, OwningShardPutsContractCodeOnShardZero)
{
  SHA256Hash hash{};
  hash.fill(0x5a);
  auto code = make_contract_code_key(hash);
  auto chunk = make_contract_code_chunk_key(hash, 2);
  std::array<std::byte, 1 + sizeof(hash)> refcount{};
  refcount[0] = static_cast<std::byte>(Prefix::kContractRefcount);

  const std::array<std::span<const std::byte>, 3> keys = {
      std::as_bytes(std::span(code)), std::as_bytes(std::span(chunk)),
      std::span<const std::byte>(refcount)};
  for (std::span<const std::byte> key : keys) {
    EXPECT_EQ(owning_shard(key, 4), std::optional<size_t>(kContractCodeShard));
  }
}

TEST_F(ShardOwnershipTest, OwningShardSkipsGlobalMetadata)
{
  constexpr std::string_view kTipKey = "<DBTIP";
  EXPECT_EQ(owning_shard(std::as_bytes(std::span(kTipKey)), 4), std::nullopt);
}

TEST_F(ShardOwnershipTest, OwningShardPanicsOnUnknownPrefix)
{
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  constexpr std::array<std::byte, 2> kKey = {std::byte{'Z'}, std::byte{0}};
  X23_EXPECT_DEATH(std::ignore = owning_shard(kKey, 4),
                   "owning_shard: unknown key prefix 90");
}

TEST_F(ShardOwnershipTest, OwnershipInvariantRejectsKeyOfOtherShard)
{
  const ShardIdentity identity{.shard_id = 0, .total_shards = 2};
  db_.enable_debug_invariants(StorageCostModel::default_cost_model(), identity);
  ASSERT_TRUE(db_.write_nnint128(make_item_key(address_on_shard(0, 2), 1), 5));
  EXPECT_TRUE(db_.check_invariants());
  db_.clear_invariants();

  db_.enable_debug_invariants(StorageCostModel::default_cost_model(), identity);
  ASSERT_TRUE(db_.write_nnint128(make_item_key(address_on_shard(1, 2), 1), 5));
  EXPECT_FALSE(db_.check_invariants());
}

// Create a balance from nothing, which changes the token supply. The
// conservation check catches this only when the validator has one shard.
TEST_F(ShardOwnershipTest, ConservationCheckRunsOnSingleShardOnly)
{
  auto mint = [this](Address const &addr) {
    ASSERT_TRUE(db_.write_address_balance(addr, 1000));
    ASSERT_TRUE(db_.write_address_average_native_token_age(
        NativeTokenAge{.address = addr.get_raw()}));
  };

  db_.enable_debug_invariants(StorageCostModel::default_cost_model(),
                              kSingleShardIdentity);
  mint(make_address(std::uint64_t{11}));
  EXPECT_FALSE(db_.check_invariants());
  db_.clear_invariants();

  const ShardIdentity identity{.shard_id = 1, .total_shards = 2};
  db_.enable_debug_invariants(StorageCostModel::default_cost_model(), identity);
  mint(address_on_shard(1, 2));
  EXPECT_TRUE(db_.check_invariants());
}

} // namespace
} // namespace hogd
