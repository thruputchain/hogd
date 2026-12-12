#include <gtest/gtest.h>

#include <fcntl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <functional>
#include <latch>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

// xdr types
#include "address_auth.hh"
#include "auth_claim.hh"
#include "consensus.hh"
#include "contract.hh"
#include "db_conflict.hh"
#include "db_sched.hh"
#include "retrocausal_queue.hh"
#include "rpc_types.hh"
#include "storage_cost.hh"
#include "storage_item.hh"
#include "transaction.hh"
#include "types.hh"

#include "hogd/base/bits.h"
#include "hogd/base/compiler.h"
#include "hogd/base/log.h"
#include "hogd/base/perthread_arc.h"
#include "hogd/base/xdr_util.h" // IWYU pragma: keep
#include "hogd/crypto/lthash16.h"
#include "hogd/db_shard_routing/shard_routing.h"
#include "hogd/genesis/genesis_constants.h"
#include "hogd/hog_db/auth_change_subscription_manager.h"
#include "hogd/hog_db/background_commit_worker.h"
#include "hogd/hog_db/block_tx.h"
#include "hogd/hog_db/contract_refcount.h"
#include "hogd/hog_db/invoke_tx.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/item_lock/new_deployment_lock.h"
#include "hogd/hog_db/item_lock/nnint128_lock.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "precompiles.hh"

#include "hog_exec_constants.hh"
#include "hogd/base/io.h"
#include "hogd/base/span.h"
#include "hogd/base/status.h"
#include "hogd/base/test_support/alloc_fault.h"
#include "hogd/base/types.h"
#include "hogd/container/synchronized_map.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_db/change_set.h"
#include "hogd/hog_db/db_hash.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/invariant_contract_refcount.h"
#include "hogd/hog_db/native_token_age_reconciliation.h"
#include "hogd/hog_db/status.h"
#include "hogd/hog_exec/common/limits.h"
#include "hogd/init.h"
#include "hogd/ramdb/constants.h"
#include "hogd/ramdb/db.h"
#include "hogd/ramdb/db_status.h"
#include "x23/serialize.h"
#include "x23/tests/death_test.h"
#include "x23/vec.h"
#include "x23/x23.h"

namespace hogd {

// NOLINTNEXTLINE(misc-use-internal-linkage)
class HogDbTest : public testing::Test {
protected:
  HogDbTest() = default;
  ~HogDbTest() override = default;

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

  HogDbDAO db_;

  StorageCostModel cost_model_ = StorageCostModel(StorageCostModelXdr{
      .ext = ExtensionPoint(0),
      .base_data_item_cost = 12000,
      .bytestring_cost_per_byte = 10,
      .base_contract_deployment_cost = 12000,
      .contract_deployment_cost_per_byte = 10,
      .replay_cache_cost_per_entry = 7,
  });

  StorageCostModel cost_model_with_balance_cost_ =
      StorageCostModel(StorageCostModelXdr{
          .ext = ExtensionPoint(0),
          .base_data_item_cost = 12000,
          .bytestring_cost_per_byte = 10,
          .base_contract_deployment_cost = 12000,
          .contract_deployment_cost_per_byte = 10,
          .replay_cache_cost_per_entry = 7,
          .balance_cost = 1000,
      });

  AuthChangeSubscriptionManager subscription_manager_;
  BackgroundCommitWorker background_commit_worker_ =
      BackgroundCommitWorker(subscription_manager_, nullptr);

  template<typename F>
  void commit_block_expect_db_hash_matches_full(BlockHeight height, F &&fn)
  {
    StorageLongHash base_hash = db_.compute_full_db_hash();

    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    fn(invoke_tx);

    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());

    auto hash_result = block_tx.get().close(base_hash);
    ASSERT_TRUE(hash_result.has_value());
    StorageLongHash incremental_hash = *hash_result;
    ASSERT_TRUE(block_tx.get().commit());

    StorageLongHash full_hash = db_.compute_full_db_hash();
    EXPECT_EQ(incremental_hash, full_hash);
  }

  template<typename F>
  StorageLongHash commit_block_and_return_db_hash(BlockHeight height, F &&fn)
  {
    StorageLongHash base_hash = db_.compute_full_db_hash();

    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    bool acquired_reference = block_tx.try_acquire_reference();
    EXPECT_TRUE(acquired_reference);
    if (!acquired_reference) {
      return {};
    }
    InvokeTX invoke_tx(block_tx);

    fn(invoke_tx);

    bool synced_balances = static_cast<bool>(invoke_tx.sync_balance_locks());
    EXPECT_TRUE(synced_balances);
    if (!synced_balances) {
      return {};
    }
    auto commit_result = invoke_tx.commit();
    EXPECT_TRUE(commit_result.has_value());
    if (!commit_result.has_value()) {
      return {};
    }

    auto hash_result = block_tx.get().close(base_hash);
    EXPECT_TRUE(hash_result.has_value());
    if (!hash_result.has_value()) {
      return {};
    }
    StorageLongHash incremental_hash = *hash_result;
    bool committed = static_cast<bool>(block_tx.get().commit());
    EXPECT_TRUE(committed);
    if (!committed) {
      return {};
    }
    EXPECT_EQ(incremental_hash, db_.compute_full_db_hash());
    return incremental_hash;
  }

  void setup_contract_address(const Address &addr)
  {
    ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));
    ASSERT_TRUE(db_.write_address_metadata(
        addr,
        DeployedContractHash{.hash = sha256(std::as_bytes(std::span("seed"))),
                             .contract_size = 10,
                             .contract_type = ContractType::kRv32}));
  }

  uint64_t contract_refcount(const SHA256Hash &hash)
  {
    auto count = db_.read_contract_refcount(hash);
    EXPECT_TRUE(count);
    return count ? *count : std::numeric_limits<uint64_t>::max();
  }
};

namespace {

constexpr ItemKey
make_key(size_t addr, size_t item)
{
  return make_item_key(make_address(addr), item);
}

std::array<std::byte, sizeof(int128_t)>
raw_int128_le_bytes(int128_t value)
{
  int128_t le = cpu_to_le(value);
  std::array<std::byte, sizeof(int128_t)> out{};
  std::memcpy(out.data(), &le, out.size());
  return out;
}

constexpr uint64_t kAddress = 0xdeadbeef;

NativeTokenAge
make_native_token_age(const Address &addr, uint128_t to_schedule,
                      uint128_t already_scheduled, uint128_t received,
                      BlockHeight to_schedule_age,
                      BlockHeight already_scheduled_age,
                      BlockHeight received_age)
{
  return NativeTokenAge{
      .address = addr.get_raw(),
      .num_native_tokens = {to_xdr(to_schedule), to_xdr(already_scheduled),
                            to_xdr(received)},
      .average_ages = {to_schedule_age, already_scheduled_age, received_age},
  };
}

// Deterministic non-trivial payload so chunk reassembly errors are visible.
x23::Vec<uint8_t>
make_code_bytes(size_t size)
{
  x23::Vec<uint8_t> buf;
  buf.resize_uninitialized(size);
  for (size_t i = 0; i < size; ++i) {
    buf[i] = static_cast<uint8_t>((i * 31) + 7);
  }
  return buf;
}

// Largest value length that stores inline under the 33-byte contract-code key.
size_t
max_inline_contract_code_size()
{
  size_t size = kBigItemThreshold;
  while (
      !Database::item_fits(make_contract_code_key(SHA256Hash{}).size(), size)) {
    --size;
  }
  return size;
}

// Registers an Ed25519 key filled with key_fill at slot public_key_id.
AuthDataChangeSigner
make_key_registration(uint32_t public_key_id, uint8_t key_fill)
{
  PublicKey key;
  key.ed25519().fill(key_fill);
  return AuthDataChangeSigner{.public_key_id = public_key_id,
                              .public_key = x23::Ptr<PublicKeyConfig>(
                                  new PublicKeyConfig{.key = key,
                                                      .max_weight = 100})};
}

} // namespace

TEST_F(HogDbTest, ContractCodeChunkedRoundtrip)
{
  const size_t max_inline = max_inline_contract_code_size();
  const std::array<size_t, 5> sizes = {
      max_inline,                          // largest inline row
      max_inline + 1,                      // smallest chunked row
      (2 * kContractCodeChunkPayloadSize), // exact multiple of chunk payload
      (2 * kContractCodeChunkPayloadSize) + 1, // one byte into a final chunk
      kMaxSerializedContractBytes,             // largest row hog_db accepts
  };
  uint8_t which = 0;
  for (size_t size : sizes) {
    SHA256Hash hash{};
    hash[0] = 0xC0;
    hash[1] = which++;
    auto buf = make_code_bytes(size);
    auto buf_span = std::as_bytes(std::span(buf));
    ASSERT_TRUE(db_.write_contract_code(hash, buf_span)) << size;
    auto rcode = db_.read_contract_code(hash);
    ASSERT_TRUE(rcode) << size;
    EXPECT_TRUE(std::ranges::equal(buf_span, *rcode)) << size;
    // Re-writing the same row is idempotent (content-addressed rows can be
    // staged again by a later transaction deploying the same contract).
    ASSERT_TRUE(db_.write_contract_code(hash, buf_span)) << size;
    auto rcode2 = db_.read_contract_code(hash);
    ASSERT_TRUE(rcode2) << size;
    EXPECT_TRUE(std::ranges::equal(buf_span, *rcode2)) << size;
  }
}

// Guards db_hash compatibility: a row that fits one item must keep the exact
// pre-chunking layout (type 0 at the 33-byte key, no chunk items), so
// chunking changes nothing for existing state.
TEST_F(HogDbTest, ContractCodeSmallRowKeepsLegacyInlineLayout)
{
  SHA256Hash hash{};
  hash[0] = 0xC1;
  auto buf = make_code_bytes(100);
  ASSERT_TRUE(db_.write_contract_code(hash, std::as_bytes(std::span(buf))));

  auto key = make_contract_code_key(hash);
  auto type = db_.get_ramdb().get_type(std::as_bytes(std::span(key)));
  ASSERT_TRUE(type);
  EXPECT_EQ(*type, kContractCodeInline);

  auto chunk_key = make_contract_code_chunk_key(hash, 0);
  EXPECT_FALSE(db_.get_ramdb().get_type(std::as_bytes(std::span(chunk_key))));
}

TEST_F(HogDbTest, ContractCodeMissingChunkIsCorruption)
{
  SHA256Hash hash{};
  hash[0] = 0xC2;
  auto buf = make_code_bytes(kMaxSerializedContractBytes);
  ASSERT_TRUE(db_.write_contract_code(hash, std::as_bytes(std::span(buf))));

  auto chunk_key = make_contract_code_chunk_key(hash, 1);
  ASSERT_TRUE(db_.get_ramdb().remove(std::as_bytes(std::span(chunk_key))));

  auto rcode = db_.read_contract_code(hash);
  ASSERT_FALSE(rcode);
  EXPECT_EQ(rcode.error().code(), HogDbCode::kCorruption);
}

// The chunked-head sanity checks (unknown type byte, fits-inline total,
// out-of-range chunk count) all reject with kCorruption -- and they run
// before read_contract_code allocates `total` bytes, so a hostile head cannot
// drive a huge allocation (the 0xFFFFFFFF case would be a 4 GiB buffer).
TEST_F(HogDbTest, ContractCodeTamperedHeadIsCorruption)
{
  SHA256Hash hash{};
  hash[0] = 0xC3;
  auto buf = make_code_bytes(kMaxSerializedContractBytes);
  ASSERT_TRUE(db_.write_contract_code(hash, std::as_bytes(std::span(buf))));

  auto key = make_contract_code_key(hash);
  auto key_span = std::as_bytes(std::span(key));

  auto expect_corrupt_after = [&](uint8_t type,
                                  std::span<const std::byte> value) {
    ASSERT_TRUE(db_.get_ramdb().put(key_span, type, value));
    auto rcode = db_.read_contract_code(hash);
    ASSERT_FALSE(rcode);
    EXPECT_EQ(rcode.error().code(), HogDbCode::kCorruption);
  };

  // Unknown head type byte.
  auto valid_len = x23::serialize(static_cast<uint32_t>(buf.size()));
  expect_corrupt_after(7, std::as_bytes(std::span(valid_len)));

  // Chunked head describing a row small enough to be stored inline.
  auto small_len = x23::serialize(static_cast<uint32_t>(100));
  expect_corrupt_after(kContractCodeChunkedHead,
                       std::as_bytes(std::span(small_len)));

  // Chunked head describing more chunks than a one-byte index addresses.
  auto huge_len = x23::serialize(static_cast<uint32_t>(0xFFFFFFFF));
  expect_corrupt_after(kContractCodeChunkedHead,
                       std::as_bytes(std::span(huge_len)));
}

// for_each_contract_code_item emits payload chunks before the chunked head, so
// a reader that observes a head always finds complete chunks. Pin that
// ordering: it is documented behavior the read path relies on.
TEST_F(HogDbTest, ContractCodeChunkedItemsEmitHeadLast)
{
  SHA256Hash hash{};
  hash[0] = 0xC4;
  auto buf = make_code_bytes((2 * kContractCodeChunkPayloadSize) + 1);

  std::vector<std::pair<size_t, uint8_t>> emitted; // (key length, type)
  for_each_contract_code_item(hash, std::as_bytes(std::span(buf)),
                              [&](std::span<const std::byte> key, uint8_t type,
                                  std::span<const std::byte> /*value*/) {
                                emitted.emplace_back(key.size(), type);
                              });

  ASSERT_EQ(emitted.size(), 4U); // 3 chunks + head
  for (size_t i = 0; i + 1 < emitted.size(); ++i) {
    EXPECT_EQ(emitted[i].first, sizeof(SHA256Hash) + 2) << i;
    EXPECT_EQ(emitted[i].second, kContractCodeChunk) << i;
  }
  EXPECT_EQ(emitted.back().first, sizeof(SHA256Hash) + 1);
  EXPECT_EQ(emitted.back().second, kContractCodeChunkedHead);
}

TEST_F(HogDbTest, ContractRefcountMissingRowReadsZero)
{
  SHA256Hash hash{};
  hash[0] = 0xD0;
  auto count = db_.read_contract_refcount(hash);
  ASSERT_TRUE(count);
  EXPECT_EQ(*count, 0U);
}

TEST_F(HogDbTest, ContractRefcountRoundtrip)
{
  SHA256Hash hash{};
  hash[0] = 0xD1;
  for (uint64_t count : {uint64_t{1}, uint64_t{3}, uint64_t{1} << 40,
                         std::numeric_limits<uint64_t>::max()}) {
    ASSERT_TRUE(db_.write_contract_refcount(hash, count)) << count;
    auto read = db_.read_contract_refcount(hash);
    ASSERT_TRUE(read) << count;
    EXPECT_EQ(*read, count);
  }

  // Refcounts are keyed by code hash alone.
  SHA256Hash other = hash;
  other[1] = 1;
  auto read_other = db_.read_contract_refcount(other);
  ASSERT_TRUE(read_other);
  EXPECT_EQ(*read_other, 0U);
}

// The row feeds the db_hash, so its bytes are fixed: a kContractRefcount row
// holding the count as a little-endian uint64 at (kContractRefcount || hash).
TEST_F(HogDbTest, ContractRefcountRowIsLittleEndianUint64)
{
  SHA256Hash hash{};
  hash[0] = 0xD2;
  constexpr uint64_t kCount = 0x0102030405060708ULL;
  ASSERT_TRUE(db_.write_contract_refcount(hash, kCount));

  auto key = make_contract_refcount_key(hash);
  ASSERT_EQ(key.size(), sizeof(SHA256Hash) + 1);
  EXPECT_EQ(static_cast<Prefix>(key[0]), Prefix::kContractRefcount);
  EXPECT_TRUE(std::ranges::equal(std::span(key).subspan(1),
                                 std::as_bytes(std::span(hash))));

  auto raw = db_.get_ramdb().get(std::as_bytes(std::span(key)));
  ASSERT_TRUE(raw);
  EXPECT_EQ(raw->type, kContractRefcount);
  const std::array<std::byte, 8> expected{std::byte{8}, std::byte{7},
                                          std::byte{6}, std::byte{5},
                                          std::byte{4}, std::byte{3},
                                          std::byte{2}, std::byte{1}};
  EXPECT_TRUE(std::ranges::equal(raw->value, expected));
}

// A count of zero has one encoding, no row, so a refcount that returns to
// zero leaves the db_hash where it would be had the row never existed.
TEST_F(HogDbTest, ContractRefcountZeroRemovesRow)
{
  SHA256Hash hash{};
  hash[0] = 0xD3;
  const StorageLongHash empty_hash = db_.compute_full_db_hash();

  ASSERT_TRUE(db_.write_contract_refcount(hash, 5));
  EXPECT_NE(db_.compute_full_db_hash(), empty_hash);

  ASSERT_TRUE(db_.write_contract_refcount(hash, 0));
  auto key = make_contract_refcount_key(hash);
  auto raw = db_.get_ramdb().get(std::as_bytes(std::span(key)));
  ASSERT_FALSE(raw);
  EXPECT_EQ(raw.error(), HogDbCode::kNotFound);
  auto count = db_.read_contract_refcount(hash);
  ASSERT_TRUE(count);
  EXPECT_EQ(*count, 0U);
  EXPECT_EQ(db_.compute_full_db_hash(), empty_hash);

  // Zeroing a missing row is a no-op.
  ASSERT_TRUE(db_.write_contract_refcount(hash, 0));
  EXPECT_EQ(db_.compute_full_db_hash(), empty_hash);
}

TEST_F(HogDbTest, ContractRefcountNonCanonicalRowIsCorruption)
{
  SHA256Hash hash{};
  hash[0] = 0xD4;
  auto key = make_contract_refcount_key(hash);
  auto key_span = std::as_bytes(std::span(key));

  auto expect_corrupt = [&](uint8_t type, std::span<const std::byte> value) {
    ASSERT_TRUE(db_.get_ramdb().put(key_span, type, value));
    auto count = db_.read_contract_refcount(hash);
    ASSERT_FALSE(count);
    EXPECT_EQ(count.error(), HogDbCode::kCorruption);
  };

  // Zero is stored as no row.
  expect_corrupt(kContractRefcount, std::array<std::byte, sizeof(uint64_t)>{});
  // Right width, wrong type.
  std::array<std::byte, sizeof(uint64_t)> one{};
  one.front() = std::byte{1};
  expect_corrupt(kNNInt128, one);
  // Right type, wrong width: the 16-byte int128 encoding of 1.
  expect_corrupt(kContractRefcount, int128_to_xdr_bytes(1));
}

TEST_F(HogDbTest, DataAccessObject)
{
  //
  // Global operations
  //

  // test db tip
  ConsensusValue tip_value{};
  tip_value.proposal_header.block_height = 10;
  tip_value.proposal_header.txs_hash = sha256(std::as_bytes(std::span("foo")));
  DbTip tip{.id = 30,
            .storage_long_hash =
                db_hash_from_buf(std::as_bytes(std::span("foo"))),
            .value = std::move(tip_value)};
  EXPECT_TRUE(db_.write_dbtip(tip));
  HogDbStatus<DbTip> rtip = db_.read_dbtip();
  EXPECT_TRUE(rtip);
  if (rtip) {
    EXPECT_EQ(*rtip, tip);
  }

  //
  // Address operations
  //
  Address addr = make_address(kAddress);

  // test address balance
  EXPECT_TRUE(db_.write_address_balance(addr, 10));
  HogDbStatus<int128_t> bal = db_.read_address_balance(addr);
  EXPECT_TRUE(bal);
  if (bal) {
    EXPECT_EQ(*bal, 10);
  }

  // test contract code hash
  std::string test_code("contract code is here");
  uint32_t contract_size = test_code.size();
  SHA256Hash hash = sha256(std::as_bytes(std::span(test_code)));
  EXPECT_TRUE(db_.write_address_metadata(
      addr, DeployedContractHash{.hash = hash,
                                 .contract_size = contract_size,
                                 .contract_type = ContractType::kRv32}));
  auto rhash = db_.read_address_metadata(addr);
  EXPECT_TRUE(rhash);
  if (rhash) {
    EXPECT_EQ(hash, rhash->hash);
  }

  // test contract code
  EXPECT_TRUE(
      db_.write_contract_code(hash, std::as_bytes(std::span(test_code))));
  HogDbStatus<OwningSpan<const std::byte>> rcode = db_.read_contract_code(hash);
  EXPECT_TRUE(rcode);
  if (rcode) {
    EXPECT_EQ(std::as_bytes(std::span(test_code)), *rcode);
  }

  //
  // Item operations
  //
  ItemKey ikey = make_key(kAddress, kAddress);

  // test nnint128 item
  int128_t test_nnint128 = 10;
  EXPECT_TRUE(db_.write_nnint128(ikey, test_nnint128));
  HogDbStatus<int128_t> rnnint128 = db_.read_nnint128(ikey);
  EXPECT_TRUE(rnnint128);
  if (rnnint128) {
    EXPECT_EQ(test_nnint128, *rnnint128);
  }
  HogDbStatus<std::pair<int128_t, ItemLockCacheData>> rsize =
      db_.get_charged_storage_cost_and_cache_data(ikey, &cost_model_);
  EXPECT_TRUE(rsize);
  if (rsize) {
    EXPECT_EQ(cost_model_.get_nnint_cost(), rsize->first);
  }
  HogDbStatus<uint8_t> rtype = db_.get_item_type(ikey);
  EXPECT_TRUE(rtype);
  if (rtype) {
    EXPECT_EQ(kNNInt128, *rtype);
  }
  EXPECT_TRUE(db_.remove_item(ikey));

  // test bytes item
  std::string test_bytes("bytes data is here");
  EXPECT_TRUE(db_.write_bytes(ikey, std::as_bytes(std::span(test_bytes))));
  HogDbStatus<OwningSpan<const std::byte>> rbytes = db_.read_bytes(ikey);
  EXPECT_TRUE(rbytes);
  if (rbytes) {
    EXPECT_EQ(std::as_bytes(std::span(test_bytes)), *rbytes);
  }
  rsize = db_.get_charged_storage_cost_and_cache_data(ikey, &cost_model_);
  EXPECT_TRUE(rsize);
  if (rsize) {
    EXPECT_EQ(cost_model_.get_bytestring_cost(test_bytes.size()), rsize->first);
  }
  rtype = db_.get_item_type(ikey);
  EXPECT_TRUE(rtype);
  if (rtype) {
    EXPECT_EQ(kBytes, *rtype);
  }
  EXPECT_TRUE(db_.remove_item(ikey));
}

// NOLINTBEGIN(bugprone-unchecked-optional-access)
TEST_F(HogDbTest, ItemLockCacheData)
{
  ItemKey ikey = make_key(kAddress, kAddress);
  EXPECT_TRUE(db_.write_nnint128(ikey, 0xABCD'EF01'2345'6789));
  HogDbStatus<int128_t> rnnint128 = db_.read_nnint128(ikey);
  ASSERT_TRUE(rnnint128);
  EXPECT_EQ(0xABCD'EF01'2345'6789, *rnnint128);

  HogDbStatus<std::pair<int128_t, ItemLockCacheData>> rsize =
      db_.get_charged_storage_cost_and_cache_data(ikey, &cost_model_);
  ASSERT_TRUE(rsize);
  EXPECT_EQ(cost_model_.get_nnint_cost(), rsize->first);

  ASSERT_TRUE(rsize->second.is_cached_nnint128_base());
  EXPECT_EQ(0xABCD'EF01'2345'6789, rsize->second.get_cached_nnint128_base());
}

TEST_F(HogDbTest, ItemLockCacheDataBalance)
{
  ItemKey ikey = make_address_balance_item_key(make_address(kAddress));
  EXPECT_TRUE(db_.write_address_balance(ikey.get_address(), 100000));
  auto rbalance =
      db_.get_charged_storage_cost_and_cache_data(ikey, &cost_model_);
  ASSERT_TRUE(rbalance);
  EXPECT_EQ(0, rbalance->first);
  ASSERT_TRUE(rbalance->second.is_cached_balance());
  EXPECT_EQ(100000, rbalance->second.get_cached_balance().value());
}

TEST_F(HogDbTest, NNIntAndBalancePersistenceUseCanonicalXdrBytes)
{
  constexpr int128_t kNNIntValue =
      (int128_t{0x0102030405060708LL} << 64) | 0x1112131415161718ULL;
  ItemKey item_key = make_key(kAddress + 20, 7);

  ASSERT_TRUE(db_.write_nnint128(item_key, kNNIntValue));

  auto raw_item = db_.read_contract_data_item(item_key);
  ASSERT_TRUE(raw_item);
  ASSERT_EQ(raw_item->type, kNNInt128);
  ASSERT_EQ(raw_item->value.size(), sizeof(int128_xdr));

  auto canonical_item_bytes = int128_to_xdr_bytes(kNNIntValue);
  auto raw_item_bytes = raw_int128_le_bytes(kNNIntValue);
  EXPECT_TRUE(std::equal(raw_item->value.begin(), raw_item->value.end(),
                         canonical_item_bytes.begin()));
  EXPECT_FALSE(std::equal(raw_item->value.begin(), raw_item->value.end(),
                          raw_item_bytes.begin()));

  auto reread_item = db_.read_nnint128(item_key);
  ASSERT_TRUE(reread_item);
  EXPECT_EQ(*reread_item, kNNIntValue);

  auto cached_item =
      db_.get_charged_storage_cost_and_cache_data(item_key, &cost_model_);
  ASSERT_TRUE(cached_item);
  EXPECT_EQ(cached_item->first, cost_model_.get_nnint_cost());
  ASSERT_TRUE(cached_item->second.is_cached_nnint128_base());
  EXPECT_EQ(cached_item->second.get_cached_nnint128_base(), kNNIntValue);

  const Address kBalanceAddr = make_address(kAddress + 21);
  constexpr int128_t kBalanceValue =
      (int128_t{0x2122232425262728LL} << 64) | 0x3132333435363738ULL;

  ASSERT_TRUE(db_.write_address_balance(kBalanceAddr, kBalanceValue));

  auto balance_key = make_address_key(kBalanceAddr, Prefix::kBalance);
  auto raw_balance =
      db_.get_ramdb().get_if_type(std::as_bytes(std::span(balance_key)),
                                  kNNInt128);
  ASSERT_TRUE(raw_balance);
  ASSERT_EQ(raw_balance->size(), sizeof(int128_xdr));

  auto canonical_balance_bytes = int128_to_xdr_bytes(kBalanceValue);
  auto raw_balance_bytes = raw_int128_le_bytes(kBalanceValue);
  EXPECT_TRUE(std::equal(raw_balance->begin(), raw_balance->end(),
                         canonical_balance_bytes.begin()));
  EXPECT_FALSE(std::equal(raw_balance->begin(), raw_balance->end(),
                          raw_balance_bytes.begin()));

  auto reread_balance = db_.read_address_balance(kBalanceAddr);
  ASSERT_TRUE(reread_balance);
  EXPECT_EQ(*reread_balance, kBalanceValue);
}

TEST_F(HogDbTest, NegativeBaseConcurrentAddsPersistMaxValue)
{
  constexpr int128_t kBaseValue = -100;
  ItemKey item_key = make_key(kAddress + 22, 7);
  LockContext ctx(&db_, BlockHeight{1}, item_key, &cost_model_);
  NNInt128Lock lock(kBaseValue);

  NNInt128 large_add(kBaseValue, std::numeric_limits<int128_t>::max());
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &large_add, ctx));

  NNInt128 small_add(kBaseValue, 100);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &small_add, ctx));

  auto changes = db_.create_changeset();
  ASSERT_TRUE(lock.stage_committed_changes(ctx, changes));
  ASSERT_TRUE(db_.apply(changes));

  auto reread_value = db_.read_nnint128(item_key);
  ASSERT_TRUE(reread_value);
  EXPECT_EQ(*reread_value, std::numeric_limits<int128_t>::max());
}

TEST_F(HogDbTest, ItemLockCacheDataNoBalance)
{
  ItemKey ikey = make_address_balance_item_key(make_address(kAddress));
  HogDbStatus<std::pair<int128_t, ItemLockCacheData>> rbalance =
      db_.get_charged_storage_cost_and_cache_data(ikey, &cost_model_);
  ASSERT_TRUE(rbalance);
  EXPECT_EQ(0, rbalance->first);
  ASSERT_TRUE(rbalance->second.is_cached_balance());
  EXPECT_FALSE(rbalance->second.get_cached_balance().has_value());
}

TEST_F(HogDbTest, NativeTokenAgeWrittenOnDeployment)
{
  Address addr = make_address(kAddress);
  Address addr2 = make_address(kAddress + 1);
  Address addr3 = make_address(kAddress + 2);

  Contract contract(ContractType::kNative);
  contract.native_contract_id() =
      static_cast<HogexecPrecompiledNativeContracts>(1);

  ASSERT_TRUE(db_.write_address_metadata(
      addr, DeployedContractHash{.hash = sha256(contract),
                                 .contract_size = 10,
                                 .contract_type = ContractType::kRv32}));
  ASSERT_TRUE(db_.write_address_balance(addr, 1000000));

  BlockHeight height = 1;
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, height,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX invoke_tx(block_tx);

  ASSERT_TRUE(invoke_tx.request_deploy_contract(
      addr2,
      DeployedContractHash{.hash = sha256(contract),
                           .contract_size = 10,
                           .contract_type = ContractType::kRv32},
      std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(
      invoke_tx.request_nnint128(make_address_balance_item_key(addr), -100000,
                                 std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(
      invoke_tx.request_nnint128(make_address_balance_item_key(addr2), 100000,
                                 std::to_underlying(StorageDeltaFlags::None)));

  DeployedContractHash deployed_hash{.hash = sha256(contract),
                                     .contract_size = 10,
                                     .contract_type = ContractType::kRv32};
  ASSERT_TRUE(invoke_tx.request_deploy_contract(
      addr3, deployed_hash, std::to_underlying(StorageDeltaFlags::None)));
  int128_t cost = cost_model_.get_deployment_cost(deployed_hash) +
                  cost_model_.get_balance_cost();
  CHECK(cost < 100000); // for the test, given the above constant
  ASSERT_TRUE(
      invoke_tx.request_nnint128(make_address_balance_item_key(addr3), -cost,
                                 std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(
      invoke_tx.request_nnint128(make_address_balance_item_key(addr3), cost,
                                 std::to_underlying(StorageDeltaFlags::None)));

  ASSERT_TRUE(invoke_tx.sync_balance_locks());
  ASSERT_TRUE(invoke_tx.commit());

  ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
  ASSERT_TRUE(block_tx.get().commit());

  auto res = db_.read_address_balance(addr3);
  ASSERT_TRUE(res);
  EXPECT_EQ(0, *res);

  // Creating the new contract should force the creation of the native-token age
  // entry for the address.
  ASSERT_TRUE(db_.read_address_average_native_token_age(addr2));
  ASSERT_TRUE(db_.read_address_average_native_token_age(addr3));
}
// NOLINTEND(bugprone-unchecked-optional-access)

TEST_F(HogDbTest, ItemChangeReplayCache)
{
  BlockHeight height = 9;
  auto rckey = make_replay_cache_item_key(make_address("abcd"));

  // Create a replay cache item wrapped in ItemChange
  ItemChange c1(ReplayCacheIt(Uniquifier(height + 1, 101)));

  // Create ItemLock with snapshot cost of 0 (no existing data)
  ItemLock lock(0);

  {
    LockContext ctx(&db_, height, rckey, &cost_model_);
    auto r = lock.try_atomic_change_lock(nullptr, &c1, ctx);
    ASSERT_TRUE(r);
    auto commit_cost = lock.commit_change(c1, ctx);
    EXPECT_EQ(cost_model_.kBaseItemCost + cost_model_.kReplayCacheCostPerEntry,
              commit_cost);
    auto changes = db_.create_changeset();
    ASSERT_TRUE(lock.stage_committed_changes(ctx, changes));
    ASSERT_TRUE(db_.apply(changes));
  }

  height++;

  // Read the replay cache metadata and data that was written in the previous
  // block
  auto meta = db_.read_address_replay_cache_meta(rckey.get_address());
  ASSERT_TRUE(meta);

  // Verify metadata
  ASSERT_EQ(1, meta->size);
  ASSERT_EQ(1, meta->heights.size());
  EXPECT_EQ(height, meta->heights[0].height);
  EXPECT_EQ(1, meta->heights[0].nonce_count);

  // Read data for height 10
  auto data_h10 =
      db_.read_address_replay_cache_data(rckey.get_address(), height);
  ASSERT_TRUE(data_h10);
  ASSERT_EQ(1, data_h10->nonces.size());
  EXPECT_EQ(101, data_h10->nonces[0]);

  // Create a new lock with the snapshot cost from the database
  auto snapshot_result =
      db_.get_charged_storage_cost_and_cache_data(rckey, &cost_model_);
  ASSERT_TRUE(snapshot_result);
  ItemLock lock2(snapshot_result->first);

  {
    LockContext ctx(&db_, height, rckey, &cost_model_);

    // height is now 10, 101 expired, and it shouldn't be possible to re-add it
    ItemChange c2(ReplayCacheIt(Uniquifier(height, 101)));
    auto r = lock2.try_atomic_change_lock(nullptr, &c2, ctx);
    ASSERT_FALSE(r);

    ItemChange c3(ReplayCacheIt(Uniquifier(height + 1, 102)));
    auto r2 = lock2.try_atomic_change_lock(nullptr, &c3, ctx);
    ASSERT_TRUE(r2);
    EXPECT_EQ(cost_model_.kReplayCacheCostPerEntry, r2.value());

    auto commit_cost = lock2.commit_change(c3, ctx);
    ASSERT_TRUE(commit_cost.has_value());
    EXPECT_EQ(cost_model_.kReplayCacheCostPerEntry, *commit_cost);
    auto changes = db_.create_changeset();
    ASSERT_TRUE(lock2.stage_committed_changes(ctx, changes));
    ASSERT_TRUE(db_.apply(changes));
  }

  // Read final metadata and data
  auto final_meta = db_.read_address_replay_cache_meta(rckey.get_address());
  ASSERT_TRUE(final_meta);

  // Verify final metadata - should have 2 total nonces across 2 heights
  ASSERT_EQ(2, final_meta->size);
  ASSERT_EQ(2, final_meta->heights.size());
  EXPECT_EQ(height, final_meta->heights[0].height);
  EXPECT_EQ(1, final_meta->heights[0].nonce_count);
  EXPECT_EQ(height + 1, final_meta->heights[1].height);
  EXPECT_EQ(1, final_meta->heights[1].nonce_count);

  // Verify data at height 10
  auto final_data_h10 =
      db_.read_address_replay_cache_data(rckey.get_address(), height);
  ASSERT_TRUE(final_data_h10);
  ASSERT_EQ(1, final_data_h10->nonces.size());
  EXPECT_EQ(101, final_data_h10->nonces[0]);

  // Verify data at height 11
  auto final_data_h11 =
      db_.read_address_replay_cache_data(rckey.get_address(), height + 1);
  ASSERT_TRUE(final_data_h11);
  ASSERT_EQ(1, final_data_h11->nonces.size());
  EXPECT_EQ(102, final_data_h11->nonces[0]);
}

TEST_F(HogDbTest, ReplayCacheMaxExpiryHeightStageAndApply)
{
  // Regression for issue #1447: stage_committed_changes must not overflow
  // when an active replay-cache height equals INT64_MAX.
  constexpr BlockHeight kMaxHeight = std::numeric_limits<BlockHeight>::max();
  BlockHeight current_height = 9;
  auto rckey = make_replay_cache_item_key(make_address("abcd"));

  ItemChange c(ReplayCacheIt(Uniquifier(kMaxHeight, 7)));
  ItemLock lock(0);

  LockContext ctx(&db_, current_height, rckey, &cost_model_);
  ASSERT_TRUE(lock.try_atomic_change_lock(nullptr, &c, ctx));
  ASSERT_TRUE(lock.commit_change(c, ctx).has_value());

  auto changes = db_.create_changeset();
  ASSERT_TRUE(lock.stage_committed_changes(ctx, changes));
  ASSERT_TRUE(db_.apply(changes));

  auto data =
      db_.read_address_replay_cache_data(rckey.get_address(), kMaxHeight);
  ASSERT_TRUE(data);
  ASSERT_EQ(1U, data->nonces.size());
  EXPECT_EQ(7U, data->nonces[0]);

  auto meta = db_.read_address_replay_cache_meta(rckey.get_address());
  ASSERT_TRUE(meta);
  EXPECT_EQ(1, meta->size);
  ASSERT_EQ(1U, meta->heights.size());
  EXPECT_EQ(kMaxHeight, meta->heights[0].height);
  EXPECT_EQ(1U, meta->heights[0].nonce_count);
}

TEST_F(HogDbTest, BalanceTransferReducesByCost)
{
  Address sender_addr = make_address(kAddress);
  Address recipient_addr = make_address(kAddress + 1);

  // Set initial balance for sender
  constexpr int128_t kInitialBalance = 100000;
  ASSERT_TRUE(db_.write_address_balance(sender_addr, kInitialBalance));

  BlockHeight height = 1;
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, height,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX invoke_tx(block_tx);

  // Transfer balance to a new address
  constexpr int128_t kTransferAmount = 50000;
  ASSERT_TRUE(
      invoke_tx.request_nnint128(make_address_balance_item_key(sender_addr),
                                 -kTransferAmount,
                                 std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(
      invoke_tx.request_nnint128(make_address_balance_item_key(recipient_addr),
                                 kTransferAmount,
                                 std::to_underlying(StorageDeltaFlags::None)));

  ASSERT_TRUE(invoke_tx.sync_balance_locks());
  ASSERT_TRUE(invoke_tx.commit());

  ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
  ASSERT_TRUE(block_tx.get().commit());

  // Read back the sender's balance
  auto sender_balance = db_.read_address_balance(sender_addr);
  ASSERT_TRUE(sender_balance);

  // The balance should be reduced by the transfer amount
  // (cost for this elt is implicit in the fact that the balance exists in the
  // db snapshot that was loaded at the start of the test)
  int128_t expected_sender_balance = kInitialBalance - kTransferAmount;
  EXPECT_EQ(expected_sender_balance, *sender_balance);

  // Verify recipient received the transfer amount
  auto recipient_balance = db_.read_address_balance(recipient_addr);
  ASSERT_TRUE(recipient_balance);
  EXPECT_EQ(kTransferAmount - cost_model_.get_balance_cost(),
            *recipient_balance);
}

// Regression test for #4095: a redundant refund must not abort when the
// balance is near INT128_MAX and add-capacity is smaller than one refund.
TEST_F(HogDbTest, DuplicateBytestringRefundNearMaxBalanceCommits)
{
  constexpr auto kNoFlags = std::to_underlying(StorageDeltaFlags::None);
  constexpr std::array<std::byte, 1> kValue{std::byte{0x42}};

  Address addr = make_address(kAddress + 77382);
  ItemKey key = make_item_key(addr, 1);
  const int128_t item_cost = cost_model_.get_bytestring_cost(kValue.size());
  // Snapshot balance leaves less positive headroom (item_cost - 1) than a
  // single redundant refund (item_cost), the condition that used to abort.
  const int128_t initial_balance =
      std::numeric_limits<int128_t>::max() - (item_cost - 1);

  ASSERT_TRUE(db_.write_address_balance(addr, initial_balance));

  BlockHeight height = 1;
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, height,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX first(block_tx);
  ASSERT_TRUE(first.request_bytes(key, std::span(kValue), kNoFlags));
  ASSERT_TRUE(first.sync_balance_locks());

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX duplicate(block_tx);
  ASSERT_TRUE(duplicate.request_bytes(key, std::span(kValue), kNoFlags));
  ASSERT_TRUE(duplicate.sync_balance_locks());

  ASSERT_TRUE(first.commit());
  // The redundant refund on the second commit must not abort; the net charge is
  // exactly one materialized bytestring cost.
  ASSERT_TRUE(duplicate.commit());

  ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
  ASSERT_TRUE(block_tx.get().commit());

  auto balance = db_.read_address_balance(addr);
  ASSERT_TRUE(balance);
  EXPECT_EQ(initial_balance - item_cost, *balance);

  auto stored = db_.read_bytes(key);
  ASSERT_TRUE(stored);
  EXPECT_TRUE(std::ranges::equal(*stored, kValue));
}

// A redundant refund must leave add-capacity for later txs (#4096). Before the
// fix the transfer below was rejected with BoundsExceeded.
TEST_F(HogDbTest, DuplicateBytestringRefundLeavesAddCapacityForLaterTransfer)
{
  constexpr auto kNoFlags = std::to_underlying(StorageDeltaFlags::None);
  constexpr std::array<std::byte, 1> kValue{std::byte{0x42}};

  Address addr = make_address(kAddress + 77383);
  Address funder_addr = make_address(kAddress + 77384);
  ItemKey key = make_item_key(addr, 1);
  const int128_t item_cost = cost_model_.get_bytestring_cost(kValue.size());

  // addr's headroom equals the transfer exactly, so one bytestring cost of
  // capacity taken by the refund is enough to break it.
  const int128_t transfer = 8 * item_cost;
  const int128_t initial_balance =
      std::numeric_limits<int128_t>::max() - transfer;

  ASSERT_TRUE(db_.write_address_balance(addr, initial_balance));
  ASSERT_TRUE(db_.write_address_balance(funder_addr, transfer));

  BlockHeight height = 1;
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, height,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  // Two same-value writers of a previously absent row: each reserves the full
  // bytestring cost, the first materializes it, the second is refunded.
  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX first(block_tx);
  ASSERT_TRUE(first.request_bytes(key, std::span(kValue), kNoFlags));
  ASSERT_TRUE(first.sync_balance_locks());

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX duplicate(block_tx);
  ASSERT_TRUE(duplicate.request_bytes(key, std::span(kValue), kNoFlags));
  ASSERT_TRUE(duplicate.sync_balance_locks());

  ASSERT_TRUE(first.commit());
  ASSERT_TRUE(duplicate.commit());

  // A later tx in the same block credits addr with its whole remaining
  // headroom, against the balance lock the refund above already finalized.
  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX transfer_tx(block_tx);
  ASSERT_TRUE(
      transfer_tx.request_nnint128(make_address_balance_item_key(funder_addr),
                                   -transfer, kNoFlags));
  ASSERT_TRUE(transfer_tx.request_nnint128(make_address_balance_item_key(addr),
                                           transfer, kNoFlags));
  ASSERT_TRUE(transfer_tx.sync_balance_locks())
      << "the refund stranded add-capacity on the recipient's balance lock";
  ASSERT_TRUE(transfer_tx.commit());

  ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
  ASSERT_TRUE(block_tx.get().commit());

  // Charged for exactly one materialized row, and credited the full transfer.
  auto balance = db_.read_address_balance(addr);
  ASSERT_TRUE(balance);
  EXPECT_EQ(initial_balance - item_cost + transfer, *balance);

  auto funder_balance = db_.read_address_balance(funder_addr);
  ASSERT_TRUE(funder_balance);
  EXPECT_EQ(0, *funder_balance);

  auto stored = db_.read_bytes(key);
  ASSERT_TRUE(stored);
  EXPECT_TRUE(std::ranges::equal(*stored, kValue));
}

// A storage refund is not a reservation (#4095), also when it is the first
// change to commit on the owner's balance lock. Such a lock can already carry
// what other transactions reserved (#3014), and a push that is granted its
// credit and refused its debit holds the credit until the push is rolled back.
//
// The owner holds all of an INT128_MAX supply except the price of the item it
// stores and what the payer holds. Two transactions each send the owner
// everything the payer has. The first is granted both legs. The second is
// granted the credit and refused the debit, and here it has not rolled back
// yet. Their credits leave no room on the owner's balance lock for the price
// of the item, which a third transaction deletes and commits.
TEST_F(HogDbTest, StorageRefundIgnoresCreditsReservedOnAnUncommittedBalanceLock)
{
  constexpr auto kNoFlags = std::to_underlying(StorageDeltaFlags::None);
  constexpr std::array<std::byte, 40> kValue{};
  constexpr int128_t kSupply = std::numeric_limits<int128_t>::max();

  Address owner = make_address(kAddress + 3014001);
  Address payer = make_address(kAddress + 3014002);
  ItemKey key = make_item_key(owner, 1);
  const int128_t item_cost = cost_model_.get_bytestring_cost(kValue.size());
  // No more than the item's price, so that both credits fit under INT128_MAX.
  const int128_t payer_balance = item_cost;
  const int128_t owner_balance = kSupply - item_cost - payer_balance;

  // Block 1: the owner stores the item and pays for it.
  ASSERT_TRUE(db_.write_address_balance(owner, item_cost));
  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &itx) {
    ASSERT_TRUE(itx.request_bytes(key, std::span(kValue), kNoFlags));
  });
  ASSERT_FALSE(HasFatalFailure());
  ASSERT_TRUE(db_.write_address_balance(owner, owner_balance));
  ASSERT_TRUE(db_.write_address_balance(payer, payer_balance));
  const StorageLongHash parent_hash = db_.compute_full_db_hash();

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 2,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  auto send_all_to_owner = [&](InvokeTX &itx) {
    ASSERT_TRUE(itx.request_nnint128(make_address_balance_item_key(payer),
                                     -payer_balance, kNoFlags));
    ASSERT_TRUE(itx.request_nnint128(make_address_balance_item_key(owner),
                                     payer_balance, kNoFlags));
  };

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX granted(block_tx);
  send_all_to_owner(granted);
  ASSERT_FALSE(HasFatalFailure());
  ASSERT_TRUE(granted.sync_balance_locks());

  // As HogDbExecutorRpc::try_push_new_subtransaction pushes it: every balance
  // is requested (the handler stops at the first refusal outside debug
  // proposal builds, so there it depends on which address comes first), and
  // the refused push is rolled back before the handler returns.
  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX refused(block_tx);
  const int depth = refused.create_savepoint();
  send_all_to_owner(refused);
  ASSERT_FALSE(HasFatalFailure());
  std::vector<InvokeTX::BalanceConflict> conflicts;
  ASSERT_FALSE(refused.sync_balance_locks(nullptr, &conflicts));
  ASSERT_EQ(conflicts.size(), 1U);
  EXPECT_TRUE(conflicts[0].addr == payer.get_raw());
  EXPECT_EQ(conflicts[0].reason, DbConflictCode::InsufficientFunds);

  // Between that refusal and the rollback, another transaction commits the
  // deletion of the owner's item. It reserved nothing for the key, so it holds
  // no lock on the owner's balance, and no transaction has committed on that
  // lock.
  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX deleting(block_tx);
  ASSERT_TRUE(deleting.request_deletion(key, kNoFlags));
  ASSERT_TRUE(deleting.sync_balance_locks());
  ASSERT_TRUE(deleting.commit())
      << "the refund for the deleted item was not credited";

  refused.rollback_to_savepoint(depth - 1);
  refused.abort();
  ASSERT_TRUE(granted.commit());

  auto closed = block_tx.get().close(parent_hash);
  ASSERT_TRUE(closed.has_value());
  ASSERT_TRUE(block_tx.get().commit());
  EXPECT_EQ(*closed, db_.compute_full_db_hash());

  // The owner has the transfer and the price of the item it no longer stores.
  auto owner_after = db_.read_address_balance(owner);
  ASSERT_TRUE(owner_after);
  EXPECT_EQ(*owner_after, kSupply);
  auto payer_after = db_.read_address_balance(payer);
  ASSERT_TRUE(payer_after);
  EXPECT_EQ(*payer_after, 0);
  auto stored = db_.read_bytes(key);
  ASSERT_FALSE(stored);
  EXPECT_EQ(stored.error().code(), HogDbCode::kNotFound);
}

// Refunds to the owner race transfers to it for the first commit on the
// owner's balance lock. A transfer that reserved on the lock before that
// commit goes on to commit, or gives its reservation back. Whatever the order,
// the owner ends each block with the refunds and the transfers that committed.
TEST_F(HogDbTest, StorageRefundsRacingTransfersOnOneBalanceAddUp)
{
  constexpr auto kNoFlags = std::to_underlying(StorageDeltaFlags::None);
  constexpr std::array<std::byte, 1> kValue{std::byte{0x5a}};
  constexpr size_t kBlocks = 40;
  constexpr size_t kRefunders = 2;
  constexpr size_t kSenders = 2;
  constexpr size_t kTransfersPerSender = 6;
  // A sender commits every other transfer and gives the reservations of the
  // rest back. The senders differ in which they start with, so that of the
  // first reservations on the owner's lock one commits and one is given back.
  static_assert(kTransfersPerSender % 2 == 0);
  constexpr size_t kCommittedPerSender = kTransfersPerSender / 2;
  constexpr int128_t kAmount = 3;
  constexpr int128_t kPayerBalance = 1'000'000;

  Address owner = make_address(kAddress + 3014010);
  const int128_t item_cost = cost_model_.get_bytestring_cost(kValue.size());
  auto item_key = [&](size_t block, size_t refunder) {
    return make_item_key(owner, 1 + (block * kRefunders) + refunder);
  };
  auto payer = [](size_t sender) {
    return make_address(kAddress + 3014020 + sender);
  };

  // Block 1: the owner stores one item for every refund.
  ASSERT_TRUE(db_.write_address_balance(
      owner, static_cast<int128_t>(2 * kBlocks * kRefunders) * item_cost));
  for (size_t sender = 0; sender < kSenders; ++sender) {
    ASSERT_TRUE(db_.write_address_balance(payer(sender), kPayerBalance));
  }
  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &itx) {
    for (size_t block = 0; block < kBlocks; ++block) {
      for (size_t refunder = 0; refunder < kRefunders; ++refunder) {
        ASSERT_TRUE(itx.request_bytes(item_key(block, refunder),
                                      std::span(kValue), kNoFlags));
      }
    }
  });
  ASSERT_FALSE(HasFatalFailure());
  auto owner_balance = db_.read_address_balance(owner);
  ASSERT_TRUE(owner_balance);
  int128_t expected = *owner_balance;

  for (size_t block = 0; block < kBlocks; ++block) {
    const StorageLongHash parent_hash = db_.compute_full_db_hash();
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, block + 2,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));

    std::latch start{1};
    std::atomic<size_t> failures{0};
    std::atomic<size_t> committed_transfers{0};
    std::vector<std::thread> threads;
    threads.reserve(kRefunders + kSenders);
    for (size_t refunder = 0; refunder < kRefunders; ++refunder) {
      threads.emplace_back([&, refunder] {
        start.wait();
        if (!block_tx.try_acquire_reference()) {
          ++failures;
          return;
        }
        InvokeTX itx(block_tx);
        if (!itx.request_deletion(item_key(block, refunder), kNoFlags) ||
            !itx.sync_balance_locks() || !itx.commit()) {
          ++failures;
        }
      });
    }
    for (size_t sender = 0; sender < kSenders; ++sender) {
      threads.emplace_back([&, sender] {
        const ItemKey payer_key = make_address_balance_item_key(payer(sender));
        const ItemKey owner_key = make_address_balance_item_key(owner);
        start.wait();
        for (size_t i = 0; i < kTransfersPerSender; ++i) {
          if (!block_tx.try_acquire_reference()) {
            ++failures;
            return;
          }
          InvokeTX itx(block_tx);
          if (!itx.request_nnint128(payer_key, -kAmount, kNoFlags) ||
              !itx.request_nnint128(owner_key, kAmount, kNoFlags) ||
              !itx.sync_balance_locks()) {
            ++failures;
            itx.abort();
            continue;
          }
          if ((i + sender) % 2 == 0) {
            itx.abort();
          }
          else if (itx.commit()) {
            ++committed_transfers;
          }
          else {
            ++failures;
          }
        }
      });
    }
    start.count_down();
    for (auto &thread : threads) {
      thread.join();
    }
    ASSERT_EQ(failures.load(), 0U) << "block " << block;
    ASSERT_EQ(committed_transfers.load(), kSenders * kCommittedPerSender);

    auto closed = block_tx.get().close(parent_hash);
    ASSERT_TRUE(closed.has_value()) << "block " << block;
    ASSERT_TRUE(block_tx.get().commit());
    ASSERT_EQ(*closed, db_.compute_full_db_hash()) << "block " << block;

    expected += (static_cast<int128_t>(kRefunders) * item_cost) +
                (static_cast<int128_t>(committed_transfers.load()) * kAmount);
    owner_balance = db_.read_address_balance(owner);
    ASSERT_TRUE(owner_balance);
    ASSERT_EQ(*owner_balance, expected) << "block " << block;
  }

  for (size_t sender = 0; sender < kSenders; ++sender) {
    auto payer_balance = db_.read_address_balance(payer(sender));
    ASSERT_TRUE(payer_balance);
    const int128_t sent =
        static_cast<int128_t>(kBlocks * kCommittedPerSender) * kAmount;
    EXPECT_EQ(*payer_balance, kPayerBalance - sent);
  }
}

TEST_F(HogDbTest, NewBalanceNativeTokenAgeIsAllZeroes)
{
  Address sender_addr = make_address(kAddress);
  Address recipient_addr = make_address(kAddress + 1);

  constexpr int128_t kInitialBalance = 100000;
  ASSERT_TRUE(db_.write_address_balance(sender_addr, kInitialBalance));

  constexpr BlockHeight kBlockHeight = 42;
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, kBlockHeight,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX invoke_tx(block_tx);

  constexpr int128_t kTransferAmount = 50000;
  ASSERT_TRUE(
      invoke_tx.request_nnint128(make_address_balance_item_key(sender_addr),
                                 -kTransferAmount,
                                 std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(
      invoke_tx.request_nnint128(make_address_balance_item_key(recipient_addr),
                                 kTransferAmount,
                                 std::to_underlying(StorageDeltaFlags::None)));

  ASSERT_TRUE(invoke_tx.sync_balance_locks());
  ASSERT_TRUE(invoke_tx.commit());

  ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
  ASSERT_TRUE(block_tx.get().commit());

  auto age = db_.read_address_average_native_token_age(recipient_addr);
  ASSERT_TRUE(age);

  EXPECT_EQ(from_xdr(age->num_native_tokens[kNativeTokenAgeGroupToSchedule]),
            0U);
  EXPECT_EQ(age->average_ages[kNativeTokenAgeGroupToSchedule], 0UL);
  EXPECT_EQ(from_xdr(
                age->num_native_tokens[kNativeTokenAgeGroupAlreadyScheduled]),
            0U);
  EXPECT_EQ(age->average_ages[kNativeTokenAgeGroupAlreadyScheduled], 0UL);
  EXPECT_EQ(from_xdr(age->num_native_tokens[kNativeTokenAgeGroupReceived]), 0U);
  EXPECT_EQ(age->average_ages[kNativeTokenAgeGroupReceived], 0UL);
}

TEST_F(HogDbTest, NewDeploymentLockStagesNoNativeTokenAge)
{
  // The native-token age row belongs to BalanceLock, which creates it with the
  // address's first balance. A merge once left NewDeploymentLock writing it
  // too, staging a second, all-zero put to the same key that raced the
  // BalanceLock one in apply() (#1282).
  Address addr = make_address(kAddress);
  ItemKey item_key = make_address_metadata_item_key(addr);
  LockContext ctx(&db_, BlockHeight{1}, item_key, &cost_model_);
  NewDeploymentLock lock(
      DeployedContractHash{.hash = sha256(Contract(ContractType::kNative)),
                           .contract_size = 10,
                           .contract_type = ContractType::kRv32});

  auto changes = db_.create_changeset();
  ASSERT_TRUE(lock.stage_committed_changes(ctx, changes));
  ASSERT_TRUE(db_.apply(changes));

  EXPECT_TRUE(db_.read_address_metadata(addr));
  auto age = db_.read_address_average_native_token_age(addr);
  ASSERT_FALSE(age);
  EXPECT_EQ(age.error(), HogDbCode::kNotFound);
}

// The height of the committed tip a reconciliation test recovers at. Every
// age the tests persist is at or before it, as on a real chain.
constexpr BlockHeight kRecoveredHeight = 51;

TEST_F(HogDbTest,
       StartupNativeTokenAgeReconciliationCreditsDeficitAsReceivedAtTip)
{
  Address account = make_address(kAddress);
  ASSERT_TRUE(db_.write_address_balance(account, 15));
  ASSERT_TRUE(db_.write_address_average_native_token_age(
      make_native_token_age(account, /*to_schedule=*/4,
                            /*already_scheduled=*/3,
                            /*received=*/2,
                            /*to_schedule_age=*/10,
                            /*already_scheduled_age=*/20,
                            /*received_age=*/30)));

  ASSERT_TRUE(reconcile_startup_native_token_ages(db_, kRecoveredHeight));

  // The 6 missing tokens join the received group as if they arrived at the
  // recovered height: (2 * 30 + 6 * 51) / 8 = 45.75, rounded up to 46 as the
  // scheduler rounds. The other groups are untouched.
  HogDbStatus<NativeTokenAge> age =
      db_.read_address_average_native_token_age(account);
  ASSERT_TRUE(age);
  EXPECT_EQ(from_xdr(age->num_native_tokens[kNativeTokenAgeGroupToSchedule]),
            4U);
  EXPECT_EQ(from_xdr(
                age->num_native_tokens[kNativeTokenAgeGroupAlreadyScheduled]),
            3U);
  EXPECT_EQ(from_xdr(age->num_native_tokens[kNativeTokenAgeGroupReceived]), 8U);
  EXPECT_EQ(age->average_ages[kNativeTokenAgeGroupToSchedule], 10);
  EXPECT_EQ(age->average_ages[kNativeTokenAgeGroupAlreadyScheduled], 20);
  EXPECT_EQ(age->average_ages[kNativeTokenAgeGroupReceived], 46);
}

// A newly funded account recovering an all-zero row must not inherit the
// genesis to-schedule age.
TEST_F(HogDbTest,
       StartupNativeTokenAgeReconciliationGivesNewlyFundedAccountTipAge)
{
  Address account = make_address(kAddress);
  ASSERT_TRUE(db_.write_address_balance(account, 100));
  ASSERT_TRUE(db_.write_address_average_native_token_age(
      make_native_token_age(account, /*to_schedule=*/0,
                            /*already_scheduled=*/0,
                            /*received=*/0,
                            /*to_schedule_age=*/0,
                            /*already_scheduled_age=*/0,
                            /*received_age=*/0)));

  ASSERT_TRUE(reconcile_startup_native_token_ages(db_, kRecoveredHeight));

  HogDbStatus<NativeTokenAge> age =
      db_.read_address_average_native_token_age(account);
  ASSERT_TRUE(age);
  EXPECT_EQ(from_xdr(age->num_native_tokens[kNativeTokenAgeGroupToSchedule]),
            0U);
  EXPECT_EQ(from_xdr(
                age->num_native_tokens[kNativeTokenAgeGroupAlreadyScheduled]),
            0U);
  EXPECT_EQ(from_xdr(age->num_native_tokens[kNativeTokenAgeGroupReceived]),
            100U);
  EXPECT_EQ(age->average_ages[kNativeTokenAgeGroupReceived], kRecoveredHeight);
}

TEST_F(HogDbTest,
       StartupNativeTokenAgeReconciliationBlendsHugeReceivedGroupExactly)
{
  // 2^125 received tokens at age 1024 weigh 2^135, past uint128_t, yet the
  // blend with 2^125 missing tokens at the recovered height stays exact.
  constexpr uint128_t kReceived = uint128_t{1} << 125;
  constexpr BlockHeight kTip = kRecoveredHeight + 2000;
  Address account = make_address(kAddress);
  ASSERT_TRUE(
      db_.write_address_balance(account, static_cast<int128_t>(2 * kReceived)));
  ASSERT_TRUE(db_.write_address_average_native_token_age(
      make_native_token_age(account, /*to_schedule=*/0,
                            /*already_scheduled=*/0,
                            /*received=*/kReceived,
                            /*to_schedule_age=*/0,
                            /*already_scheduled_age=*/0,
                            /*received_age=*/1024)));

  ASSERT_TRUE(reconcile_startup_native_token_ages(db_, kTip));

  // Equal halves at 1024 and 2051 average to 1537.5, rounded up.
  HogDbStatus<NativeTokenAge> age =
      db_.read_address_average_native_token_age(account);
  ASSERT_TRUE(age);
  EXPECT_EQ(from_xdr(age->num_native_tokens[kNativeTokenAgeGroupReceived]),
            2 * kReceived);
  EXPECT_EQ(age->average_ages[kNativeTokenAgeGroupReceived], 1538);
}

TEST_F(HogDbTest,
       StartupNativeTokenAgeReconciliationDrainsReceivedBeforeOtherGroups)
{
  Address account = make_address(kAddress);
  ASSERT_TRUE(db_.write_address_balance(account, 6));
  ASSERT_TRUE(db_.write_address_average_native_token_age(
      make_native_token_age(account, /*to_schedule=*/4,
                            /*already_scheduled=*/3,
                            /*received=*/5,
                            /*to_schedule_age=*/10,
                            /*already_scheduled_age=*/20,
                            /*received_age=*/30)));

  ASSERT_TRUE(reconcile_startup_native_token_ages(db_, kRecoveredHeight));

  HogDbStatus<NativeTokenAge> age =
      db_.read_address_average_native_token_age(account);
  ASSERT_TRUE(age);
  EXPECT_EQ(from_xdr(age->num_native_tokens[kNativeTokenAgeGroupReceived]), 0U);
  EXPECT_EQ(from_xdr(
                age->num_native_tokens[kNativeTokenAgeGroupAlreadyScheduled]),
            2U);
  EXPECT_EQ(from_xdr(age->num_native_tokens[kNativeTokenAgeGroupToSchedule]),
            4U);
  EXPECT_EQ(age->average_ages[kNativeTokenAgeGroupToSchedule], 10);
  EXPECT_EQ(age->average_ages[kNativeTokenAgeGroupAlreadyScheduled], 20);
  EXPECT_EQ(age->average_ages[kNativeTokenAgeGroupReceived], 30);
}

TEST_F(HogDbTest,
       StartupNativeTokenAgeReconciliationDrainsAllGroupsSequentially)
{
  Address account = make_address(kAddress);
  ASSERT_TRUE(db_.write_address_balance(account, 1));
  ASSERT_TRUE(db_.write_address_average_native_token_age(
      make_native_token_age(account, /*to_schedule=*/4,
                            /*already_scheduled=*/3,
                            /*received=*/2,
                            /*to_schedule_age=*/10,
                            /*already_scheduled_age=*/20,
                            /*received_age=*/30)));

  ASSERT_TRUE(reconcile_startup_native_token_ages(db_, kRecoveredHeight));

  HogDbStatus<NativeTokenAge> age =
      db_.read_address_average_native_token_age(account);
  ASSERT_TRUE(age);
  EXPECT_EQ(from_xdr(age->num_native_tokens[kNativeTokenAgeGroupReceived]), 0U);
  EXPECT_EQ(from_xdr(
                age->num_native_tokens[kNativeTokenAgeGroupAlreadyScheduled]),
            0U);
  EXPECT_EQ(from_xdr(age->num_native_tokens[kNativeTokenAgeGroupToSchedule]),
            1U);
  EXPECT_EQ(age->average_ages[kNativeTokenAgeGroupToSchedule], 10);
  EXPECT_EQ(age->average_ages[kNativeTokenAgeGroupAlreadyScheduled], 20);
  EXPECT_EQ(age->average_ages[kNativeTokenAgeGroupReceived], 30);
}

TEST_F(
    HogDbTest,
    StartupNativeTokenAgeReconciliationFailsWhenBalanceRowLacksNativeTokenAge)
{
  Address account = make_address(kAddress);
  ASSERT_TRUE(db_.write_address_balance(account, 10));

  HogDbStatus<void> status =
      reconcile_startup_native_token_ages(db_, kRecoveredHeight);
  ASSERT_FALSE(status.has_value());
  EXPECT_EQ(status.error(), HogDbCode::kNotFound);
}

TEST_F(
    HogDbTest,
    StartupNativeTokenAgeReconciliationFailsWhenNativeTokenAgeRowLacksBalance)
{
  Address account = make_address(kAddress);
  ASSERT_TRUE(db_.write_address_average_native_token_age(
      make_native_token_age(account, /*to_schedule=*/4,
                            /*already_scheduled=*/3,
                            /*received=*/2,
                            /*to_schedule_age=*/10,
                            /*already_scheduled_age=*/20,
                            /*received_age=*/30)));

  HogDbStatus<void> status =
      reconcile_startup_native_token_ages(db_, kRecoveredHeight);
  ASSERT_FALSE(status.has_value());
  EXPECT_EQ(status.error(), HogDbCode::kNotFound);
}

TEST_F(HogDbTest, StartupNativeTokenAgeReconciliationFailsWhenBalanceIsNegative)
{
  Address account = make_address(kAddress);
  ASSERT_TRUE(db_.write_address_balance(account, -1));
  ASSERT_TRUE(db_.write_address_average_native_token_age(
      make_native_token_age(account, /*to_schedule=*/0,
                            /*already_scheduled=*/0,
                            /*received=*/0,
                            /*to_schedule_age=*/10,
                            /*already_scheduled_age=*/20,
                            /*received_age=*/30)));

  HogDbStatus<void> status =
      reconcile_startup_native_token_ages(db_, kRecoveredHeight);
  ASSERT_FALSE(status.has_value());
  EXPECT_EQ(status.error(), HogDbCode::kInternal);
}

TEST_F(HogDbTest,
       StartupNativeTokenAgeReconciliationFailsWhenGroupCountsOverflow)
{
  constexpr uint128_t kMax = std::numeric_limits<uint128_t>::max();
  Address account = make_address(kAddress);
  ASSERT_TRUE(db_.write_address_balance(account, 10));

  // kMax + 10 + 1 wraps to exactly 10, the persisted balance. An unchecked
  // sum therefore reports this row as already reconciled and leaves it in
  // place, and the corruption only surfaces later in the mempool scheduler.
  ASSERT_TRUE(db_.write_address_average_native_token_age(
      make_native_token_age(account, /*to_schedule=*/kMax,
                            /*already_scheduled=*/10,
                            /*received=*/1,
                            /*to_schedule_age=*/10,
                            /*already_scheduled_age=*/20,
                            /*received_age=*/30)));

  HogDbStatus<void> status =
      reconcile_startup_native_token_ages(db_, kRecoveredHeight);
  ASSERT_FALSE(status.has_value());
  EXPECT_EQ(status.error(), HogDbCode::kInternal);
}

TEST_F(HogDbTest,
       StartupNativeTokenAgeReconciliationFailsWhenAverageAgeIsNegative)
{
  Address account = make_address(kAddress);
  ASSERT_TRUE(db_.write_address_balance(account, 10));

  // Counts sum to the balance, so an average-age-agnostic reconciliation would
  // report this row as already reconciled and leave the negative average in
  // place. The scheduler then orders this account ahead of every valid
  // nonnegative age via its ascending ready-account key.
  ASSERT_TRUE(db_.write_address_average_native_token_age(
      make_native_token_age(account, /*to_schedule=*/5,
                            /*already_scheduled=*/3,
                            /*received=*/2,
                            /*to_schedule_age=*/-1,
                            /*already_scheduled_age=*/20,
                            /*received_age=*/30)));

  HogDbStatus<void> status =
      reconcile_startup_native_token_ages(db_, kRecoveredHeight);
  ASSERT_FALSE(status.has_value());
  EXPECT_EQ(status.error(), HogDbCode::kInternal);
}

TEST_F(HogDbTest, NativeTokenAgeValueOmitsAddressAndReconstructsFromKey)
{
  const Address key_addr = make_address(kAddress);
  const auto key = make_address_key(key_addr, Prefix::kNativeTokenAge);
  constexpr size_t kValueSize =
      x23::detail::size_of_fixed<NativeTokenAge>() - kAddressSize;

  // A write drops the address: the persisted value is exactly kAddressSize
  // bytes shorter than the full struct encoding.
  ASSERT_TRUE(db_.write_address_average_native_token_age(
      make_native_token_age(key_addr, /*to_schedule=*/9,
                            /*already_scheduled=*/0,
                            /*received=*/0, /*to_schedule_age=*/3,
                            /*already_scheduled_age=*/0, /*received_age=*/0)));
  HogDbStatus<size_t> stored_size =
      db_.get_ramdb().get_size(std::as_bytes(std::span(key)));
  ASSERT_TRUE(stored_size);
  EXPECT_EQ(*stored_size, kValueSize);

  // The read reconstructs the address from the key. Craft an address-less value
  // (a full NativeTokenAge encoding minus its leading address bytes) whose
  // stripped-off address differs from the key, and confirm the read reports
  // key_addr -- the drift that crashed the scheduler in issue #3812 is now
  // impossible.
  const auto encoded = x23::serialize(
      make_native_token_age(make_address(kAddress + 1), /*to_schedule=*/5,
                            /*already_scheduled=*/0, /*received=*/0,
                            /*to_schedule_age=*/7,
                            /*already_scheduled_age=*/0,
                            /*received_age=*/0));
  ASSERT_TRUE(db_.get_ramdb().put(
      std::as_bytes(std::span(key)), 0,
      std::as_bytes(std::span(encoded)).subspan(kAddressSize)));

  HogDbStatus<NativeTokenAge> age =
      db_.read_address_average_native_token_age(key_addr);
  ASSERT_TRUE(age);
  EXPECT_EQ(Address(age->address), key_addr);
  EXPECT_EQ(from_xdr(age->num_native_tokens[kNativeTokenAgeGroupToSchedule]),
            5U);
}

TEST_F(HogDbTest, NativeTokenAgeReadRejectsUnexpectedValueSize)
{
  const Address key_addr = make_address(kAddress);
  const auto key = make_address_key(key_addr, Prefix::kNativeTokenAge);

  // Only the address-less layout is accepted; there is no backward
  // compatibility with the legacy full-struct encoding. A junk size and the
  // legacy full-struct size are both corruption.
  const std::array<std::byte, 7> junk{};
  ASSERT_TRUE(db_.get_ramdb().put(std::as_bytes(std::span(key)), 0, junk));
  {
    HogDbStatus<NativeTokenAge> age =
        db_.read_address_average_native_token_age(key_addr);
    ASSERT_FALSE(age);
    EXPECT_EQ(age.error(), HogDbCode::kCorruption);
  }

  const auto legacy = x23::serialize(
      make_native_token_age(key_addr, /*to_schedule=*/1,
                            /*already_scheduled=*/0,
                            /*received=*/0, /*to_schedule_age=*/1,
                            /*already_scheduled_age=*/0, /*received_age=*/0));
  ASSERT_TRUE(db_.get_ramdb().put(std::as_bytes(std::span(key)), 0,
                                  std::as_bytes(std::span(legacy))));
  {
    HogDbStatus<NativeTokenAge> age =
        db_.read_address_average_native_token_age(key_addr);
    ASSERT_FALSE(age);
    EXPECT_EQ(age.error(), HogDbCode::kCorruption);
  }
}

TEST_F(HogDbTest, TwoTransfersToSameAddressCostOnce)
{
  Address sender_addr = make_address(kAddress);
  Address recipient_addr = make_address(kAddress + 1);

  // Set initial balance for sender
  constexpr int128_t kInitialBalance = 200000;
  constexpr static int128_t kFirstTransferAmount = 50000;
  constexpr static int128_t kSecondTransferAmount = 30000;

  ASSERT_TRUE(db_.write_address_balance(sender_addr, kInitialBalance));

  BlockHeight height = 1;
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, height,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  {
    // First InvokeTX: transfer to recipient (new address, cost applies)
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx1(block_tx);

    ASSERT_TRUE(invoke_tx1.request_nnint128(
        make_address_balance_item_key(sender_addr), -kFirstTransferAmount,
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx1.request_nnint128(
        make_address_balance_item_key(recipient_addr), kFirstTransferAmount,
        std::to_underlying(StorageDeltaFlags::None)));

    ASSERT_TRUE(invoke_tx1.sync_balance_locks());
    ASSERT_TRUE(invoke_tx1.commit());
  }

  {
    // Second InvokeTX: transfer to same recipient (existing address, no cost)
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx2(block_tx);

    ASSERT_TRUE(invoke_tx2.request_nnint128(
        make_address_balance_item_key(sender_addr), -kSecondTransferAmount,
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx2.request_nnint128(
        make_address_balance_item_key(recipient_addr), kSecondTransferAmount,
        std::to_underlying(StorageDeltaFlags::None)));

    ASSERT_TRUE(invoke_tx2.sync_balance_locks());
    ASSERT_TRUE(invoke_tx2.commit());
  }

  // Commit the block transaction
  ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
  ASSERT_TRUE(block_tx.get().commit());

  // Verify sender's balance
  auto sender_balance = db_.read_address_balance(sender_addr);
  ASSERT_TRUE(sender_balance);
  int128_t expected_sender_balance =
      kInitialBalance - kFirstTransferAmount - kSecondTransferAmount;
  EXPECT_EQ(expected_sender_balance, *sender_balance);

  // Verify recipient's final balance: sum of both transfers minus cost only
  // once
  auto recipient_balance = db_.read_address_balance(recipient_addr);
  ASSERT_TRUE(recipient_balance);
  int128_t expected_recipient_balance = kFirstTransferAmount +
                                        kSecondTransferAmount -
                                        cost_model_.get_balance_cost();
  EXPECT_EQ(expected_recipient_balance, *recipient_balance);
}

TEST_F(HogDbTest, DbHashDeltaAuthLockMatchesFullStateHash)
{
  Address addr = make_address(kAddress + 15);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    AuthDataChangeArgs args{};
    args.new_required_weight = Weight{0};
    ASSERT_TRUE(invoke_tx.request_auth_data(
        addr, args, std::to_underlying(StorageDeltaFlags::None)));
  });
}

// A written threshold, zero included, replaces the new-row default (#3069).
TEST_F(HogDbTest, NewAuthRowTakesDefaultRequiredWeightUnlessWritten)
{
  Address defaulted = make_address(kAddress + 16);
  Address explicit_zero = make_address(kAddress + 17);
  ASSERT_TRUE(db_.write_address_balance(defaulted, 10'000'000));
  ASSERT_TRUE(db_.write_address_balance(explicit_zero, 10'000'000));

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    AuthDataChangeArgs key_only{};
    key_only.auth_data_change_signers.push_back(make_key_registration(0, 0x11));
    ASSERT_TRUE(invoke_tx.request_auth_data(
        defaulted, key_only, std::to_underlying(StorageDeltaFlags::None)));

    AuthDataChangeArgs key_and_zero{};
    key_and_zero.auth_data_change_signers.push_back(
        make_key_registration(0, 0x12));
    key_and_zero.new_required_weight = Weight{0};
    ASSERT_TRUE(invoke_tx.request_auth_data(explicit_zero, key_and_zero,
                                            std::to_underlying(
                                                StorageDeltaFlags::None)));
  });

  auto defaulted_row = db_.read_address_auth_data(defaulted);
  ASSERT_TRUE(defaulted_row.has_value());
  EXPECT_TRUE(defaulted_row->public_keys[0]);
  EXPECT_EQ(defaulted_row->required_weight,
            Weight{kDefaultNewAddressRequiredWeight});

  auto zero_row = db_.read_address_auth_data(explicit_zero);
  ASSERT_TRUE(zero_row.has_value());
  EXPECT_TRUE(zero_row->public_keys[0]);
  EXPECT_EQ(zero_row->required_weight, Weight{0});
}

// Removing a key from an address with no auth row has nothing to write: no row
// is created and no storage is charged (issue #3069).
TEST_F(HogDbTest, KeyRemovalOnMissingAuthRowWritesNothing)
{
  Address addr = make_address(kAddress + 18);
  constexpr int128_t kBalance = 10'000'000;
  ASSERT_TRUE(db_.write_address_balance(addr, kBalance));

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    AuthDataChangeArgs removal{};
    removal.auth_data_change_signers.push_back(
        AuthDataChangeSigner{.public_key_id = 0, .public_key = {}});
    ASSERT_TRUE(invoke_tx.request_auth_data(
        addr, removal, std::to_underlying(StorageDeltaFlags::None)));
  });

  auto row = db_.read_address_auth_data(addr);
  ASSERT_FALSE(row.has_value());
  EXPECT_EQ(row.error(), HogDbCode::kNotFound);

  auto balance = db_.read_address_balance(addr);
  ASSERT_TRUE(balance.has_value());
  EXPECT_EQ(*balance, kBalance);
}

// A removal that replaces this transaction's own registration on an address
// with no auth row leaves nothing to write: no row and no storage charge.
TEST_F(HogDbTest, KeyRegistrationThenRemovalOnMissingAuthRowWritesNothing)
{
  Address addr = make_address(kAddress + 19);
  constexpr int128_t kBalance = 10'000'000;
  ASSERT_TRUE(db_.write_address_balance(addr, kBalance));

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    AuthDataChangeArgs registration{};
    registration.auth_data_change_signers.push_back(
        make_key_registration(0, 0x13));
    ASSERT_TRUE(invoke_tx.request_auth_data(
        addr, registration, std::to_underlying(StorageDeltaFlags::None)));

    AuthDataChangeArgs removal{};
    removal.auth_data_change_signers.push_back(
        AuthDataChangeSigner{.public_key_id = 0, .public_key = {}});
    ASSERT_TRUE(invoke_tx.request_auth_data(
        addr, removal, std::to_underlying(StorageDeltaFlags::None)));
  });

  auto row = db_.read_address_auth_data(addr);
  ASSERT_FALSE(row.has_value());
  EXPECT_EQ(row.error(), HogDbCode::kNotFound);

  auto balance = db_.read_address_balance(addr);
  ASSERT_TRUE(balance.has_value());
  EXPECT_EQ(*balance, kBalance);
}

// The ExclusiveLock flag prices a removal on a missing row the same way: it
// reserves nothing, so an address with no balance can still commit it.
TEST_F(HogDbTest, ExclusiveKeyRemovalOnMissingAuthRowReservesNothing)
{
  Address addr = make_address(kAddress + 25);

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    AuthDataChangeArgs removal{};
    removal.auth_data_change_signers.push_back(
        AuthDataChangeSigner{.public_key_id = 0, .public_key = {}});
    ASSERT_TRUE(invoke_tx.request_auth_data(
        addr, removal, std::to_underlying(StorageDeltaFlags::ExclusiveLock)));
  });

  auto row = db_.read_address_auth_data(addr);
  ASSERT_FALSE(row.has_value());
  EXPECT_EQ(row.error(), HogDbCode::kNotFound);
}

TEST_F(HogDbTest, DbHashDeltaBalanceLockMatchesFullStateHash)
{
  Address addr = make_address(kAddress + 10);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000));

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_nnint128(make_address_balance_item_key(addr),
                                           123,
                                           std::to_underlying(
                                               StorageDeltaFlags::None)));
  });
}

TEST_F(HogDbTest, DbHashDeltaNNInt128LockMatchesFullStateHash)
{
  Address contract_addr = make_address(kAddress + 11);
  setup_contract_address(contract_addr);
  ItemKey key = make_item_key(contract_addr, 1);

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_nnint128(
        key, 321, std::to_underlying(StorageDeltaFlags::None)));
  });
}

TEST_F(HogDbTest, CommittedLocksPersistCanonicalXdrBytes)
{
  Address balance_addr = make_address(kAddress + 60);
  ASSERT_TRUE(db_.write_address_balance(balance_addr, 10'000));

  commit_block_and_return_db_hash(1, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_nnint128(
        make_address_balance_item_key(balance_addr), 123,
        std::to_underlying(StorageDeltaFlags::None)));
  });

  auto balance_key = make_address_key(balance_addr, Prefix::kBalance);
  auto raw_balance =
      db_.get_ramdb().get_if_type(std::as_bytes(std::span(balance_key)),
                                  kNNInt128);
  ASSERT_TRUE(raw_balance);
  EXPECT_TRUE(std::equal(raw_balance->begin(), raw_balance->end(),
                         int128_to_xdr_bytes(10'123).begin()));
  EXPECT_FALSE(std::equal(raw_balance->begin(), raw_balance->end(),
                          raw_int128_le_bytes(10'123).begin()));

  Address contract_addr = make_address(kAddress + 61);
  setup_contract_address(contract_addr);
  ItemKey key = make_item_key(contract_addr, 9);

  commit_block_and_return_db_hash(2, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_nnint128(
        key, 321, std::to_underlying(StorageDeltaFlags::None)));
  });

  auto raw_item = db_.read_contract_data_item(key);
  ASSERT_TRUE(raw_item);
  EXPECT_TRUE(std::equal(raw_item->value.begin(), raw_item->value.end(),
                         int128_to_xdr_bytes(321).begin()));
  EXPECT_FALSE(std::equal(raw_item->value.begin(), raw_item->value.end(),
                          raw_int128_le_bytes(321).begin()));
}

TEST_F(HogDbTest, DbHashDeltaNNIntLockUsesCanonicalXdrBytes)
{
  Address contract_addr = make_address(kAddress + 62);
  setup_contract_address(contract_addr);
  ItemKey key = make_item_key(contract_addr, 10);
  auto db_key = make_contract_data_key(key);
  auto balance_key = make_address_key(contract_addr, Prefix::kBalance);
  StorageLongHash base_hash = db_.compute_full_db_hash();
  constexpr int128_t kInitialBalance = 10'000'000;

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX invoke_tx(block_tx);

  ASSERT_TRUE(
      invoke_tx.request_nnint128(key, 321,
                                 std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(invoke_tx.sync_balance_locks());
  ASSERT_TRUE(invoke_tx.commit());

  auto hash_result = block_tx.get().close(base_hash);
  ASSERT_TRUE(hash_result.has_value());
  StorageLongHash incremental_hash = *hash_result;
  ASSERT_TRUE(block_tx.get().commit());

  auto final_balance = db_.read_address_balance(contract_addr);
  ASSERT_TRUE(final_balance);

  LtHash16 canonical = lthash16_from_db_hash(base_hash);
  auto initial_balance_bytes = int128_to_xdr_bytes(kInitialBalance);
  lthash_remove_item(canonical, std::as_bytes(std::span(balance_key)),
                     kNNInt128, initial_balance_bytes);
  lthash_add_item(canonical, std::as_bytes(std::span(balance_key)), kNNInt128,
                  int128_to_xdr_bytes(*final_balance));
  auto canonical_bytes = int128_to_xdr_bytes(321);
  lthash_add_item(canonical, db_key, kNNInt128, canonical_bytes);
  StorageLongHash canonical_hash = db_hash_from_lthash16(canonical);

  LtHash16 raw = lthash16_from_db_hash(base_hash);
  lthash_remove_item(raw, std::as_bytes(std::span(balance_key)), kNNInt128,
                     initial_balance_bytes);
  lthash_add_item(raw, std::as_bytes(std::span(balance_key)), kNNInt128,
                  raw_int128_le_bytes(*final_balance));
  auto raw_bytes = raw_int128_le_bytes(321);
  lthash_add_item(raw, db_key, kNNInt128, raw_bytes);
  StorageLongHash raw_hash = db_hash_from_lthash16(raw);

  EXPECT_EQ(incremental_hash, canonical_hash);
  EXPECT_NE(incremental_hash, raw_hash);
  EXPECT_EQ(incremental_hash, db_.compute_full_db_hash());
}

TEST_F(HogDbTest, InvariantsAcceptCanonicalBalanceBytes)
{
  Address contract_addr = make_address(kAddress + 63);
  setup_contract_address(contract_addr);
  ItemKey key = make_item_key(contract_addr, 11);
  StorageLongHash base_hash = db_.compute_full_db_hash();

  db_.enable_debug_invariants(cost_model_, kSingleShardIdentity);

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX invoke_tx(block_tx);

  ASSERT_TRUE(
      invoke_tx.request_nnint128(key, 321,
                                 std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(invoke_tx.sync_balance_locks());
  ASSERT_TRUE(invoke_tx.commit());

  auto hash_result = block_tx.get().close(base_hash);
  ASSERT_TRUE(hash_result.has_value());
  ASSERT_TRUE(block_tx.get().commit());

  EXPECT_TRUE(db_.check_invariants());
}

TEST_F(HogDbTest, ApplyFeedsDebugInvariants)
{
  // Regression guard against the debug invariants being silently disconnected
  // from the commit path. Block finalization flushes committed item changes
  // through HogDbDAO::apply, which must feed the invariants the before/after
  // state of every change. When that feed is severed (as it was after
  // finalization moved to ChangeSet/apply and stopped routing through the
  // typed write_* methods), the invariants observe nothing and
  // check_invariants() trivially returns true regardless of the state.
  //
  // We stage a balance creation with no offsetting transfer -- a deliberate
  // conservation violation -- and flush it through apply(), the exact path
  // block commit uses. The invariant must observe it and report the violation.
  // If the feed is ever disconnected, total_supply_change_ stays zero and this
  // EXPECT_FALSE fails.
  //
  // The invariants are only fed in debug builds (the feed is gated on
  // is_debug_build()), so the violation is only observable there.
  if (!is_debug_build()) {
    GTEST_SKIP() << "debug invariants are only fed in debug builds";
  }

  db_.enable_debug_invariants(cost_model_, kSingleShardIdentity);

  Address addr = make_address(kAddress + 71);
  auto balance_key = make_address_key(addr, Prefix::kBalance);
  auto balance_bytes = int128_to_xdr_bytes(1000);
  std::span<const std::byte> key_span = std::as_bytes(std::span(balance_key));
  std::span<const std::byte> value_span =
      std::as_bytes(std::span(balance_bytes));

  auto changeset = db_.create_changeset();
  changeset.put(key_span, kNNInt128, value_span);
  ASSERT_TRUE(db_.apply(changeset));

  EXPECT_FALSE(db_.check_invariants());
}

TEST_F(HogDbTest, ApplyPanicsOnKeyStagedTwice)
{
  // apply() flushes the per-thread change vectors in parallel and in no fixed
  // order, so two staged changes to one key leave the surviving value up to
  // the scheduler (#1282). Debug builds refuse to flush such a ChangeSet.
  if (!is_debug_build()) {
    GTEST_SKIP() << "the duplicate-key check only runs in debug builds";
  }
  // apply() runs on the worker pool, so re-exec the child rather than fork a
  // threaded parent.
  GTEST_FLAG_SET(death_test_style, "threadsafe");

  auto balance_key = make_address_key(make_address(kAddress), Prefix::kBalance);
  auto first_bytes = int128_to_xdr_bytes(1000);
  auto second_bytes = int128_to_xdr_bytes(2000);
  std::span<const std::byte> key_span = std::as_bytes(std::span(balance_key));

  auto changeset = db_.create_changeset();
  changeset.put(key_span, kNNInt128, std::as_bytes(std::span(first_bytes)));
  changeset.put(key_span, kNNInt128, std::as_bytes(std::span(second_bytes)));
  X23_EXPECT_DEATH(std::ignore = db_.apply(changeset),
                   "ChangeSet staged key [0-9a-f]+ twice");
}

TEST_F(HogDbTest, InvariantAccumulatorSurvivesMaxSupplyPartialSum)
{
  // Regression guard for a signed-integer overflow in the conservation
  // invariant's running sum, caught by UBSan via
  // NativeTokenAllowanceTest.StorageRefundCreditsAgainstNearMaxBalance:
  //
  //   invariant_native_token_conservation.cc:256: signed integer overflow:
  //   0x80000000000000000000000000000001 + -12007 cannot be represented in
  //   type '__int128'
  //
  // The sum runs over every native-token-denominated item change and only its
  // final value has to be zero, but a single term can be as large as
  // INT128_MAX: minting the whole supply debits the total-supply counter by
  // exactly that. Once the running sum sits at -INT128_MAX, any further
  // negative term -- a storage refund of a few thousand -- pushes it past
  // INT128_MIN. Summing in int128 made that intermediate undefined behaviour
  // even though the total came back to zero.
  //
  // Each step below is applied separately so the invariant sees them in this
  // order (within one apply() the worker pool does not fix an order):
  //
  //   1. mint the whole supply     sum = nnint_cost - INT128_MAX
  //   2. refund a bytestring       sum = nnint_cost - INT128_MAX - victim_cost
  //                                    < INT128_MIN  <-- used to be UB
  //   3. credit it to a whale      sum = 0
  //
  // A wrapping int128 accumulator still lands on zero, so this only fails
  // outright under UBSan; the assertions below pin the arithmetic that puts
  // step 2 out of range so the case cannot silently stop being exercised.
  if (!is_debug_build()) {
    GTEST_SKIP() << "debug invariants are only fed in debug builds";
  }

  auto const &cost_model = cost_model_with_balance_cost_;
  constexpr int128_t kSupply = std::numeric_limits<int128_t>::max();
  const int128_t nnint_cost = cost_model.get_nnint_cost();
  const int128_t balance_cost = cost_model.get_balance_cost();

  // Seeded before the invariants are enabled, so only its later deletion --
  // the storage refund -- reaches the running sum.
  ItemKey victim_key = make_key(kAddress + 73, 1);
  auto victim_db_key = make_contract_data_key(victim_key);
  const std::array<std::byte, 8> victim_value{};
  const int128_t victim_cost =
      cost_model.get_bytestring_cost(victim_value.size());
  // Step 2 has to land strictly below INT128_MIN, and the whale's balance has
  // to stay a legal non-negative int128.
  ASSERT_GT(victim_cost, nnint_cost + 1);
  ASSERT_LE(victim_cost, nnint_cost + balance_cost);
  const int128_t whale_balance =
      kSupply - (nnint_cost + balance_cost - victim_cost);

  auto seed = db_.create_changeset();
  seed.put(victim_db_key, kBytes, victim_value);
  ASSERT_TRUE(db_.apply(seed));

  db_.enable_debug_invariants(cost_model, kSingleShardIdentity);

  auto supply_db_key = make_contract_data_key(
      ItemKey(kNativeTokenContractAddress, kNativeTokenTotalSupplyKey));
  auto supply_bytes = int128_to_xdr_bytes(kSupply);
  auto mint = db_.create_changeset();
  mint.put(supply_db_key, kNNInt128, supply_bytes);
  ASSERT_TRUE(db_.apply(mint));

  auto refund = db_.create_changeset();
  refund.remove(victim_db_key);
  ASSERT_TRUE(db_.apply(refund));

  Address whale = make_address(kAddress + 74);
  auto whale_balance_key = make_address_key(whale, Prefix::kBalance);
  auto whale_age_key = make_address_key(whale, Prefix::kNativeTokenAge);
  auto balance_bytes = int128_to_xdr_bytes(whale_balance);
  auto age_buf =
      x23::serialize(make_native_token_age(whale, /*to_schedule=*/0,
                                           /*already_scheduled=*/0,
                                           /*received=*/0,
                                           /*to_schedule_age=*/0,
                                           /*already_scheduled_age=*/0,
                                           /*received_age=*/0));
  auto credit = db_.create_changeset();
  credit.put(whale_balance_key, kNNInt128, balance_bytes);
  // The native-token age row accompanies every balance creation; without it the
  // separate native-token age invariant reports the balance as unpaired.
  credit.put(whale_age_key, 0, age_buf);
  ASSERT_TRUE(db_.apply(credit));

  EXPECT_TRUE(db_.check_invariants());
}

TEST_F(HogDbTest, DbHashDeltaBytestringLockMatchesFullStateHash)
{
  Address contract_addr = make_address(kAddress + 12);
  setup_contract_address(contract_addr);
  ItemKey key = make_item_key(contract_addr, 2);

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    constexpr std::array<std::byte, 4> kValue = {std::byte{0x01},
                                                 std::byte{0x02},
                                                 std::byte{0x03},
                                                 std::byte{0x04}};
    ASSERT_TRUE(
        invoke_tx.request_bytes(key, std::span(kValue),
                                std::to_underlying(StorageDeltaFlags::None)));
  });
}

TEST_F(HogDbTest, DbHashDeltaDeletionLockMatchesFullStateHash)
{
  Address contract_addr = make_address(kAddress + 13);
  setup_contract_address(contract_addr);
  ItemKey key = make_item_key(contract_addr, 3);

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    constexpr std::array<std::byte, 2> kValue = {std::byte{0xAA},
                                                 std::byte{0xBB}};
    ASSERT_TRUE(
        invoke_tx.request_bytes(key, std::span(kValue),
                                std::to_underlying(StorageDeltaFlags::None)));
  });

  commit_block_expect_db_hash_matches_full(2, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_deletion(key, std::to_underlying(
                                                    StorageDeltaFlags::None)));
  });
}

TEST_F(HogDbTest, DbHashDeltaNewContractLockMatchesFullStateHash)
{
  Contract contract(ContractType::kNative);
  contract.native_contract_id() =
      static_cast<HogexecPrecompiledNativeContracts>(1);

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_new_contract(contract));
  });
}

// A contract row bigger than one RAMDB item commits chunked: the staged
// chunk items' incremental db_hash delta matches a full state-hash
// recompute, and the DAO reassembles the row byte-identically.
TEST_F(HogDbTest, DbHashDeltaChunkedNewContractLockMatchesFullStateHash)
{
  Contract contract(ContractType::kRv32);
  contract.rv32_contract().data.resize_uninitialized(2 * kBigItemThreshold);
  for (size_t i = 0; i < contract.rv32_contract().data.size(); ++i) {
    contract.rv32_contract().data[i] = static_cast<uint8_t>((i * 31) + 7);
  }

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_new_contract(contract));
  });

  auto rcode = db_.read_contract_code(sha256(contract));
  ASSERT_TRUE(rcode);
  auto expected = x23::serialize(contract);
  EXPECT_TRUE(std::ranges::equal(std::as_bytes(std::span(expected)), *rcode));
}

// Regression for #1775/#2569: a serialized contract row larger than
// kMaxSerializedContractBytes is executor misbehavior -- hog_exec enforces the
// chain's max_contract_size_bytes on attached blobs before execution, genesis
// load keeps that under kContractSizeCeilingBytes, and hog_db stores any legal
// row (chunked if necessary). Reject at staging with
// kInvalidExecutorBehavior, not at block write-back, where apply() would
// leave earlier writes visible and the commit error would abort the node.
TEST_F(HogDbTest, NewContractExceedingSerializedBoundIsInvalidExecutorBehavior)
{
  Contract contract(ContractType::kRv32);
  contract.rv32_contract().data.resize_uninitialized(
      kMaxSerializedContractBytes + 1);

  // A row at exactly the bound is accepted (the preflight is >, not >=).
  // Blob of (bound - 8) serializes to exactly kMaxSerializedContractBytes:
  // 4-byte union tag + 4-byte opaque length + data (multiple of 4, no pad).
  Contract at_bound_contract(ContractType::kRv32);
  at_bound_contract.rv32_contract().data.resize_uninitialized(
      kMaxSerializedContractBytes - 8);
  ASSERT_EQ(x23::xdr_size(at_bound_contract), kMaxSerializedContractBytes);

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX invoke_tx(block_tx);

  ASSERT_TRUE(invoke_tx.request_new_contract(at_bound_contract));

  auto ret = invoke_tx.request_new_contract(contract);
  ASSERT_FALSE(ret);
  EXPECT_EQ(HogDbCode::kInvalidExecutorBehavior, ret.error().code());

  invoke_tx.abort();
}

TEST_F(HogDbTest, DbHashDeltaNewDeploymentLockMatchesFullStateHash)
{
  Address addr = make_address(kAddress + 14);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_deploy_contract(
        addr,
        DeployedContractHash{.hash = sha256(std::as_bytes(std::span("deploy"))),
                             .contract_size = 15,
                             .contract_type = ContractType::kRv32},
        std::to_underlying(StorageDeltaFlags::None)));
  });
}

TEST_F(HogDbTest, DbHashDeltaReplayCacheLockMatchesFullStateHash)
{
  Address addr = make_address(kAddress + 16);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        addr, Uniquifier(5, 42), std::to_underlying(StorageDeltaFlags::None)));
  });
}

TEST_F(HogDbTest, DbHashDeltaRetrocausalQueueLockMatchesFullStateHash)
{
  Address contract_addr = make_address(kAddress + 17);
  setup_contract_address(contract_addr);
  ItemKey rcq_key = make_item_key(contract_addr, 4);

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{0x11});
    delta.insert.added_entries.push_back(QueueEntry{0x22});
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
  });
}

// Test that RCQ block contents are integrity-protected by the db hash.
//
// The test:
// 1. Creates an RCQ with entries that span multiple blocks
// 2. Commits and captures the db hash
// 3. Directly modifies RCQ block data in ramdb (simulating an attacker)
// 4. Recomputes the db hash
// 5. Asserts that the db hash changed
//
// Expected behavior: Root hash SHOULD change (integrity protected)
TEST_F(HogDbTest, RCQBlockIntegrityBlockContentModificationChangesDbHash)
{
  constexpr size_t kEntriesPerBlock = 100;
  constexpr size_t kNumBlocks = 3;

  // Setup: create contract with enough storage tokens
  Address contract_addr = make_address(kAddress);
  ItemKey rcq_key = make_key(kAddress, 1);

  ASSERT_TRUE(db_.write_address_balance(contract_addr, 10'000'000));
  ASSERT_TRUE(db_.write_address_metadata(
      contract_addr,
      DeployedContractHash{.hash = sha256(std::as_bytes(std::span("x"))),
                           .contract_size = 10,
                           .contract_type = ContractType::kRv32}));

  // Create RCQ with entries across multiple blocks
  // Each block gets kEntriesPerBlock entries
  for (size_t block_idx = 0; block_idx < kNumBlocks; block_idx++) {
    BlockHeight height = block_idx + 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));

    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    // Create delta with entries for this block
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.resize(kEntriesPerBlock);
    for (size_t i = 0; i < kEntriesPerBlock; i++) {
      // Each entry contains a single byte: block_idx
      delta.insert.added_entries[i] =
          QueueEntry{static_cast<uint8_t>(block_idx)};
    }

    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));

    // sync_balance_locks() handles storage cost deduction
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());

    ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
    ASSERT_TRUE(block_tx.get().commit());
  }

  // Capture the db hash after normal operations
  // The db hash has been updated by the BlockTX commits above
  StorageLongHash original_db_hash = db_.compute_full_db_hash();

  // Read block 1's data
  uint64_t target_block_number = 1;
  auto block_result =
      db_.read_retrocausal_queue_block(rcq_key, target_block_number);
  ASSERT_TRUE(block_result);
  RetrocausalQueueBlock original_block = *block_result;

  ASSERT_GT(original_block.entries.size(), 0);

  // Now directly modify block 1's data in ramdb (simulating an attacker)
  // This bypasses the transaction layer and db hash updates
  RetrocausalQueueBlock modified_block = original_block;
  modified_block.entries[0] =
      QueueEntry{255}; // Change first entry from 0 to 255

  // Write the modified block directly to ramdb, bypassing the db hash
  ASSERT_TRUE(db_.write_retrocausal_queue_block(rcq_key, modified_block));
  ASSERT_TRUE(db_.commit());

  // Verify the block content was actually modified
  auto modified_block_result =
      db_.read_retrocausal_queue_block(rcq_key, target_block_number);
  ASSERT_TRUE(modified_block_result);
  auto reread_block = *modified_block_result;
  EXPECT_NE(original_block.entries[0][0], reread_block.entries[0][0]);
  EXPECT_EQ(255, reread_block.entries[0][0]);

  // Compute hash of block content to prove it changed
  auto original_block_serialized = x23::serialize(original_block);
  auto modified_block_serialized = x23::serialize(reread_block);
  SHA256Hash original_block_hash =
      sha256(std::as_bytes(std::span(original_block_serialized)));
  SHA256Hash modified_block_hash =
      sha256(std::as_bytes(std::span(modified_block_serialized)));
  ASSERT_NE(original_block_hash, modified_block_hash);

  // Recompute the db hash from ramdb to detect the inconsistency
  // If blocks are properly integrity-protected in the db hash, reloading from
  // the tampered ramdb will produce a different db hash
  StorageLongHash new_db_hash = db_.compute_full_db_hash();

  // Blocks are included directly in the db hash, so tampering with block
  // contents in ramdb causes the reloaded db hash to differ from the
  // original.
  EXPECT_NE(original_db_hash, new_db_hash)
      << "Modifying RCQ block contents did NOT change the db hash!";
}

// Test that consuming blocks removes them from the db hash
TEST_F(HogDbTest, RCQBlockIntegrityConsumeRemovesBlocksFromDbHash)
{
  // Setup: create contract with enough storage tokens
  Address contract_addr = make_address(kAddress);
  ItemKey rcq_key = make_key(kAddress, 2);

  ASSERT_TRUE(db_.write_address_balance(contract_addr, 10'000'000));
  ASSERT_TRUE(db_.write_address_metadata(
      contract_addr,
      DeployedContractHash{.hash = sha256(std::as_bytes(std::span("consume"))),
                           .contract_size = 10,
                           .contract_type = ContractType::kRv32}));

  constexpr size_t kEntriesPerBlock = 100;
  constexpr size_t kNumBlocks = 3;

  // Create blocks
  for (size_t block_idx = 0; block_idx < kNumBlocks; block_idx++) {
    BlockHeight height = block_idx + 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    RetrocausalQueueDelta delta;
    delta.insert.added_entries.resize(kEntriesPerBlock);
    for (size_t i = 0; i < kEntriesPerBlock; i++) {
      delta.insert.added_entries[i] =
          QueueEntry{static_cast<uint8_t>(block_idx)};
    }

    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
    ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
    ASSERT_TRUE(block_tx.get().commit());
  }

  StorageLongHash db_hash_before_consume = db_.compute_full_db_hash();

  // Consume the first block completely
  StorageLongHash db_hash_after_consume;
  {
    BlockHeight height = kNumBlocks + 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    RetrocausalQueueDelta delta;
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    delta.consume.delta()->past_block_consume.max_fully_consumed_block_number =
        1;
    delta.consume.delta()->past_block_consume.partial_consumed_number = 0;

    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
    {
      auto r = block_tx.get().close(db_hash_before_consume);
      ASSERT_TRUE(r.has_value());
      db_hash_after_consume = *r;
    }
    ASSERT_TRUE(block_tx.get().commit());
  }

  // Verify incremental db hash produced by the block tx matches the db hash
  // generated from scratch
  StorageLongHash full_db_hash = db_.compute_full_db_hash();
  EXPECT_EQ(db_hash_after_consume, full_db_hash);

  // Verify db hash changed after consuming block 1
  EXPECT_NE(db_hash_before_consume, db_hash_after_consume)
      << "db hash did not change after consuming block - block may not have "
         "been removed from hash";

  // Verify block 1 is not in ramdb anymore
  auto block_result = db_.read_retrocausal_queue_block(rcq_key, 1);
  EXPECT_FALSE(block_result.has_value())
      << "Block 1 should be removed from ramdb after consume";
}

// Test that deleting an RCQ removes all blocks from the db hash
TEST_F(HogDbTest, RCQBlockIntegrityDeleteRemovesAllBlocksFromDbHash)
{
  // Setup: create contract with enough storage tokens
  Address contract_addr = make_address(kAddress);
  ItemKey rcq_key = make_key(kAddress, 3);

  ASSERT_TRUE(db_.write_address_balance(contract_addr, 10'000'000));
  ASSERT_TRUE(db_.write_address_metadata(
      contract_addr,
      DeployedContractHash{.hash = sha256(std::as_bytes(std::span("delete"))),
                           .contract_size = 10,
                           .contract_type = ContractType::kRv32}));

  constexpr size_t kEntriesPerBlock = 100;
  constexpr size_t kNumBlocks = 3;

  // Create blocks
  for (size_t block_idx = 0; block_idx < kNumBlocks; block_idx++) {
    BlockHeight height = block_idx + 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    RetrocausalQueueDelta delta;
    delta.insert.added_entries.resize(kEntriesPerBlock);
    for (size_t i = 0; i < kEntriesPerBlock; i++) {
      delta.insert.added_entries[i] =
          QueueEntry{static_cast<uint8_t>(block_idx)};
    }

    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
    ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
    ASSERT_TRUE(block_tx.get().commit());
  }

  StorageLongHash db_hash_before_delete = db_.compute_full_db_hash();

  // Delete the entire RCQ by consuming all entries
  StorageLongHash db_hash_after_delete;
  {
    BlockHeight height = kNumBlocks + 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    // Consume all blocks
    RetrocausalQueueDelta delta;
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    delta.consume.delta()->past_block_consume.max_fully_consumed_block_number =
        kNumBlocks;
    delta.consume.delta()->past_block_consume.partial_consumed_number = 0;

    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
    {
      auto r = block_tx.get().close(db_hash_before_delete);
      ASSERT_TRUE(r.has_value());
      db_hash_after_delete = *r;
    }
    ASSERT_TRUE(block_tx.get().commit());
  }

  // Verify incremental db hash produced by the block tx matches the db hash
  // generated from scratch
  StorageLongHash full_db_hash = db_.compute_full_db_hash();
  EXPECT_EQ(db_hash_after_delete, full_db_hash);

  // Verify db hash changed after deleting all blocks
  EXPECT_NE(db_hash_before_delete, db_hash_after_delete)
      << "db hash did not change after deleting RCQ - blocks may not have been "
         "removed from hash";

  // Verify all blocks are removed from ramdb
  for (uint64_t block_num = 1; block_num <= kNumBlocks; block_num++) {
    auto block_result = db_.read_retrocausal_queue_block(rcq_key, block_num);
    EXPECT_FALSE(block_result.has_value())
        << "Block " << block_num
        << " should be removed from ramdb after delete";
  }
}

TEST_F(HogDbTest, RCQBlockIntegrityExplicitDeletionRemovesAllBlocksFromDbHash)
{
  // Test that explicit deletion via request_deletion (DeletionLock path)
  // properly removes all RCQ blocks from both DAO and db hash.

  // Setup: create contract with enough storage tokens
  Address contract_addr = make_address(kAddress);
  ItemKey rcq_key = make_key(kAddress, 4);

  ASSERT_TRUE(db_.write_address_balance(contract_addr, 10'000'000));
  ASSERT_TRUE(db_.write_address_metadata(
      contract_addr,
      DeployedContractHash{.hash = sha256(std::as_bytes(std::span("delete"))),
                           .contract_size = 10,
                           .contract_type = ContractType::kRv32}));

  constexpr size_t kEntriesPerBlock = 100;
  constexpr size_t kNumBlocks = 3;

  // Create blocks
  for (size_t block_idx = 0; block_idx < kNumBlocks; block_idx++) {
    BlockHeight height = block_idx + 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    RetrocausalQueueDelta delta;
    delta.insert.added_entries.resize(kEntriesPerBlock);
    for (size_t i = 0; i < kEntriesPerBlock; i++) {
      delta.insert.added_entries[i] =
          QueueEntry{static_cast<uint8_t>(block_idx)};
    }

    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
    ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
    ASSERT_TRUE(block_tx.get().commit());
  }

  StorageLongHash db_hash_before_delete = db_.compute_full_db_hash();

  // Explicitly delete the RCQ using request_deletion (goes through
  // DeletionLock)
  StorageLongHash db_hash_after_delete;
  {
    BlockHeight height = kNumBlocks + 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    ASSERT_TRUE(invoke_tx.request_deletion(
        rcq_key, std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
    {
      auto r = block_tx.get().close(db_hash_before_delete);
      ASSERT_TRUE(r.has_value());
      db_hash_after_delete = *r;
    }
    ASSERT_TRUE(block_tx.get().commit());
  }

  // Verify incremental db hash produced by the block tx matches the db hash
  // generated from scratch
  StorageLongHash full_db_hash = db_.compute_full_db_hash();
  EXPECT_EQ(db_hash_after_delete, full_db_hash);

  // Verify db hash changed after deleting all blocks
  EXPECT_NE(db_hash_before_delete, db_hash_after_delete)
      << "db hash did not change after explicit deletion - blocks may not have "
         "been removed from db";

  // Verify all blocks are removed from ramdb
  for (uint64_t block_num = 1; block_num <= kNumBlocks; block_num++) {
    auto block_result = db_.read_retrocausal_queue_block(rcq_key, block_num);
    EXPECT_FALSE(block_result.has_value())
        << "Block " << block_num
        << " should be removed from ramdb after explicit deletion";
  }

  // Verify metadata is also removed
  auto meta_result = db_.read_retrocausal_queue_metadata(rcq_key);
  EXPECT_FALSE(meta_result.has_value())
      << "Metadata should be removed from ramdb after explicit deletion";
}

TEST_F(HogDbTest,
       RCQBlockIntegrityTypeChangeBytestringRemovesAllBlocksFromDbHash)
{
  // RCQ type-change cleanup handled by ItemLock::stage_committed_changes.
  // Test that type change from RCQ to Bytestring properly removes all RCQ
  // blocks from both DAO and db hash.

  // Setup: create contract with enough storage tokens
  Address contract_addr = make_address(kAddress);
  ItemKey rcq_key = make_key(kAddress, 4);

  ASSERT_TRUE(db_.write_address_balance(contract_addr, 10'000'000));
  ASSERT_TRUE(db_.write_address_metadata(
      contract_addr,
      DeployedContractHash{.hash = sha256(std::as_bytes(std::span("delete"))),
                           .contract_size = 10,
                           .contract_type = ContractType::kRv32}));

  constexpr size_t kEntriesPerBlock = 100;
  constexpr size_t kNumBlocks = 3;

  // Create blocks
  for (size_t block_idx = 0; block_idx < kNumBlocks; block_idx++) {
    BlockHeight height = block_idx + 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    RetrocausalQueueDelta delta;
    delta.insert.added_entries.resize(kEntriesPerBlock);
    for (size_t i = 0; i < kEntriesPerBlock; i++) {
      delta.insert.added_entries[i] =
          QueueEntry{static_cast<uint8_t>(block_idx)};
    }

    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
    ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
    ASSERT_TRUE(block_tx.get().commit());
  }

  StorageLongHash db_hash_before_type_change = db_.compute_full_db_hash();

  // Explicitly delete the RCQ using request_deletion (goes through
  // DeletionLock)
  StorageLongHash db_hash_after_type_change;
  {
    BlockHeight height = kNumBlocks + 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    ASSERT_TRUE(invoke_tx.request_bytes(
        rcq_key, std::span<const std::byte>(std::as_bytes(std::span("test"))),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
    {
      auto r = block_tx.get().close(db_hash_before_type_change);
      ASSERT_TRUE(r.has_value());
      db_hash_after_type_change = *r;
    }
    ASSERT_TRUE(block_tx.get().commit());
  }

  // Verify incremental db hash produced by the block tx matches the db hash
  // generated from scratch
  StorageLongHash full_db_hash = db_.compute_full_db_hash();
  EXPECT_EQ(db_hash_after_type_change, full_db_hash);

  // Verify db hash changed after deleting all blocks
  EXPECT_NE(db_hash_before_type_change, db_hash_after_type_change)
      << "db hash did not change after type change - blocks may not have "
         "been removed from db";

  // Verify all blocks are removed from ramdb
  for (uint64_t block_num = 1; block_num <= kNumBlocks; block_num++) {
    auto block_result = db_.read_retrocausal_queue_block(rcq_key, block_num);
    EXPECT_FALSE(block_result.has_value())
        << "Block " << block_num
        << " should be removed from ramdb after explicit deletion";
  }

  // Verify metadata is also removed
  auto meta_result = db_.read_retrocausal_queue_metadata(rcq_key);
  EXPECT_FALSE(meta_result.has_value())
      << "Metadata should be removed from ramdb after explicit deletion";
}

TEST_F(HogDbTest, RCQBlockIntegrityTypeChangeNNIntRemovesAllBlocksFromDbHash)
{
  // RCQ type-change cleanup handled by ItemLock::stage_committed_changes.
  // Test that type change from RCQ to NNInt properly removes all RCQ blocks
  // from both DAO and db hash.

  // Setup: create contract with enough storage tokens
  Address contract_addr = make_address(kAddress);
  ItemKey rcq_key = make_key(kAddress, 4);

  ASSERT_TRUE(db_.write_address_balance(contract_addr, 10'000'000));
  ASSERT_TRUE(db_.write_address_metadata(
      contract_addr,
      DeployedContractHash{.hash = sha256(std::as_bytes(std::span("delete"))),
                           .contract_size = 10,
                           .contract_type = ContractType::kRv32}));

  constexpr size_t kEntriesPerBlock = 100;
  constexpr size_t kNumBlocks = 3;

  // Create blocks
  for (size_t block_idx = 0; block_idx < kNumBlocks; block_idx++) {
    BlockHeight height = block_idx + 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    RetrocausalQueueDelta delta;
    delta.insert.added_entries.resize(kEntriesPerBlock);
    for (size_t i = 0; i < kEntriesPerBlock; i++) {
      delta.insert.added_entries[i] =
          QueueEntry{static_cast<uint8_t>(block_idx)};
    }

    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
    ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
    ASSERT_TRUE(block_tx.get().commit());
  }

  StorageLongHash db_hash_before_type_change = db_.compute_full_db_hash();

  // Explicitly delete the RCQ using request_deletion (goes through
  // DeletionLock)
  StorageLongHash db_hash_after_type_change;
  {
    BlockHeight height = kNumBlocks + 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    ASSERT_TRUE(invoke_tx.request_nnint128(
        rcq_key, 100, std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
    {
      auto r = block_tx.get().close(db_hash_before_type_change);
      ASSERT_TRUE(r.has_value());
      db_hash_after_type_change = *r;
    }
    ASSERT_TRUE(block_tx.get().commit());
  }

  // Verify incremental db hash produced by the block tx matches the db hash
  // generated from scratch
  StorageLongHash full_db_hash = db_.compute_full_db_hash();
  EXPECT_EQ(db_hash_after_type_change, full_db_hash);

  // Verify db hash changed after deleting all blocks
  EXPECT_NE(db_hash_before_type_change, db_hash_after_type_change)
      << "db hash did not change after type change - blocks may not have "
         "been removed from db";

  // Verify all blocks are removed from ramdb
  for (uint64_t block_num = 1; block_num <= kNumBlocks; block_num++) {
    auto block_result = db_.read_retrocausal_queue_block(rcq_key, block_num);
    EXPECT_FALSE(block_result.has_value())
        << "Block " << block_num
        << " should be removed from ramdb after explicit deletion";
  }

  // Verify metadata is also removed
  auto meta_result = db_.read_retrocausal_queue_metadata(rcq_key);
  EXPECT_FALSE(meta_result.has_value())
      << "Metadata should be removed from ramdb after explicit deletion";
}

// Test that a fully consumed RCQ leaves no residual state in the db hash.
// Two databases with identical base state should produce the same hash when
// one has had an RCQ inserted and fully consumed over several blocks.
TEST_F(HogDbTest, RCQFullyConsumedDbHashMatchesEmptyDb)
{
  Address contract_addr = make_address(kAddress);
  ItemKey rcq_key = make_key(kAddress, 5);

  // Setup contract on db_
  ASSERT_TRUE(db_.write_address_balance(contract_addr, 10'000'000));
  ASSERT_TRUE(db_.write_address_metadata(
      contract_addr,
      DeployedContractHash{.hash =
                               sha256(std::as_bytes(std::span("rcq_consumed"))),
                           .contract_size = 10,
                           .contract_type = ContractType::kRv32}));

  // Create second database with identical base state
  ErrnoStatus<Directory> dir2 = Directory::open_temporary();
  ASSERT_TRUE(static_cast<bool>(dir2));
  constexpr size_t kHeapSize = 10_MiB;
  auto raw_db2 = Database::open(dir2->get_path(),
                                Database::estimate_heap_size(kHeapSize), 0);
  ASSERT_TRUE(raw_db2);
  HogDbDAO db2(RAMDB(std::move(*raw_db2)));

  ASSERT_TRUE(db2.write_address_balance(contract_addr, 10'000'000));
  ASSERT_TRUE(db2.write_address_metadata(
      contract_addr,
      DeployedContractHash{.hash =
                               sha256(std::as_bytes(std::span("rcq_consumed"))),
                           .contract_size = 10,
                           .contract_type = ContractType::kRv32}));

  // Insert RCQ entries on db_ over several blocks
  constexpr size_t kNumBlocks = 3;
  for (size_t block_idx = 0; block_idx < kNumBlocks; block_idx++) {
    BlockHeight height = block_idx + 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(
        QueueEntry{static_cast<uint8_t>(block_idx)});
    delta.insert.added_entries.push_back(
        QueueEntry{static_cast<uint8_t>(block_idx + 0x10)});

    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
    ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
    ASSERT_TRUE(block_tx.get().commit());
  }

  // Fully consume all entries
  {
    BlockHeight height = kNumBlocks + 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    RetrocausalQueueDelta delta;
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    delta.consume.delta()->past_block_consume.max_fully_consumed_block_number =
        kNumBlocks;
    delta.consume.delta()->past_block_consume.partial_consumed_number = 0;

    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
    ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
    ASSERT_TRUE(block_tx.get().commit());
  }

  // Sanity: all blocks and metadata should be gone
  for (uint64_t block_num = 1; block_num <= kNumBlocks; block_num++) {
    auto block_result = db_.read_retrocausal_queue_block(rcq_key, block_num);
    EXPECT_FALSE(block_result.has_value())
        << "Block " << block_num << " should be removed after full consumption";
  }
  auto meta_result = db_.read_retrocausal_queue_metadata(rcq_key);
  EXPECT_FALSE(meta_result.has_value())
      << "Metadata item should be removed after full consumption";

  // The fully consumed db should hash-match the empty db
  StorageLongHash consumed_hash = db_.compute_full_db_hash();
  StorageLongHash empty_hash = db2.compute_full_db_hash();
  EXPECT_EQ(consumed_hash, empty_hash)
      << "Fully consumed RCQ should leave no residual state in the db hash";
}

// Replay cache: GC on next modification updates hash correctly.
// Height-3 nonces are GC'd when block height exceeds their expiry.
TEST_F(HogDbTest, ReplayCacheGCOnNextModificationUpdatesHash)
{
  Address addr = make_address(kAddress + 20);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  // Block 1: insert nonce with expiry height 3
  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        addr, Uniquifier(3, 100), std::to_underlying(StorageDeltaFlags::None)));
  });

  // Block 2: insert another nonce also with expiry height 3
  commit_block_expect_db_hash_matches_full(2, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        addr, Uniquifier(3, 200), std::to_underlying(StorageDeltaFlags::None)));
  });

  // Block 5: insert nonce with expiry height 7 — triggers GC of height-3
  // entries since block_height(5) > expiry(3)
  commit_block_expect_db_hash_matches_full(5, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        addr, Uniquifier(7, 300), std::to_underlying(StorageDeltaFlags::None)));
  });
}

TEST_F(HogDbTest, ReplayCacheGCOnlyRunsOnCommittedReplayCacheTouch)
{
  Address addr = make_address(kAddress + 52);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  auto populate_two_expiring_entries = [&] {
    commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
      ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
          addr, Uniquifier(3, 100),
          std::to_underlying(StorageDeltaFlags::None)));
    });
    commit_block_expect_db_hash_matches_full(2, [&](InvokeTX &invoke_tx) {
      ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
          addr, Uniquifier(3, 200),
          std::to_underlying(StorageDeltaFlags::None)));
    });
  };

  populate_two_expiring_entries();

  {
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, 5,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        addr, Uniquifier(7, 300), std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());

    invoke_tx.abort();

    ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
    ASSERT_TRUE(block_tx.get().commit());
  }

  auto replay_meta_after_abort = db_.read_address_replay_cache_meta(addr);
  ASSERT_TRUE(replay_meta_after_abort);
  ASSERT_EQ(2, replay_meta_after_abort->size);
  ASSERT_EQ(1, replay_meta_after_abort->heights.size());
  EXPECT_EQ(3, replay_meta_after_abort->heights[0].height);
  EXPECT_EQ(2, replay_meta_after_abort->heights[0].nonce_count);

  auto replay_data_after_abort = db_.read_address_replay_cache_data(addr, 3);
  ASSERT_TRUE(replay_data_after_abort);
  ASSERT_EQ(2, replay_data_after_abort->nonces.size());
  EXPECT_EQ(100, replay_data_after_abort->nonces[0]);
  EXPECT_EQ(200, replay_data_after_abort->nonces[1]);

  commit_block_expect_db_hash_matches_full(6, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        addr, Uniquifier(8, 300), std::to_underlying(StorageDeltaFlags::None)));
  });

  auto replay_meta_after_commit = db_.read_address_replay_cache_meta(addr);
  ASSERT_TRUE(replay_meta_after_commit);
  ASSERT_EQ(1, replay_meta_after_commit->size);
  ASSERT_EQ(1, replay_meta_after_commit->heights.size());
  EXPECT_EQ(8, replay_meta_after_commit->heights[0].height);
  EXPECT_EQ(1, replay_meta_after_commit->heights[0].nonce_count);

  auto replay_data_after_gc = db_.read_address_replay_cache_data(addr, 3);
  EXPECT_FALSE(replay_data_after_gc.has_value());
}

TEST_F(HogDbTest, ReplayCacheGCRefundsCommittedNetStorageDecrease)
{
  auto populate_two_expiring_entries = [&](Address addr) {
    commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
      ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
          addr, Uniquifier(3, 100),
          std::to_underlying(StorageDeltaFlags::None)));
    });
    commit_block_expect_db_hash_matches_full(2, [&](InvokeTX &invoke_tx) {
      ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
          addr, Uniquifier(3, 200),
          std::to_underlying(StorageDeltaFlags::None)));
    });
  };

  Address conflict_addr = make_address(kAddress + 50);
  ASSERT_TRUE(db_.write_address_balance(conflict_addr,
                                        cost_model_.get_replay_cache_cost(2)));
  populate_two_expiring_entries(conflict_addr);

  auto conflict_balance = db_.read_address_balance(conflict_addr);
  ASSERT_TRUE(conflict_balance);
  EXPECT_EQ(0, *conflict_balance);

  {
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, 5,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);
    invoke_tx.create_savepoint();

    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        conflict_addr, Uniquifier(7, 300),
        std::to_underlying(StorageDeltaFlags::None)));

    ContractAddress failed_addr{};
    auto sync_result = invoke_tx.sync_balance_locks(&failed_addr);
    ASSERT_FALSE(sync_result.has_value());
    EXPECT_EQ(HogDbCode::kConflict, sync_result.error().code());
    // NOLINTBEGIN(bugprone-unchecked-optional-access)
    ASSERT_TRUE(invoke_tx.last_conflict_reason().has_value());
    EXPECT_EQ(DbConflictCode::InsufficientFunds,
              *invoke_tx.last_conflict_reason());
    // NOLINTEND(bugprone-unchecked-optional-access)
    EXPECT_EQ(failed_addr, conflict_addr.get_raw());

    invoke_tx.rollback_to_savepoint(0);
  }

  Address charged_addr = make_address(kAddress + 51);
  ASSERT_TRUE(
      db_.write_address_balance(charged_addr,
                                cost_model_.get_replay_cache_cost(2) +
                                    cost_model_.kReplayCacheCostPerEntry));
  populate_two_expiring_entries(charged_addr);

  auto charged_balance_before_gc = db_.read_address_balance(charged_addr);
  ASSERT_TRUE(charged_balance_before_gc);
  EXPECT_EQ(cost_model_.kReplayCacheCostPerEntry, *charged_balance_before_gc);

  commit_block_expect_db_hash_matches_full(5, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        charged_addr, Uniquifier(7, 300),
        std::to_underlying(StorageDeltaFlags::None)));
  });

  auto charged_balance_after_gc = db_.read_address_balance(charged_addr);
  ASSERT_TRUE(charged_balance_after_gc);
  EXPECT_EQ(cost_model_.get_replay_cache_cost(2) +
                cost_model_.kReplayCacheCostPerEntry -
                cost_model_.get_replay_cache_cost(1),
            *charged_balance_after_gc);

  auto replay_meta = db_.read_address_replay_cache_meta(charged_addr);
  ASSERT_TRUE(replay_meta);
  ASSERT_EQ(1, replay_meta->size);
  ASSERT_EQ(1, replay_meta->heights.size());
  EXPECT_EQ(7, replay_meta->heights[0].height);
  EXPECT_EQ(1, replay_meta->heights[0].nonce_count);
}

TEST_F(HogDbTest, SyncBalanceLocksReportsAllBalanceConflicts)
{
  // Neither address has a seeded balance, so the storage cost locked by
  // consuming a uniquifier drives each address's balance delta negative,
  // failing bounds at sync -- for both addresses, since the collector keeps
  // going after the first failure.
  Address addr_a = make_address(kAddress + 60);
  Address addr_b = make_address(kAddress + 61);

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 5,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX invoke_tx(block_tx);
  invoke_tx.create_savepoint();

  ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
      addr_a, Uniquifier(7, 100), std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
      addr_b, Uniquifier(7, 200), std::to_underlying(StorageDeltaFlags::None)));

  std::vector<InvokeTX::BalanceConflict> conflicts;
  auto sync_result = invoke_tx.sync_balance_locks(nullptr, &conflicts);
  ASSERT_FALSE(sync_result.has_value());
  EXPECT_EQ(HogDbCode::kConflict, sync_result.error().code());
  ASSERT_EQ(2U, conflicts.size());

  std::set<ContractAddress> expected_addrs{addr_a.get_raw(), addr_b.get_raw()};
  std::set<ContractAddress> actual_addrs;
  for (auto const &c : conflicts) {
    EXPECT_EQ(DbConflictCode::InsufficientFunds, c.reason);
    actual_addrs.insert(c.addr);
  }
  EXPECT_EQ(expected_addrs, actual_addrs);

  invoke_tx.rollback_to_savepoint(0);
}

TEST_F(HogDbTest, ReplayCacheGCPrunesMultipleHeightsAtOnce)
{
  // Seed three distinct expiry heights (3, 5, 8) so the GC at block 7 has to
  // walk past more than one ReplayCacheHeightCount entry: heights 3 and 5
  // expire; height 8 survives.
  //
  // Any intermediate block that touches the replay cache would trigger GC of
  // already-expired heights, so we seed at ascending block numbers
  // (1, 2, 3) where none of the seeded heights are yet expired relative to
  // the seeding block height. This preserves meta == {3:1, 5:1, 8:1} up to
  // the GC trigger at block 7.
  Address addr = make_address(kAddress + 53);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        addr, Uniquifier(3, 100), std::to_underlying(StorageDeltaFlags::None)));
  });
  commit_block_expect_db_hash_matches_full(2, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        addr, Uniquifier(5, 200), std::to_underlying(StorageDeltaFlags::None)));
  });
  commit_block_expect_db_hash_matches_full(3, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        addr, Uniquifier(8, 800), std::to_underlying(StorageDeltaFlags::None)));
  });

  auto replay_meta_before_gc = db_.read_address_replay_cache_meta(addr);
  ASSERT_TRUE(replay_meta_before_gc);
  ASSERT_EQ(3, replay_meta_before_gc->size);
  ASSERT_EQ(3, replay_meta_before_gc->heights.size());
  EXPECT_EQ(3, replay_meta_before_gc->heights[0].height);
  EXPECT_EQ(1, replay_meta_before_gc->heights[0].nonce_count);
  EXPECT_EQ(5, replay_meta_before_gc->heights[1].height);
  EXPECT_EQ(1, replay_meta_before_gc->heights[1].nonce_count);
  EXPECT_EQ(8, replay_meta_before_gc->heights[2].height);
  EXPECT_EQ(1, replay_meta_before_gc->heights[2].nonce_count);

  auto balance_before_gc = db_.read_address_balance(addr);
  ASSERT_TRUE(balance_before_gc);

  // Block 7 adds a single entry at expiry 7. GC must prune heights 3 and 5
  // (2 entries) but keep height 8 (1 entry); the new addition lives at
  // height 7. Net size goes from 3 to 2, so the balance refund equals
  // cost(3) - cost(2) = kReplayCacheCostPerEntry.
  commit_block_expect_db_hash_matches_full(7, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        addr, Uniquifier(7, 700), std::to_underlying(StorageDeltaFlags::None)));
  });

  auto replay_meta_after_gc = db_.read_address_replay_cache_meta(addr);
  ASSERT_TRUE(replay_meta_after_gc);
  ASSERT_EQ(2, replay_meta_after_gc->size);
  ASSERT_EQ(2, replay_meta_after_gc->heights.size());
  EXPECT_EQ(7, replay_meta_after_gc->heights[0].height);
  EXPECT_EQ(1, replay_meta_after_gc->heights[0].nonce_count);
  EXPECT_EQ(8, replay_meta_after_gc->heights[1].height);
  EXPECT_EQ(1, replay_meta_after_gc->heights[1].nonce_count);

  // Pruned heights' data rows are gone; the surviving height-8 data is
  // unchanged.
  EXPECT_FALSE(db_.read_address_replay_cache_data(addr, 3).has_value());
  EXPECT_FALSE(db_.read_address_replay_cache_data(addr, 5).has_value());

  auto height_8_data = db_.read_address_replay_cache_data(addr, 8);
  ASSERT_TRUE(height_8_data);
  ASSERT_EQ(1, height_8_data->nonces.size());
  EXPECT_EQ(800, height_8_data->nonces[0]);

  auto height_7_data = db_.read_address_replay_cache_data(addr, 7);
  ASSERT_TRUE(height_7_data);
  ASSERT_EQ(1, height_7_data->nonces.size());
  EXPECT_EQ(700, height_7_data->nonces[0]);

  auto balance_after_gc = db_.read_address_balance(addr);
  ASSERT_TRUE(balance_after_gc);
  EXPECT_EQ(cost_model_.get_replay_cache_cost(3) -
                cost_model_.get_replay_cache_cost(2),
            *balance_after_gc - *balance_before_gc);
}

TEST_F(HogDbTest, ReplayCacheNonceLifecycleAddThenGCAtExpiryBoundary)
{
  // End-to-end lifecycle for a single nonce:
  //   * added at block 1 with expiry 5,
  //   * still present after a replay-cache touch at block 5 (height == expiry
  //     is NOT pruned; GC uses strict less-than),
  //   * pruned by the first replay-cache touch at block 6 (height < 6).
  Address addr = make_address(kAddress + 54);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        addr, Uniquifier(5, 100), std::to_underlying(StorageDeltaFlags::None)));
  });

  auto meta_after_add = db_.read_address_replay_cache_meta(addr);
  ASSERT_TRUE(meta_after_add);
  ASSERT_EQ(1, meta_after_add->size);
  ASSERT_EQ(1, meta_after_add->heights.size());
  EXPECT_EQ(5, meta_after_add->heights[0].height);
  EXPECT_EQ(1, meta_after_add->heights[0].nonce_count);

  auto data_after_add = db_.read_address_replay_cache_data(addr, 5);
  ASSERT_TRUE(data_after_add);
  ASSERT_EQ(1, data_after_add->nonces.size());
  EXPECT_EQ(100, data_after_add->nonces[0]);

  // Block 5: replay-cache touch at the exact expiry height must not GC the
  // entry. The new addition (expiry 8) lives alongside the original.
  commit_block_expect_db_hash_matches_full(5, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        addr, Uniquifier(8, 200), std::to_underlying(StorageDeltaFlags::None)));
  });

  auto meta_at_expiry = db_.read_address_replay_cache_meta(addr);
  ASSERT_TRUE(meta_at_expiry);
  ASSERT_EQ(2, meta_at_expiry->size);
  ASSERT_EQ(2, meta_at_expiry->heights.size());
  EXPECT_EQ(5, meta_at_expiry->heights[0].height);
  EXPECT_EQ(1, meta_at_expiry->heights[0].nonce_count);
  EXPECT_EQ(8, meta_at_expiry->heights[1].height);
  EXPECT_EQ(1, meta_at_expiry->heights[1].nonce_count);

  auto data_at_expiry = db_.read_address_replay_cache_data(addr, 5);
  ASSERT_TRUE(data_at_expiry);
  ASSERT_EQ(1, data_at_expiry->nonces.size());
  EXPECT_EQ(100, data_at_expiry->nonces[0]);

  // Block 6: first block where the expiry-5 entry is strictly past its
  // expiry. The replay-cache touch triggers GC of the original nonce.
  commit_block_expect_db_hash_matches_full(6, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        addr, Uniquifier(9, 300), std::to_underlying(StorageDeltaFlags::None)));
  });

  auto meta_after_gc = db_.read_address_replay_cache_meta(addr);
  ASSERT_TRUE(meta_after_gc);
  ASSERT_EQ(2, meta_after_gc->size);
  ASSERT_EQ(2, meta_after_gc->heights.size());
  EXPECT_EQ(8, meta_after_gc->heights[0].height);
  EXPECT_EQ(1, meta_after_gc->heights[0].nonce_count);
  EXPECT_EQ(9, meta_after_gc->heights[1].height);
  EXPECT_EQ(1, meta_after_gc->heights[1].nonce_count);

  EXPECT_FALSE(db_.read_address_replay_cache_data(addr, 5).has_value());
}

// Auth data: create then delete matches empty db.
// Creating and then deleting auth data should leave no residual state.
TEST_F(HogDbTest, AuthDataCreateThenDeleteMatchesEmptyDb)
{
  Address addr = make_address(kAddress + 23);

  // Setup identical base state on both databases
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  ErrnoStatus<Directory> dir2 = Directory::open_temporary();
  ASSERT_TRUE(static_cast<bool>(dir2));
  constexpr size_t kHeapSize = 10_MiB;
  auto raw_db2 = Database::open(dir2->get_path(),
                                Database::estimate_heap_size(kHeapSize), 0);
  ASSERT_TRUE(raw_db2);
  HogDbDAO db2(RAMDB(std::move(*raw_db2)));

  ASSERT_TRUE(db2.write_address_balance(addr, 10'000'000));

  // Block 1 on db_: create auth data with nonce config
  {
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, 1,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    AuthDataChangeArgs args{};
    args.new_required_weight = Weight{0};
    ASSERT_TRUE(invoke_tx.request_auth_data(
        addr, args, std::to_underlying(StorageDeltaFlags::None)));

    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
    ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
    ASSERT_TRUE(block_tx.get().commit());
  }

  // Block 2 on db_: delete the auth data
  {
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, 2,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx(block_tx);

    ASSERT_TRUE(invoke_tx.request_deletion(
        make_address_auth_data_item_key(addr),
        std::to_underlying(StorageDeltaFlags::None)));

    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
    ASSERT_TRUE(block_tx.get().close(StorageLongHash{}));
    ASSERT_TRUE(block_tx.get().commit());
  }

  // db2 has no auth operations — hashes should match
  StorageLongHash created_then_deleted_hash = db_.compute_full_db_hash();
  StorageLongHash empty_hash = db2.compute_full_db_hash();
  EXPECT_EQ(created_then_deleted_hash, empty_hash)
      << "Auth data create-then-delete should leave no residual state";
}

// Auth data: create then modify hash correctness.
// Incremental hash matches full hash after create and then modify.
TEST_F(HogDbTest, AuthDataCreateThenModifyHashCorrectness)
{
  Address addr = make_address(kAddress + 24);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  // Block 1: create auth data with required weight
  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    AuthDataChangeArgs args{};
    args.new_required_weight = Weight{0};
    ASSERT_TRUE(invoke_tx.request_auth_data(
        addr, args, std::to_underlying(StorageDeltaFlags::None)));
  });

  // Block 2: modify auth data by adding a public key signer
  commit_block_expect_db_hash_matches_full(2, [&](InvokeTX &invoke_tx) {
    AuthDataChangeArgs args{};
    PublicKey key;
    key.ed25519().fill(0x42);
    args.auth_data_change_signers.push_back(AuthDataChangeSigner{
        .public_key_id = 0,
        .public_key = x23::Ptr<PublicKeyConfig>(
            new PublicKeyConfig{.key = key, .max_weight = 100})});
    ASSERT_TRUE(invoke_tx.request_auth_data(
        addr, args, std::to_underlying(StorageDeltaFlags::None)));
  });
}

// BugHunt: Delete a bytestring then create an NNInt128 at the same key
// in a single InvokeTX. The exclusive lock type change must be correctly
// reflected in the incremental hash.
TEST_F(HogDbTest, TypeChangeByteToNNIntSameInvokeTX)
{
  Address addr = make_address(kAddress + 30);
  ItemKey data_key = make_key(kAddress + 30, 1);
  setup_contract_address(addr);

  // Block 1: write a bytestring
  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    std::string data("some bytestring data");
    ASSERT_TRUE(
        invoke_tx.request_bytes(data_key, std::as_bytes(std::span(data)),
                                std::to_underlying(StorageDeltaFlags::None)));
  });

  // Block 2: delete the bytestring and create an NNInt128 at the same key
  // This triggers an exclusive lock due to type change within one InvokeTX
  commit_block_expect_db_hash_matches_full(2, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_deletion(
        data_key, std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.request_nnint128(
        data_key, 0, 42, std::to_underlying(StorageDeltaFlags::None)));
  });
}

// BugHunt: Delete a bytestring then create an RCQ at the same key within one
// InvokeTX. Tests exclusive lock type change to RCQ which has complex
// multi-key hashing (metadata + blocks).
TEST_F(HogDbTest, TypeChangeBytesToRCQSameInvokeTX)
{
  Address addr = make_address(kAddress + 32);
  ItemKey data_key = make_key(kAddress + 32, 1);
  setup_contract_address(addr);

  // Block 1: write a bytestring
  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    std::string data("bytestring to replace with RCQ");
    ASSERT_TRUE(
        invoke_tx.request_bytes(data_key, std::as_bytes(std::span(data)),
                                std::to_underlying(StorageDeltaFlags::None)));
  });

  // Block 2: delete the bytestring and create an RCQ at the same key
  commit_block_expect_db_hash_matches_full(2, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_deletion(
        data_key, std::to_underlying(StorageDeltaFlags::None)));
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{0x01});
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        data_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
  });
}

// BugHunt: Two InvokeTXs in the same block each adding an NNInt128 delta
// to the same key. Tests concurrent NNInt128 modifications in one block.
TEST_F(HogDbTest, TwoInvokeTXsSameNNInt128Key)
{
  Address addr = make_address(kAddress + 33);
  ItemKey data_key = make_key(kAddress + 33, 1);
  setup_contract_address(addr);

  // Block 1: two InvokeTXs both modify the same NNInt128
  {
    StorageLongHash base_hash = db_.compute_full_db_hash();

    BlockHeight height = 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());

    // First InvokeTX: add 100
    {
      InvokeTX invoke_tx(block_tx);
      ASSERT_TRUE(invoke_tx.request_nnint128(
          data_key, 0, 100, std::to_underlying(StorageDeltaFlags::None)));
      ASSERT_TRUE(invoke_tx.sync_balance_locks());
      ASSERT_TRUE(invoke_tx.commit());
    }

    // Second InvokeTX: add 200 more
    ASSERT_TRUE(block_tx.try_acquire_reference());
    {
      InvokeTX invoke_tx(block_tx);
      ASSERT_TRUE(invoke_tx.request_nnint128(
          data_key, 200, std::to_underlying(StorageDeltaFlags::None)));
      ASSERT_TRUE(invoke_tx.sync_balance_locks());
      ASSERT_TRUE(invoke_tx.commit());
    }

    auto hash_result = block_tx.get().close(base_hash);
    ASSERT_TRUE(hash_result.has_value());
    StorageLongHash incremental_hash = *hash_result;
    ASSERT_TRUE(block_tx.get().commit());

    StorageLongHash full_hash = db_.compute_full_db_hash();
    EXPECT_EQ(incremental_hash, full_hash)
        << "Two InvokeTXs modifying same NNInt128 should produce matching hash";
  }
}

TEST_F(HogDbTest, CachedItemLocksSurviveSavepointsAndReuse)
{
  Address addr = make_address(kAddress);
  ItemKey key = make_item_key(addr, 0);
  setup_contract_address(addr);
  constexpr auto kNoFlags = std::to_underlying(StorageDeltaFlags::None);
  constexpr unsigned int kDepth = 8;
  StorageLongHash base_hash = db_.compute_full_db_hash();

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(block_tx.try_acquire_reference());
  {
    InvokeTX tx(block_tx);
    ASSERT_TRUE(tx.request_nnint128(key, 0, 10, kNoFlags));
    ASSERT_TRUE(tx.sync_balance_locks());

    // Grow both item and balance version vectors, carrying their handles
    // through reallocations. Each child also introduces a new item lock.
    for (unsigned int depth = 1; depth <= kDepth; ++depth) {
      tx.create_savepoint();
      ASSERT_TRUE(tx.request_nnint128(key, 0, 10 + depth, kNoFlags));
      ASSERT_TRUE(
          tx.request_nnint128(make_item_key(addr, depth), 0, depth, kNoFlags));
      ASSERT_TRUE(tx.sync_balance_locks());
    }

    // Restore the root item's reservation and completely release each child
    // item, including when rollback erases the version holding its handle.
    tx.rollback_to_savepoint(0);
    auto value = tx.read_nnint128(key);
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(*value, 10);
    EXPECT_EQ(tx.change_entry_count_for_testing(), 2U); // item and balance
    for (unsigned int depth = 1; depth <= kDepth; ++depth) {
      auto missing = tx.read_nnint128(make_item_key(addr, depth));
      ASSERT_FALSE(missing.has_value());
      EXPECT_EQ(missing.error().code(), HogDbCode::kNotFound);
    }

    // Modify at the same depth, then abort using the retained handles.
    ASSERT_TRUE(tx.request_nnint128(key, 0, 20, kNoFlags));
    ASSERT_TRUE(tx.sync_balance_locks());
    tx.abort();
    EXPECT_EQ(tx.change_entry_count_for_testing(), 0U);

    // Reacquire the same map entries after abort reset their lock contents,
    // and commit through the newly retained handles.
    ASSERT_TRUE(tx.request_nnint128(key, 0, 30, kNoFlags));
    ASSERT_TRUE(tx.sync_balance_locks());
    ASSERT_TRUE(tx.commit());
  }

  auto hash = block_tx.get().close(base_hash);
  ASSERT_TRUE(hash.has_value());
  ASSERT_TRUE(block_tx.get().commit());
  EXPECT_EQ(*hash, db_.compute_full_db_hash());
  auto value = db_.read_nnint128(key);
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(*value, 30);
  for (unsigned int depth = 1; depth <= kDepth; ++depth) {
    auto missing = db_.read_nnint128(make_item_key(addr, depth));
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().code(), HogDbCode::kNotFound);
  }
}

// BugHunt: RCQ insert and partial current-block consume in the same block.
// Entries are inserted AND some consumed via current_block_consumed.
TEST_F(HogDbTest, RCQInsertAndCurrentBlockConsumeSameBlock)
{
  Address addr = make_address(kAddress + 34);
  ItemKey rcq_key = make_key(kAddress + 34, 1);
  setup_contract_address(addr);

  // Block 1: insert some entries
  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{0x01});
    delta.insert.added_entries.push_back(QueueEntry{0x02});
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
  });

  // Block 2: insert new entries AND consume some current-block entries
  commit_block_expect_db_hash_matches_full(2, [&](InvokeTX &invoke_tx) {
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{0x10});
    delta.insert.added_entries.push_back(QueueEntry{0x20});
    delta.insert.added_entries.push_back(QueueEntry{0x30});
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    delta.consume.delta()->past_block_consume.max_fully_consumed_block_number =
        0;
    delta.consume.delta()->past_block_consume.partial_consumed_number = 0;
    // Consume one of the current block entries
    delta.consume.delta()->current_block_consumed.push_back(QueueEntry{0x20});
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
  });
}

// Duplicate inserts with a single same-block consume must leave the surplus
// copies behind.
TEST_F(HogDbTest, RCQPartialDuplicateCurrentBlockConsume)
{
  Address addr = make_address(kAddress + 36);
  ItemKey rcq_key = make_key(kAddress + 36, 1);
  setup_contract_address(addr);

  // Insert 0x07 three times, interleaved with other values in an order that is
  // neither sorted nor consumed-entries-first, then consume a single 0x07.
  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{0x09});
    delta.insert.added_entries.push_back(QueueEntry{0x07});
    delta.insert.added_entries.push_back(QueueEntry{0x07});
    delta.insert.added_entries.push_back(QueueEntry{0x01});
    delta.insert.added_entries.push_back(QueueEntry{0x07});
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    delta.consume.delta()->past_block_consume.max_fully_consumed_block_number =
        0;
    delta.consume.delta()->past_block_consume.partial_consumed_number = 0;
    delta.consume.delta()->current_block_consumed.push_back(QueueEntry{0x07});
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
  });

  auto block_result = db_.read_retrocausal_queue_block(rcq_key, 1);
  ASSERT_TRUE(block_result.has_value());

  // One 0x07 was consumed and two remain; blocks are stored sorted.
  const std::vector<QueueEntry> expected{QueueEntry{0x01}, QueueEntry{0x07},
                                         QueueEntry{0x07}, QueueEntry{0x09}};
  ASSERT_EQ(block_result->entries.size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(block_result->entries[i], expected[i]) << "entry " << i;
  }

  auto meta_result = db_.read_retrocausal_queue_metadata(rcq_key);
  ASSERT_TRUE(meta_result.has_value());
  EXPECT_EQ(meta_result->live_entries, expected.size());
}

// BugHunt: RCQ consume all past blocks AND all current block entries.
// Everything inserted in this block is also consumed, plus past blocks.
TEST_F(HogDbTest, RCQConsumeAllPastAndCurrentEntries)
{
  Address addr = make_address(kAddress + 35);
  ItemKey rcq_key = make_key(kAddress + 35, 1);
  setup_contract_address(addr);

  // Block 1: insert entries
  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{0x01});
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
  });

  // Block 2: insert new entries, consume all past blocks, consume all current
  // block entries. Net effect: RCQ should be empty.
  commit_block_expect_db_hash_matches_full(2, [&](InvokeTX &invoke_tx) {
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{0xAA});
    delta.insert.added_entries.push_back(QueueEntry{0xBB});
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    delta.consume.delta()->past_block_consume.max_fully_consumed_block_number =
        1;
    delta.consume.delta()->past_block_consume.partial_consumed_number = 0;
    // Consume ALL current block entries
    delta.consume.delta()->current_block_consumed.push_back(QueueEntry{0xAA});
    delta.consume.delta()->current_block_consumed.push_back(QueueEntry{0xBB});
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
  });
}

// A replace delta consumes every committed entry without the executor naming
// the past-block position: HogDb resolves it from the committed metadata and
// prunes the old blocks.
TEST_F(HogDbTest, RCQReplaceConsumesCommittedQueue)
{
  Address addr = make_address(kAddress + 77390);
  ItemKey rcq_key = make_key(kAddress + 77390, 1);
  setup_contract_address(addr);

  for (size_t i = 1; i <= 2; i++) {
    commit_block_expect_db_hash_matches_full(i, [&](InvokeTX &invoke_tx) {
      RetrocausalQueueDelta delta;
      delta.insert.added_entries.push_back(QueueEntry{static_cast<uint8_t>(i)});
      delta.insert.added_entries.push_back(
          QueueEntry{static_cast<uint8_t>(i + 0x10)});
      ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
          rcq_key, std::move(delta),
          std::to_underlying(StorageDeltaFlags::None)));
    });
  }

  // Leave block 1 partially consumed.
  commit_block_expect_db_hash_matches_full(3, [&](InvokeTX &invoke_tx) {
    RetrocausalQueueDelta delta;
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    delta.consume.delta()->past_block_consume.partial_consumed_number = 1;
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
  });

  commit_block_expect_db_hash_matches_full(4, [&](InvokeTX &invoke_tx) {
    RetrocausalQueueDelta delta;
    delta.consume.status(RetrocausalQueueConsume::kRcqReplace);
    delta.insert.added_entries.push_back(QueueEntry{0xCC});
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
  });

  auto meta = db_.read_retrocausal_queue_metadata(rcq_key);
  ASSERT_TRUE(meta.has_value());
  EXPECT_EQ(meta->live_entries, 1);
  EXPECT_EQ(meta->consume_state.max_fully_consumed_block_number, 2);
  EXPECT_EQ(meta->consume_state.partial_consumed_number, 0);
  EXPECT_EQ(meta->max_live_block_num, 3);
  EXPECT_FALSE(db_.read_retrocausal_queue_block(rcq_key, 1).has_value());
  EXPECT_FALSE(db_.read_retrocausal_queue_block(rcq_key, 2).has_value());
  auto block = db_.read_retrocausal_queue_block(rcq_key, 3);
  ASSERT_TRUE(block.has_value());
  ASSERT_EQ(block->entries.size(), 1);
  EXPECT_EQ(block->entries[0], QueueEntry{0xCC});
}

// Replacing a queue that still has live entries consumes them, so it takes the
// block's single consumer slot even though the delta carries no consume.
TEST_F(HogDbTest, RCQReplaceOfNonEmptyQueueIsTheConsumer)
{
  Address addr = make_address(kAddress + 77391);
  ItemKey rcq_key = make_key(kAddress + 77391, 1);
  setup_contract_address(addr);

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{0x01});
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
  });

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 2,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(block_tx.try_acquire_reference());
  {
    InvokeTX invoke_tx(block_tx);
    RetrocausalQueueDelta delta;
    delta.consume.status(RetrocausalQueueConsume::kRcqReplace);
    delta.insert.added_entries.push_back(QueueEntry{0x02});
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
  }

  ASSERT_TRUE(block_tx.try_acquire_reference());
  {
    InvokeTX invoke_tx(block_tx);
    RetrocausalQueueDelta delta;
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    delta.consume.delta()->past_block_consume.max_fully_consumed_block_number =
        1;
    auto r = invoke_tx.request_retrocausal_queue(rcq_key, std::move(delta),
                                                 std::to_underlying(
                                                     StorageDeltaFlags::None));
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(HogDbCode::kConflict, r.error().code());
    invoke_tx.abort();
  }
}

// With nothing committed at the key, a replace consumes nothing and leaves the
// consumer slot to another transaction.
TEST_F(HogDbTest, RCQReplaceOfEmptyKeyIsNotTheConsumer)
{
  Address addr = make_address(kAddress + 77392);
  ItemKey rcq_key = make_key(kAddress + 77392, 1);
  setup_contract_address(addr);

  StorageLongHash base_hash = db_.compute_full_db_hash();
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(block_tx.try_acquire_reference());
  {
    InvokeTX invoke_tx(block_tx);
    RetrocausalQueueDelta delta;
    delta.consume.status(RetrocausalQueueConsume::kRcqReplace);
    delta.insert.added_entries.push_back(QueueEntry{0x01});
    delta.insert.added_entries.push_back(QueueEntry{0x02});
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
  }

  ASSERT_TRUE(block_tx.try_acquire_reference());
  {
    InvokeTX invoke_tx(block_tx);
    RetrocausalQueueDelta delta;
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    delta.consume.delta()->current_block_consumed.push_back(QueueEntry{0x01});
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.sync_balance_locks());
    ASSERT_TRUE(invoke_tx.commit());
  }

  auto hash_result = block_tx.get().close(base_hash);
  ASSERT_TRUE(hash_result.has_value());
  ASSERT_TRUE(block_tx.get().commit());
  EXPECT_EQ(*hash_result, db_.compute_full_db_hash());

  auto meta = db_.read_retrocausal_queue_metadata(rcq_key);
  ASSERT_TRUE(meta.has_value());
  EXPECT_EQ(meta->live_entries, 1);
}

// BugHunt: Delete RCQ with multiple blocks (explicit deletion).
// The deletion lock must remove all RCQ blocks AND metadata from the hash.
TEST_F(HogDbTest, DeleteRCQWithMultipleBlocks)
{
  Address addr = make_address(kAddress + 38);
  ItemKey rcq_key = make_key(kAddress + 38, 1);
  setup_contract_address(addr);

  // Block 1-3: insert entries across multiple blocks
  for (size_t i = 1; i <= 3; i++) {
    commit_block_expect_db_hash_matches_full(i, [&](InvokeTX &invoke_tx) {
      RetrocausalQueueDelta delta;
      delta.insert.added_entries.push_back(QueueEntry{static_cast<uint8_t>(i)});
      ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
          rcq_key, std::move(delta),
          std::to_underlying(StorageDeltaFlags::None)));
    });
  }

  // Block 4: explicitly delete the RCQ (all 3 blocks + metadata)
  commit_block_expect_db_hash_matches_full(4, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_deletion(
        rcq_key, std::to_underlying(StorageDeltaFlags::None)));
  });
}

// BugHunt: Two InvokeTXs in the same block both adding entries to the same RCQ.
// The combined block must be correctly reflected in the incremental hash.
TEST_F(HogDbTest, TwoInvokeTXsSameRCQ)
{
  Address addr = make_address(kAddress + 41);
  ItemKey rcq_key = make_key(kAddress + 41, 1);
  setup_contract_address(addr);

  {
    StorageLongHash base_hash = db_.compute_full_db_hash();

    BlockHeight height = 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());

    // First InvokeTX: insert entries
    {
      InvokeTX invoke_tx(block_tx);
      RetrocausalQueueDelta delta;
      delta.insert.added_entries.push_back(QueueEntry{0x01});
      delta.insert.added_entries.push_back(QueueEntry{0x02});
      ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
          rcq_key, std::move(delta),
          std::to_underlying(StorageDeltaFlags::None)));
      ASSERT_TRUE(invoke_tx.sync_balance_locks());
      ASSERT_TRUE(invoke_tx.commit());
    }

    // Second InvokeTX: insert more entries
    ASSERT_TRUE(block_tx.try_acquire_reference());
    {
      InvokeTX invoke_tx(block_tx);
      RetrocausalQueueDelta delta;
      delta.insert.added_entries.push_back(QueueEntry{0x03});
      ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
          rcq_key, std::move(delta),
          std::to_underlying(StorageDeltaFlags::None)));
      ASSERT_TRUE(invoke_tx.sync_balance_locks());
      ASSERT_TRUE(invoke_tx.commit());
    }

    auto hash_result = block_tx.get().close(base_hash);
    ASSERT_TRUE(hash_result.has_value());
    StorageLongHash incremental_hash = *hash_result;
    ASSERT_TRUE(block_tx.get().commit());

    StorageLongHash full_hash = db_.compute_full_db_hash();
    EXPECT_EQ(incremental_hash, full_hash)
        << "Two InvokeTXs adding to same RCQ should produce matching hash";
  }
}

// BugHunt: RCQ partial past block consumption. Consume some entries from a
// past block but not all, leaving partial_consumed_number > 0.
TEST_F(HogDbTest, RCQPartialPastBlockConsumption)
{
  Address addr = make_address(kAddress + 42);
  ItemKey rcq_key = make_key(kAddress + 42, 1);
  setup_contract_address(addr);

  // Block 1: insert 3 entries into the first block
  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{0x01});
    delta.insert.added_entries.push_back(QueueEntry{0x02});
    delta.insert.added_entries.push_back(QueueEntry{0x03});
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
  });

  // Block 2: partially consume block 1 (2 of 3 entries) and insert new entries
  commit_block_expect_db_hash_matches_full(2, [&](InvokeTX &invoke_tx) {
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{0x10});
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    delta.consume.delta()->past_block_consume.max_fully_consumed_block_number =
        0;
    delta.consume.delta()->past_block_consume.partial_consumed_number = 2;
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
  });

  // Block 3: consume the remaining entry from block 1
  commit_block_expect_db_hash_matches_full(3, [&](InvokeTX &invoke_tx) {
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{0x20});
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    delta.consume.delta()->past_block_consume.max_fully_consumed_block_number =
        1;
    delta.consume.delta()->past_block_consume.partial_consumed_number = 0;
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
  });
}

// BugHunt: Multiple replay cache nonces from different InvokeTXs in the
// same block for the same address. Tests concurrent replay cache lock.
TEST_F(HogDbTest, TwoInvokeTXsSameReplayCache)
{
  Address addr = make_address(kAddress + 45);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  {
    StorageLongHash base_hash = db_.compute_full_db_hash();

    BlockHeight height = 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());

    // First InvokeTX: add nonce
    {
      InvokeTX invoke_tx(block_tx);
      ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
          addr, Uniquifier(3, 100),
          std::to_underlying(StorageDeltaFlags::None)));
      ASSERT_TRUE(invoke_tx.sync_balance_locks());
      ASSERT_TRUE(invoke_tx.commit());
    }

    // Second InvokeTX: add another nonce at same height
    ASSERT_TRUE(block_tx.try_acquire_reference());
    {
      InvokeTX invoke_tx(block_tx);
      ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
          addr, Uniquifier(3, 200),
          std::to_underlying(StorageDeltaFlags::None)));
      ASSERT_TRUE(invoke_tx.sync_balance_locks());
      ASSERT_TRUE(invoke_tx.commit());
    }

    auto hash_result = block_tx.get().close(base_hash);
    ASSERT_TRUE(hash_result.has_value());
    StorageLongHash incremental_hash = *hash_result;
    ASSERT_TRUE(block_tx.get().commit());

    StorageLongHash full_hash = db_.compute_full_db_hash();
    EXPECT_EQ(incremental_hash, full_hash)
        << "Two InvokeTXs adding nonces to same replay cache should match";
  }
}

// BugHunt: RCQ insert in one InvokeTX, consume (including current block
// entries) in a different InvokeTX within the same block. This tests the
// interaction between concurrent insertion and consumption.
TEST_F(HogDbTest, RCQInsertThenConsumeCurrentBlockDiffInvokeTX)
{
  Address addr = make_address(kAddress + 49);
  ItemKey rcq_key = make_key(kAddress + 49, 1);
  setup_contract_address(addr);

  // Block 1: insert some base entries
  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{0x01});
    ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
        rcq_key, std::move(delta),
        std::to_underlying(StorageDeltaFlags::None)));
  });

  // Block 2: two InvokeTXs - one inserts, other consumes (including current
  // block)
  {
    StorageLongHash base_hash = db_.compute_full_db_hash();

    BlockHeight height = 2;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());

    // First InvokeTX: insert entries
    {
      InvokeTX invoke_tx(block_tx);
      RetrocausalQueueDelta delta;
      delta.insert.added_entries.push_back(QueueEntry{0xAA});
      delta.insert.added_entries.push_back(QueueEntry{0xBB});
      ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
          rcq_key, std::move(delta),
          std::to_underlying(StorageDeltaFlags::None)));
      ASSERT_TRUE(invoke_tx.sync_balance_locks());
      ASSERT_TRUE(invoke_tx.commit());
    }

    // Second InvokeTX: consume past block + current block entry
    ASSERT_TRUE(block_tx.try_acquire_reference());
    {
      InvokeTX invoke_tx(block_tx);
      RetrocausalQueueDelta delta;
      delta.insert.added_entries.push_back(QueueEntry{0xCC});
      delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
      delta.consume.delta()
          ->past_block_consume.max_fully_consumed_block_number = 1;
      delta.consume.delta()->past_block_consume.partial_consumed_number = 0;
      delta.consume.delta()->current_block_consumed.push_back(QueueEntry{0xAA});
      ASSERT_TRUE(invoke_tx.request_retrocausal_queue(
          rcq_key, std::move(delta),
          std::to_underlying(StorageDeltaFlags::None)));
      ASSERT_TRUE(invoke_tx.sync_balance_locks());
      ASSERT_TRUE(invoke_tx.commit());
    }

    auto hash_result = block_tx.get().close(base_hash);
    ASSERT_TRUE(hash_result.has_value());
    StorageLongHash incremental_hash = *hash_result;
    ASSERT_TRUE(block_tx.get().commit());

    StorageLongHash full_hash = db_.compute_full_db_hash();
    EXPECT_EQ(incremental_hash, full_hash)
        << "RCQ insert then consume current block in different InvokeTXs";
  }
}

// Regression for #1458: aborting the only reservation on a fresh expiry
// height must not leave phantom zero-count metadata or an empty data row.
TEST_F(HogDbTest, AbortedFreshHeightDoesNotPersistEmptyReplayCacheHeight)
{
  Address addr = make_address(kAddress + 53);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  {
    StorageLongHash base_hash = db_.compute_full_db_hash();

    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, 1,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));

    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx_a(block_tx);
    ASSERT_TRUE(invoke_tx_a.request_consume_uniquifier(
        addr, Uniquifier(99999, 100),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx_a.sync_balance_locks());

    ASSERT_TRUE(block_tx.try_acquire_reference());
    {
      InvokeTX invoke_tx_b(block_tx);
      ASSERT_TRUE(invoke_tx_b.request_consume_uniquifier(
          addr, Uniquifier(3, 200),
          std::to_underlying(StorageDeltaFlags::None)));
      ASSERT_TRUE(invoke_tx_b.sync_balance_locks());
      ASSERT_TRUE(invoke_tx_b.commit());
    }

    invoke_tx_a.abort();

    auto hash_result = block_tx.get().close(base_hash);
    ASSERT_TRUE(hash_result.has_value());
    ASSERT_TRUE(block_tx.get().commit());
  }

  auto meta = db_.read_address_replay_cache_meta(addr);
  ASSERT_TRUE(meta);
  EXPECT_EQ(1, meta->size);
  ASSERT_EQ(1U, meta->heights.size());
  EXPECT_EQ(3, meta->heights[0].height);
  EXPECT_EQ(1U, meta->heights[0].nonce_count);

  auto committed_data = db_.read_address_replay_cache_data(addr, 3);
  ASSERT_TRUE(committed_data);
  ASSERT_EQ(1U, committed_data->nonces.size());
  EXPECT_EQ(200U, committed_data->nonces[0]);

  EXPECT_FALSE(db_.read_address_replay_cache_data(addr, 99999).has_value());
}

// The phantom must stay absent after a subsequent block reloads and
// rewrites the address's replay-cache metadata.
TEST_F(HogDbTest, AbortedFreshHeightStaysAbsentInNextBlock)
{
  Address addr = make_address(kAddress + 54);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  {
    StorageLongHash base_hash = db_.compute_full_db_hash();

    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, 1,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));

    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx_a(block_tx);
    ASSERT_TRUE(invoke_tx_a.request_consume_uniquifier(
        addr, Uniquifier(99999, 100),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx_a.sync_balance_locks());

    ASSERT_TRUE(block_tx.try_acquire_reference());
    {
      InvokeTX invoke_tx_b(block_tx);
      ASSERT_TRUE(invoke_tx_b.request_consume_uniquifier(
          addr, Uniquifier(3, 200),
          std::to_underlying(StorageDeltaFlags::None)));
      ASSERT_TRUE(invoke_tx_b.sync_balance_locks());
      ASSERT_TRUE(invoke_tx_b.commit());
    }

    invoke_tx_a.abort();

    auto hash_result = block_tx.get().close(base_hash);
    ASSERT_TRUE(hash_result.has_value());
    ASSERT_TRUE(block_tx.get().commit());
  }

  // Block 2 touches the replay cache on the same address for a different
  // fresh expiry height. Forces the lock to reload metadata from DB and
  // re-stage it — any leaked 99999 entry would be carried forward here.
  commit_block_expect_db_hash_matches_full(2, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_consume_uniquifier(
        addr, Uniquifier(77777, 900),
        std::to_underlying(StorageDeltaFlags::None)));
  });

  auto meta = db_.read_address_replay_cache_meta(addr);
  ASSERT_TRUE(meta);
  EXPECT_EQ(2, meta->size);
  ASSERT_EQ(2U, meta->heights.size());
  EXPECT_EQ(3, meta->heights[0].height);
  EXPECT_EQ(1U, meta->heights[0].nonce_count);
  EXPECT_EQ(77777, meta->heights[1].height);
  EXPECT_EQ(1U, meta->heights[1].nonce_count);

  EXPECT_FALSE(db_.read_address_replay_cache_data(addr, 99999).has_value());
}

// Positive control: aborting one of two reservations on the same fresh
// expiry height must NOT remove the height — only the aborted nonce.
TEST_F(HogDbTest, AbortedOneOfTwoFreshReservationsKeepsFreshHeight)
{
  Address addr = make_address(kAddress + 55);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  {
    StorageLongHash base_hash = db_.compute_full_db_hash();

    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, 1,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));

    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX invoke_tx_a(block_tx);
    ASSERT_TRUE(invoke_tx_a.request_consume_uniquifier(
        addr, Uniquifier(99999, 100),
        std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx_a.sync_balance_locks());

    ASSERT_TRUE(block_tx.try_acquire_reference());
    {
      InvokeTX invoke_tx_b(block_tx);
      ASSERT_TRUE(invoke_tx_b.request_consume_uniquifier(
          addr, Uniquifier(99999, 200),
          std::to_underlying(StorageDeltaFlags::None)));
      ASSERT_TRUE(invoke_tx_b.sync_balance_locks());
      ASSERT_TRUE(invoke_tx_b.commit());
    }

    invoke_tx_a.abort();

    auto hash_result = block_tx.get().close(base_hash);
    ASSERT_TRUE(hash_result.has_value());
    ASSERT_TRUE(block_tx.get().commit());
  }

  auto meta = db_.read_address_replay_cache_meta(addr);
  ASSERT_TRUE(meta);
  EXPECT_EQ(1, meta->size);
  ASSERT_EQ(1U, meta->heights.size());
  EXPECT_EQ(99999, meta->heights[0].height);
  EXPECT_EQ(1U, meta->heights[0].nonce_count);

  auto data = db_.read_address_replay_cache_data(addr, 99999);
  ASSERT_TRUE(data);
  ASSERT_EQ(1U, data->nonces.size());
  EXPECT_EQ(200U, data->nonces[0]);
}

// Strongest regression: a block that reserves-and-aborts a fresh expiry
// height must leave the DB in a state bit-identical to a block that never
// attempted the aborted reservation at all.
TEST_F(HogDbTest, AbortedFreshHeightHashEquivalentToCleanBlock)
{
  auto run_scenario = [&](bool include_aborted_attempt) -> StorageLongHash {
    ErrnoStatus<Directory> dir = Directory::open_temporary();
    EXPECT_TRUE(static_cast<bool>(dir));
    constexpr size_t kHeapSize = 10_MiB;
    DBStatus<std::unique_ptr<Database>> db =
        Database::open(dir->get_path(), Database::estimate_heap_size(kHeapSize),
                       0);
    EXPECT_TRUE(db);
    HogDbDAO dao(RAMDB(std::move(*db)));

    Address addr = make_address(kAddress + 56);
    EXPECT_TRUE(dao.write_address_balance(addr, 10'000'000));

    StorageLongHash base_hash = dao.compute_full_db_hash();

    PerThreadARC<BlockTX> block_tx(
        dao, cost_model_, background_commit_worker_, 1,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));

    if (include_aborted_attempt) {
      EXPECT_TRUE(block_tx.try_acquire_reference());
      InvokeTX invoke_tx_a(block_tx);
      EXPECT_TRUE(invoke_tx_a.request_consume_uniquifier(
          addr, Uniquifier(99999, 100),
          std::to_underlying(StorageDeltaFlags::None)));
      EXPECT_TRUE(invoke_tx_a.sync_balance_locks());

      EXPECT_TRUE(block_tx.try_acquire_reference());
      {
        InvokeTX invoke_tx_b(block_tx);
        EXPECT_TRUE(invoke_tx_b.request_consume_uniquifier(
            addr, Uniquifier(3, 200),
            std::to_underlying(StorageDeltaFlags::None)));
        EXPECT_TRUE(invoke_tx_b.sync_balance_locks());
        EXPECT_TRUE(invoke_tx_b.commit());
      }

      invoke_tx_a.abort();
    }
    else {
      EXPECT_TRUE(block_tx.try_acquire_reference());
      InvokeTX invoke_tx(block_tx);
      EXPECT_TRUE(invoke_tx.request_consume_uniquifier(
          addr, Uniquifier(3, 200),
          std::to_underlying(StorageDeltaFlags::None)));
      EXPECT_TRUE(invoke_tx.sync_balance_locks());
      EXPECT_TRUE(invoke_tx.commit());
    }

    auto hash_result = block_tx.get().close(base_hash);
    EXPECT_TRUE(hash_result.has_value());
    EXPECT_TRUE(block_tx.get().commit());

    return dao.compute_full_db_hash();
  };

  StorageLongHash hash_with_aborted = run_scenario(true);
  StorageLongHash hash_without_aborted = run_scenario(false);
  EXPECT_EQ(hash_with_aborted, hash_without_aborted);
}

TEST_F(HogDbTest, ReleaseBalanceRefundOnFreshAddressCrossTx)
{
  Address addr = make_address(kAddress + 99);
  ItemKey rcq_key = make_key(kAddress + 99, 1);

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  // T1: fund the fresh address and insert RCQ entries
  ASSERT_TRUE(block_tx.try_acquire_reference());
  {
    InvokeTX itx(block_tx);
    ASSERT_TRUE(
        itx.request_nnint128(make_address_balance_item_key(addr), 100'000,
                             std::to_underlying(StorageDeltaFlags::None)));

    RetrocausalQueueDelta delta;
    for (uint8_t i = 0; i < 10; ++i) {
      delta.insert.added_entries.push_back(QueueEntry{i});
    }
    ASSERT_TRUE(itx.request_retrocausal_queue(rcq_key, std::move(delta),
                                              std::to_underlying(
                                                  StorageDeltaFlags::None)));

    ASSERT_TRUE(itx.sync_balance_locks());
    ASSERT_TRUE(itx.commit());
  }

  // T2: consume RCQ entries, producing a small storage refund
  ASSERT_TRUE(block_tx.try_acquire_reference());
  {
    InvokeTX itx(block_tx);
    RetrocausalQueueDelta delta;
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    for (uint8_t i = 0; i < 5; ++i) {
      delta.consume.delta()->current_block_consumed.push_back(QueueEntry{i});
    }
    ASSERT_TRUE(itx.request_retrocausal_queue(rcq_key, std::move(delta),
                                              std::to_underlying(
                                                  StorageDeltaFlags::None)));
    ASSERT_TRUE(itx.sync_balance_locks());

    // Before the fix, this throws std::runtime_error("failed to lock balance")
    ASSERT_TRUE(itx.commit());
  }
}

TEST_F(HogDbTest, ReleaseBalanceRefundOnFreshAddressSameTx)
{
  Address addr = make_address(kAddress + 100);
  ItemKey rcq_key = make_key(kAddress + 100, 1);

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  // Single tx: fund address, insert RCQ entries, then add a consume in the
  // same invocation via a child frame. The cumulative delta (inserts + consume)
  // narrows the RCQ reservation, producing a refund at commit time when the
  // conservative lock overestimates the actual cost. Without two-phase commit
  // ordering, the RCQ key may be committed before the balance key, hitting
  // kUncommitted state.
  ASSERT_TRUE(block_tx.try_acquire_reference());
  {
    InvokeTX itx(block_tx);
    ASSERT_TRUE(
        itx.request_nnint128(make_address_balance_item_key(addr), 100'000,
                             std::to_underlying(StorageDeltaFlags::None)));

    RetrocausalQueueDelta insert_delta;
    for (uint8_t i = 0; i < 10; ++i) {
      insert_delta.insert.added_entries.push_back(QueueEntry{i});
    }
    ASSERT_TRUE(itx.request_retrocausal_queue(rcq_key, std::move(insert_delta),
                                              std::to_underlying(
                                                  StorageDeltaFlags::None)));

    ASSERT_TRUE(itx.sync_balance_locks());

    // Child frame: cumulative delta keeps all inserts and adds a consume.
    // narrow() requires the new delta to be a superset of the earlier one.
    [[maybe_unused]] int sp = itx.create_savepoint();

    RetrocausalQueueDelta cumulative_delta;
    for (uint8_t i = 0; i < 10; ++i) {
      cumulative_delta.insert.added_entries.push_back(QueueEntry{i});
    }
    cumulative_delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    for (uint8_t i = 0; i < 5; ++i) {
      cumulative_delta.consume.delta()->current_block_consumed.push_back(
          QueueEntry{i});
    }
    ASSERT_TRUE(itx.request_retrocausal_queue(rcq_key,
                                              std::move(cumulative_delta),
                                              std::to_underlying(
                                                  StorageDeltaFlags::None)));
    ASSERT_TRUE(itx.sync_balance_locks());

    ASSERT_TRUE(itx.commit());
  }
}

TEST(InvokeTxKeyTest, HashAndEquality)
{
  hogd::InvokeTxKey k1{.block_tx_id = 17, .invoke_tx_id = 29};
  hogd::InvokeTxKey k2{.block_tx_id = 17, .invoke_tx_id = 29};
  hogd::InvokeTxKey k3{.block_tx_id = 17, .invoke_tx_id = 30};

  EXPECT_EQ(k1, k2);
  EXPECT_NE(k1, k3);

  hogd::InvokeTxKey::Hash hasher;
  EXPECT_EQ(hasher(k1), hasher(k2));
  EXPECT_EQ(hasher(k1), std::hash<hogd::BlockTXID>()(k1.block_tx_id) ^
                            std::hash<hogd::InvokeTXID>()(k1.invoke_tx_id));
}

TEST(InvokeTxKeyTest, SynchronizedMapRoundTrip)
{
  hogd::SynchronizedMap<hogd::InvokeTxKey, int, hogd::InvokeTxKey::Hash> map(2);
  hogd::InvokeTxKey key{.block_tx_id = 42, .invoke_tx_id = 99};

  {
    auto [value, lock] = map[key];
    value = 1234;
  }
  {
    auto [value, lock] = map.find(key);
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, 1234);
  }
  EXPECT_EQ(map.remove(key), 1U);
  {
    auto [value, lock] = map.find(key);
    EXPECT_EQ(value, nullptr);
  }
}

// commit_and_snapshot() lets ramdb's disk cleanup reclaim WAL that plain
// commit() never can: snapshot coverage advances and the covered log files
// are deleted (#3704).
TEST(HogDbDaoSnapshotTest, CommitAndSnapshotReclaimsWal)
{
  // small WAL files so the snapshot recommendation floor is a few hundred
  // KiB instead of kDiskLogCleanupRatio full-size files.
  constexpr size_t kSmallLogFileThreshold = 64 * 1024;

  ErrnoStatus<Directory> dir = Directory::open_temporary();
  ASSERT_TRUE(static_cast<bool>(dir));
  DBStatus<std::unique_ptr<Database>> db =
      Database::open(dir->get_path(), Database::estimate_heap_size(10_MiB), 0,
                     kSmallLogFileThreshold);
  ASSERT_TRUE(db);
  HogDbDAO dao{RAMDB(std::move(*db))};

  EXPECT_FALSE(dao.snapshot_recommended());

  // ~1 MiB of writes, past the floor.
  RAMDB &ramdb = dao.get_ramdb();
  const std::string value(256, 'v');
  for (int i = 0; i < 4096; ++i) {
    std::string key = "wal-key-" + std::to_string(i);
    ASSERT_TRUE(ramdb.put(std::as_bytes(std::span(key)), 0,
                          std::as_bytes(std::span(value))));
  }
  ASSERT_TRUE(dao.commit());
  ASSERT_TRUE(dao.snapshot_recommended());

  HogDbStatus<uint64_t> lsn = dao.commit_and_snapshot();
  ASSERT_TRUE(lsn);
  EXPECT_EQ(*lsn, 2U);

  // the snapshot completes in the background; once durable, coverage
  // advances and the next cleanup deletes the covered log files.
  auto wait_until = [](auto &&pred) {
    for (int i = 0; i < 500; ++i) {
      if (pred())
        return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
  };
  EXPECT_TRUE(wait_until([&dao] { return !dao.snapshot_recommended(); }));
  EXPECT_TRUE(wait_until(
      [&dir] { return !dir->openat("0.log", O_RDONLY).has_value(); }));
}

// Tests that the fresh-balance guard in BalanceLock::try_atomic_change_lock
// is evaluated per-lock-attempt, not against cumulative committed state.
// A cumulative guard would be nondeterministic under concurrent InvokeTX
// instances (see #1606 discussion — option 1 was rejected for this reason).

TEST_F(HogDbTest, FreshBalanceGuardRejectsUnderfundedTxRegardlessOfPeerState)
{
  const int128_t kBalanceCost =
      cost_model_with_balance_cost_.get_balance_cost();

  Address addr = make_address(kAddress + 200);
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_with_balance_cost_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  // T1: fund the fresh address with enough to cover the balance-row cost.
  ASSERT_TRUE(block_tx.try_acquire_reference());
  {
    InvokeTX itx(block_tx);
    ASSERT_TRUE(
        itx.request_nnint128(make_address_balance_item_key(addr), kBalanceCost,
                             std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(itx.sync_balance_locks());
    ASSERT_TRUE(itx.commit());
  }

  // T2: fund the same fresh address with 1 token (below balance-row cost).
  // This must always fail, regardless of T1's committed state.
  // Use savepoint so we can rollback on failure and keep InvokeTX consistent.
  ASSERT_TRUE(block_tx.try_acquire_reference());
  {
    InvokeTX itx(block_tx);
    int depth = itx.get_savepoint_head();
    itx.create_savepoint();
    ASSERT_TRUE(
        itx.request_nnint128(make_address_balance_item_key(addr), 1,
                             std::to_underlying(StorageDeltaFlags::None)));
    EXPECT_FALSE(itx.sync_balance_locks());
    itx.rollback_to_savepoint(depth);
  }
}

TEST_F(HogDbTest, FreshBalanceGuardAbortDoesNotInvalidatePeerLock)
{
  const int128_t kBalanceCost =
      cost_model_with_balance_cost_.get_balance_cost();

  Address addr = make_address(kAddress + 201);
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_with_balance_cost_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  // T1: fund the fresh address with exactly the balance-row cost.
  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx1(block_tx);
  ASSERT_TRUE(
      itx1.request_nnint128(make_address_balance_item_key(addr), kBalanceCost,
                            std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(itx1.sync_balance_locks());

  // T2: underfunded — must fail even though T1 has a pending lock.
  ASSERT_TRUE(block_tx.try_acquire_reference());
  {
    InvokeTX itx2(block_tx);
    int depth = itx2.get_savepoint_head();
    itx2.create_savepoint();
    ASSERT_TRUE(
        itx2.request_nnint128(make_address_balance_item_key(addr), 1,
                              std::to_underlying(StorageDeltaFlags::None)));
    EXPECT_FALSE(itx2.sync_balance_locks());
    itx2.rollback_to_savepoint(depth);
  }

  // T1 aborts. If a cumulative guard had let T2 through, the balance row
  // would now have insufficient funds. T1's abort must not retroactively
  // invalidate any accepted locks (and T2 was correctly rejected above).
  itx1.abort();
}

TEST_F(HogDbTest, FreshBalanceGuardDeterministicAcrossCommitOrder)
{
  const int128_t kBalanceCost =
      cost_model_with_balance_cost_.get_balance_cost();

  Address addr = make_address(kAddress + 202);

  // Run the same scenario twice with different commit orderings.
  // An underfunded T2 must fail in both orderings.
  for (int ordering = 0; ordering < 2; ++ordering) {
    BlockHeight height = ordering + 1;
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_with_balance_cost_, background_commit_worker_, height,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));

    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX itx1(block_tx);
    ASSERT_TRUE(
        itx1.request_nnint128(make_address_balance_item_key(addr), kBalanceCost,
                              std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(itx1.sync_balance_locks());

    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX itx2(block_tx);

    if (ordering == 0) {
      // T1 commits before T2 tries to lock balance
      ASSERT_TRUE(itx1.commit());

      int depth = itx2.get_savepoint_head();
      itx2.create_savepoint();
      ASSERT_TRUE(
          itx2.request_nnint128(make_address_balance_item_key(addr), 1,
                                std::to_underlying(StorageDeltaFlags::None)));
      EXPECT_FALSE(itx2.sync_balance_locks())
          << "underfunded T2 must fail even after T1 committed";
      itx2.rollback_to_savepoint(depth);
    }
    else {
      // T2 tries to lock balance before T1 commits
      int depth = itx2.get_savepoint_head();
      itx2.create_savepoint();
      ASSERT_TRUE(
          itx2.request_nnint128(make_address_balance_item_key(addr), 1,
                                std::to_underlying(StorageDeltaFlags::None)));
      EXPECT_FALSE(itx2.sync_balance_locks())
          << "underfunded T2 must fail even before T1 committed";
      itx2.rollback_to_savepoint(depth);

      ASSERT_TRUE(itx1.commit());
    }
  }
}

TEST_F(HogDbTest, AuthDataNarrowReturnsStaleBlockOnBaseMismatch)
{
  Address addr = make_address(kAddress + 300);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  PerThreadARC<BlockTX> block_tx_a(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(block_tx_a.try_acquire_reference());
  InvokeTX itx_a(block_tx_a);

  AuthDataChangeArgs first_args{};
  first_args.new_required_weight = Weight{0};
  ASSERT_TRUE(
      itx_a.request_auth_data(addr, first_args,
                              std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(itx_a.sync_balance_locks());

  {
    PerThreadARC<BlockTX> block_tx_b(
        db_, cost_model_, background_commit_worker_, 1,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx_b.try_acquire_reference());
    InvokeTX itx_b(block_tx_b);

    AuthDataChangeArgs sibling_args{};
    PublicKey key;
    key.ed25519().fill(0xBB);
    sibling_args.auth_data_change_signers.push_back(AuthDataChangeSigner{
        .public_key_id = 0,
        .public_key = x23::Ptr<PublicKeyConfig>(
            new PublicKeyConfig{.key = key, .max_weight = 100})});
    ASSERT_TRUE(
        itx_b.request_auth_data(addr, sibling_args,
                                std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(itx_b.sync_balance_locks());
    ASSERT_TRUE(itx_b.commit());
    ASSERT_TRUE(block_tx_b.get().close(StorageLongHash{}));
    ASSERT_TRUE(block_tx_b.get().commit());
  }

  AuthDataChangeArgs second_args{};
  second_args.new_required_weight = Weight{1};
  auto result =
      itx_a.request_auth_data(addr, second_args,
                              std::to_underlying(StorageDeltaFlags::None));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code(), HogDbCode::kStaleBlock);

  itx_a.abort();
}

// Regression test for #2759: a bytestring value-mismatch conflict must record
// a DbConflictCode reason on the losing InvokeTX, in addition to returning
// the generic kConflict error.
TEST_F(HogDbTest, BytestringConflictRecordsDbConflictReason)
{
  Address addr = make_address(kAddress + 302);
  setup_contract_address(addr);
  ItemKey key = make_item_key(addr, 0);

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_a(block_tx);
  constexpr std::array<std::byte, 1> kValueA = {std::byte{0xAA}};
  ASSERT_TRUE(itx_a.request_bytes(key, std::span(kValueA),
                                  std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(itx_a.sync_balance_locks());

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_b(block_tx);
  constexpr std::array<std::byte, 1> kValueB = {std::byte{0xBB}};
  auto r = itx_b.request_bytes(key, std::span(kValueB),
                               std::to_underlying(StorageDeltaFlags::None));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(HogDbCode::kConflict, r.error().code());
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  ASSERT_TRUE(itx_b.last_conflict_reason().has_value());
  EXPECT_EQ(DbConflictCode::ValueMismatch, *itx_b.last_conflict_reason());
  // NOLINTEND(bugprone-unchecked-optional-access)

  itx_b.abort();
  itx_a.abort();
}

// Regression test for #2759: requesting a different item type than what is
// already locked at a key must record TypeMismatch.
TEST_F(HogDbTest, ConflictReasonTypeMismatch)
{
  Address addr = make_address(kAddress + 303);
  setup_contract_address(addr);
  ItemKey key = make_item_key(addr, 0);

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_a(block_tx);
  constexpr std::array<std::byte, 1> kValueA = {std::byte{0xAA}};
  ASSERT_TRUE(itx_a.request_bytes(key, std::span(kValueA),
                                  std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(itx_a.sync_balance_locks());

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_b(block_tx);
  auto r = itx_b.request_nnint128(key, /*base=*/0, /*delta=*/1,
                                  std::to_underlying(StorageDeltaFlags::None));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(HogDbCode::kConflict, r.error().code());
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  ASSERT_TRUE(itx_b.last_conflict_reason().has_value());
  EXPECT_EQ(DbConflictCode::TypeMismatch, *itx_b.last_conflict_reason());
  // NOLINTEND(bugprone-unchecked-optional-access)

  itx_b.abort();
  itx_a.abort();
}

// Regression test for #2759: consuming the same uniquifier twice in the same
// block must record ReplayProtection.
TEST_F(HogDbTest, ConflictReasonReplayProtection)
{
  Address addr = make_address(kAddress + 304);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_a(block_tx);
  ASSERT_TRUE(itx_a.request_consume_uniquifier(
      addr, Uniquifier(5, 42), std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(itx_a.sync_balance_locks());

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_b(block_tx);
  auto r = itx_b.request_consume_uniquifier(addr, Uniquifier(5, 42),
                                            std::to_underlying(
                                                StorageDeltaFlags::None));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(HogDbCode::kConflict, r.error().code());
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  ASSERT_TRUE(itx_b.last_conflict_reason().has_value());
  EXPECT_EQ(DbConflictCode::ReplayProtection, *itx_b.last_conflict_reason());
  // NOLINTEND(bugprone-unchecked-optional-access)

  itx_b.abort();
  itx_a.abort();
}

// Regression test for #2759: setting ExclusiveLock on a balance key is
// rejected directly by InvokeTX (before reaching any lock) and must record
// ExclusiveLockDenied.
TEST_F(HogDbTest, ConflictReasonExclusiveLockBalanceFlag)
{
  Address addr = make_address(kAddress + 305);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX invoke_tx(block_tx);

  auto r = invoke_tx.request_nnint128(make_address_balance_item_key(addr), 100,
                                      std::to_underlying(
                                          StorageDeltaFlags::ExclusiveLock));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(HogDbCode::kConflict, r.error().code());
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  ASSERT_TRUE(invoke_tx.last_conflict_reason().has_value());
  EXPECT_EQ(DbConflictCode::ExclusiveLockDenied,
            *invoke_tx.last_conflict_reason());
  // NOLINTEND(bugprone-unchecked-optional-access)

  invoke_tx.abort();
}

// Regression test for #1080: there is no situation in which an honest executor
// sets ExclusiveLock on a replay cache delta (consuming a nonce is already a
// unique event), so InvokeTX must reject it as executor misbehavior rather
// than report a recoverable conflict.
TEST_F(HogDbTest, ExclusiveLockOnReplayCacheIsInvalidExecutorBehavior)
{
  Address addr = make_address(kAddress + 306);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX invoke_tx(block_tx);

  auto r = invoke_tx.request_consume_uniquifier(
      addr, Uniquifier(5, 42),
      std::to_underlying(StorageDeltaFlags::ExclusiveLock));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(HogDbCode::kInvalidExecutorBehavior, r.error().code());
  // Not a conflict, so no conflict diagnostic is recorded.
  EXPECT_FALSE(invoke_tx.last_conflict_reason().has_value());

  invoke_tx.abort();
}

// The next four tests cover hogd issue #1641 (filed against the legacy
// db_interface, wontfixed there because db_interface is replaced by hog_db).
// In db_interface, the ExclusiveLock reservation path skipped NNInt semantic
// validation; the deferred check then failed during the commit-time lock
// downgrade and crashed the node (assert(res) in Debug,
// std::bad_variant_access surfacing as an unrecoverable executor failure in
// Release). All four contract-reachable variants from the issue are pinned
// here against hog_db's contract: InvokeTX::request_nnint128 validates the
// delta up front, before the ExclusiveLock flag is even consulted, so an
// invalid NNInt write is a deterministic reservation-time error and nothing
// unreplayable is ever deferred to commit. The commit-side safety net for
// the same class is pinned by
// ItemLockTest.ExclusiveNNIntFailedCommitAdmissionReturnsError.

// Issue #1641, original finding: a contract first persists a negative NNInt
// snapshot (set -1, add 0 -- legal, matching legacy semantics), then submits
// an add-only -1 with ExclusiveLock against that negative base.
TEST_F(HogDbTest, ExclusiveNNIntNegativeAddOnNegativeBaseRejectedAtReservation)
{
  Address addr = make_address(kAddress + 320);
  ItemKey key = make_key(kAddress + 320, 1);
  setup_contract_address(addr);

  // Block 1: persist the negative snapshot. set(-1) with add 0 is accepted,
  // as in db_interface (a negative base is a legal committed state; only
  // subtracting below the base is not).
  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &itx) {
    ASSERT_TRUE(
        itx.request_nnint128(key, /*base=*/-1, /*delta=*/0,
                             std::to_underlying(StorageDeltaFlags::None)));
  });
  auto committed = db_.read_nnint128(key);
  ASSERT_TRUE(committed);
  EXPECT_EQ(*committed, -1);

  // Block 2: the exclusive add-only -1 must fail at reservation time with a
  // structured conflict. In db_interface this reservation succeeded and the
  // node crashed at commit.
  {
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, 2,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX itx(block_tx);

    auto add_only = itx.request_nnint128(key, /*delta=*/-1,
                                         std::to_underlying(
                                             StorageDeltaFlags::ExclusiveLock));
    ASSERT_FALSE(add_only.has_value());
    EXPECT_EQ(HogDbCode::kConflict, add_only.error().code());
    // NOLINTBEGIN(bugprone-unchecked-optional-access)
    ASSERT_TRUE(itx.last_conflict_reason().has_value());
    EXPECT_EQ(DbConflictCode::BoundsExceeded, *itx.last_conflict_reason());
    // NOLINTEND(bugprone-unchecked-optional-access)

    // The explicit set-add form of the same delta is rejected identically.
    auto set_add = itx.request_nnint128(key, /*base=*/-1, /*delta=*/-1,
                                        std::to_underlying(
                                            StorageDeltaFlags::ExclusiveLock));
    ASSERT_FALSE(set_add.has_value());
    EXPECT_EQ(HogDbCode::kConflict, set_add.error().code());

    itx.abort();
  }

  // Positive control: a valid exclusive add against the same negative base
  // reserves and commits cleanly.
  commit_block_expect_db_hash_matches_full(2, [&](InvokeTX &itx) {
    ASSERT_TRUE(itx.request_nnint128(key, /*delta=*/1,
                                     std::to_underlying(
                                         StorageDeltaFlags::ExclusiveLock)));
  });
  auto after = db_.read_nnint128(key);
  ASSERT_TRUE(after);
  EXPECT_EQ(*after, 0);
}

// Issue #1641, "fresh key" amendment: an add-only -1 with ExclusiveLock on a
// key with no committed item resolves against implicit base 0 and must be
// rejected at reservation, not deferred to a crashing commit.
TEST_F(HogDbTest, ExclusiveNNIntNegativeAddOnFreshKeyRejectedAtReservation)
{
  Address addr = make_address(kAddress + 321);
  ItemKey key = make_key(kAddress + 321, 1);
  setup_contract_address(addr);

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx(block_tx);

  auto add_only = itx.request_nnint128(key, /*delta=*/-1,
                                       std::to_underlying(
                                           StorageDeltaFlags::ExclusiveLock));
  ASSERT_FALSE(add_only.has_value());
  EXPECT_EQ(HogDbCode::kConflict, add_only.error().code());
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  ASSERT_TRUE(itx.last_conflict_reason().has_value());
  EXPECT_EQ(DbConflictCode::BoundsExceeded, *itx.last_conflict_reason());
  // NOLINTEND(bugprone-unchecked-optional-access)

  // The rejection is independent of the flag: the non-exclusive form fails
  // the same way (validation runs before the flag is consulted).
  auto non_exclusive =
      itx.request_nnint128(key, /*delta=*/-1,
                           std::to_underlying(StorageDeltaFlags::None));
  ASSERT_FALSE(non_exclusive.has_value());
  EXPECT_EQ(HogDbCode::kConflict, non_exclusive.error().code());

  itx.abort();
}

// Issue #1641, overflow amendment: set INT128_MAX with add 1 under
// ExclusiveLock must be a deterministic kOverflow at reservation. Boundary
// control: set INT128_MAX-1 with add 1 (the largest valid sum) commits.
TEST_F(HogDbTest, ExclusiveNNIntOverflowRejectedAtReservation)
{
  constexpr int128_t kMax = std::numeric_limits<int128_t>::max();
  Address addr = make_address(kAddress + 322);
  ItemKey key = make_key(kAddress + 322, 1);
  setup_contract_address(addr);

  // Boundary control from the issue's PoC: the last valid set-add commits,
  // including under ExclusiveLock.
  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &itx) {
    ASSERT_TRUE(itx.request_nnint128(key, /*base=*/kMax - 1, /*delta=*/1,
                                     std::to_underlying(
                                         StorageDeltaFlags::ExclusiveLock)));
  });
  auto committed = db_.read_nnint128(key);
  ASSERT_TRUE(committed);
  EXPECT_EQ(*committed, kMax);

  {
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, 2,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX itx(block_tx);

    // Explicit set-add overflow.
    auto set_add = itx.request_nnint128(key, /*base=*/kMax, /*delta=*/1,
                                        std::to_underlying(
                                            StorageDeltaFlags::ExclusiveLock));
    ASSERT_FALSE(set_add.has_value());
    EXPECT_EQ(HogDbCode::kOverflow, set_add.error().code());

    // Add-only overflow against the committed INT128_MAX base.
    auto add_only = itx.request_nnint128(key, /*delta=*/1,
                                         std::to_underlying(
                                             StorageDeltaFlags::ExclusiveLock));
    ASSERT_FALSE(add_only.has_value());
    EXPECT_EQ(HogDbCode::kOverflow, add_only.error().code());

    itx.abort();
  }

  auto after = db_.read_nnint128(key);
  ASSERT_TRUE(after);
  EXPECT_EQ(*after, kMax);
}

// Issue #1641, bytestring amendment: an add-only negative NNInt write with
// ExclusiveLock against a key holding a committed bytestring resolves the
// base as 0 (matching db_interface's treatment of non-NNInt committed items)
// and must be rejected at reservation.
TEST_F(HogDbTest, ExclusiveNNIntNegativeAddOnBytestringRejectedAtReservation)
{
  Address addr = make_address(kAddress + 323);
  ItemKey key = make_key(kAddress + 323, 1);
  setup_contract_address(addr);

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &itx) {
    std::string data("bytestring base for nnint add");
    ASSERT_TRUE(itx.request_bytes(key, std::as_bytes(std::span(data)),
                                  std::to_underlying(StorageDeltaFlags::None)));
  });

  {
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, 2,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));
    ASSERT_TRUE(block_tx.try_acquire_reference());
    InvokeTX itx(block_tx);

    auto add_only = itx.request_nnint128(key, /*delta=*/-1,
                                         std::to_underlying(
                                             StorageDeltaFlags::ExclusiveLock));
    ASSERT_FALSE(add_only.has_value());
    EXPECT_EQ(HogDbCode::kConflict, add_only.error().code());
    // NOLINTBEGIN(bugprone-unchecked-optional-access)
    ASSERT_TRUE(itx.last_conflict_reason().has_value());
    EXPECT_EQ(DbConflictCode::BoundsExceeded, *itx.last_conflict_reason());
    // NOLINTEND(bugprone-unchecked-optional-access)

    itx.abort();
  }

  // The committed bytestring is untouched.
  auto bytes = db_.read_bytes(key);
  ASSERT_TRUE(bytes);
}

// The next four tests cover issue #1189: rpc_from_exec's request_one dropped
// the StorageDeltaFlagSet for kDeltaTypeDeployContract deltas, and
// request_deploy_contract had no flags parameter to receive it, so an
// exclusive lock on a deploy was silently ignored by hog_db while MockDB
// honored it.

namespace {

DeployedContractHash
make_test_deployed_hash(std::string_view seed, uint32_t contract_size)
{
  return DeployedContractHash{.hash = sha256(std::as_bytes(std::span(seed))),
                              .contract_size = contract_size,
                              .contract_type = ContractType::kRv32};
}

} // namespace

// An exclusive deploy locks the address metadata key against every other
// transaction in the block, even one deploying the identical contract hash
// (which the ordinary deployment lock admits alongside -- see the control
// test below).
TEST_F(HogDbTest, ExclusiveDeployBlocksConcurrentDeploy)
{
  Address addr = make_address(kAddress + 330);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));
  auto hash = make_test_deployed_hash("exclusive deploy", 32);

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_a(block_tx);
  ASSERT_TRUE(itx_a.request_deploy_contract(
      addr, hash, std::to_underlying(StorageDeltaFlags::ExclusiveLock)));
  ASSERT_TRUE(itx_a.sync_balance_locks());

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_b(block_tx);
  auto r = itx_b.request_deploy_contract(addr, hash,
                                         std::to_underlying(
                                             StorageDeltaFlags::None));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(HogDbCode::kConflict, r.error().code());
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  ASSERT_TRUE(itx_b.last_conflict_reason().has_value());
  EXPECT_EQ(DbConflictCode::ExclusiveLockDenied, *itx_b.last_conflict_reason());
  // NOLINTEND(bugprone-unchecked-optional-access)

  itx_b.abort();
  itx_a.abort();
}

// Control for the test above: without the flag, two transactions deploying
// the same hash to the same address share the deployment lock. This is what
// hog_db did unconditionally while the flag was being dropped.
TEST_F(HogDbTest, NonExclusiveDeployAdmitsConcurrentIdenticalDeploy)
{
  Address addr = make_address(kAddress + 331);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));
  auto hash = make_test_deployed_hash("shared deploy", 32);

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_a(block_tx);
  ASSERT_TRUE(itx_a.request_deploy_contract(
      addr, hash, std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(itx_a.sync_balance_locks());

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_b(block_tx);
  ASSERT_TRUE(itx_b.request_deploy_contract(
      addr, hash, std::to_underlying(StorageDeltaFlags::None)));
  EXPECT_TRUE(itx_b.sync_balance_locks());

  itx_b.abort();
  itx_a.abort();
}

// The lock an exclusive deploy takes is permanent: it survives the
// transaction's own commit and keeps the key closed for the rest of the
// block, and the deployment still lands in the database.
TEST_F(HogDbTest, ExclusiveDeployStaysLockedAfterCommitAndPersists)
{
  Address addr = make_address(kAddress + 332);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));
  auto hash = make_test_deployed_hash("permanent deploy", 24);

  StorageLongHash base_hash = db_.compute_full_db_hash();
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_a(block_tx);
  ASSERT_TRUE(itx_a.request_deploy_contract(
      addr, hash, std::to_underlying(StorageDeltaFlags::ExclusiveLock)));
  ASSERT_TRUE(itx_a.sync_balance_locks());
  ASSERT_TRUE(itx_a.commit());

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_b(block_tx);
  auto r = itx_b.request_deploy_contract(addr, hash,
                                         std::to_underlying(
                                             StorageDeltaFlags::None));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(HogDbCode::kConflict, r.error().code());
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  ASSERT_TRUE(itx_b.last_conflict_reason().has_value());
  EXPECT_EQ(DbConflictCode::ExclusiveLockDenied, *itx_b.last_conflict_reason());
  // NOLINTEND(bugprone-unchecked-optional-access)
  itx_b.abort();

  auto incremental_hash = block_tx.get().close(base_hash);
  ASSERT_TRUE(incremental_hash.has_value());
  ASSERT_TRUE(block_tx.get().commit());

  auto stored = db_.read_address_metadata(addr);
  ASSERT_TRUE(stored);
  EXPECT_EQ(*stored, hash);
  EXPECT_EQ(*incremental_hash, db_.compute_full_db_hash());
}

// The exclusive commit path stages the same rows as the ordinary deployment
// lock, so the incremental block hash still matches a full recomputation
// (the non-exclusive companion is DbHashDeltaNewDeploymentLock...).
TEST_F(HogDbTest, DbHashDeltaExclusiveDeploymentMatchesFullStateHash)
{
  Address addr = make_address(kAddress + 333);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_deploy_contract(
        addr, make_test_deployed_hash("hashed deploy", 15),
        std::to_underlying(StorageDeltaFlags::ExclusiveLock)));
  });
}

// A code hash's refcount row counts the addresses whose metadata row names it.
// Each address's first deployment commit in a block has its transaction's
// commit bump its hash's ContractRefcount, which the block stages with its
// locks. The tests
// below check the count and that the incremental db_hash still matches a full
// recomputation.

TEST_F(HogDbTest, ContractRefcountCountsEachDeployedAddress)
{
  auto shared = make_test_deployed_hash("refcount shared", 40);
  auto single = make_test_deployed_hash("refcount single", 40);
  std::array<Address, 4> addrs = {make_address(kAddress + 400),
                                  make_address(kAddress + 401),
                                  make_address(kAddress + 402),
                                  make_address(kAddress + 403)};
  for (auto const &addr : addrs) {
    ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));
  }

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    for (size_t i = 0; i < 3; ++i) {
      ASSERT_TRUE(invoke_tx.request_deploy_contract(
          addrs[i], shared, std::to_underlying(StorageDeltaFlags::None)));
    }
    ASSERT_TRUE(invoke_tx.request_deploy_contract(
        addrs[3], single, std::to_underlying(StorageDeltaFlags::None)));
  });

  EXPECT_EQ(contract_refcount(shared.hash), 3U);
  EXPECT_EQ(contract_refcount(single.hash), 1U);
}

TEST_F(HogDbTest, ContractRefcountAccumulatesAcrossBlocks)
{
  auto first = make_test_deployed_hash("refcount first", 40);
  auto second = make_test_deployed_hash("refcount second", 40);
  Address a = make_address(kAddress + 404);
  Address b = make_address(kAddress + 405);
  Address c = make_address(kAddress + 406);
  for (auto const &addr : {a, b, c}) {
    ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));
  }

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_deploy_contract(
        a, first, std::to_underlying(StorageDeltaFlags::None)));
  });
  EXPECT_EQ(contract_refcount(first.hash), 1U);

  commit_block_expect_db_hash_matches_full(2, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_deploy_contract(
        b, first, std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.request_deploy_contract(
        c, second, std::to_underlying(StorageDeltaFlags::None)));
  });
  EXPECT_EQ(contract_refcount(first.hash), 2U);
  EXPECT_EQ(contract_refcount(second.hash), 1U);
}

TEST_F(HogDbTest, ContractRefcountCountsExclusiveDeployment)
{
  auto hash = make_test_deployed_hash("refcount exclusive", 40);
  Address addr = make_address(kAddress + 407);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_deploy_contract(
        addr, hash, std::to_underlying(StorageDeltaFlags::ExclusiveLock)));
  });
  EXPECT_EQ(contract_refcount(hash.hash), 1U);
}

// The deployment lock admits every transaction in a block that deploys the
// same hash to the same address (see
// NonExclusiveDeployAdmitsConcurrentIdenticalDeploy). That is one metadata
// row, so it is one reference however many transactions wrote it.
TEST_F(HogDbTest, ContractRefcountCountsSharedDeploymentOnce)
{
  auto hash = make_test_deployed_hash("refcount same address", 32);
  Address addr = make_address(kAddress + 408);
  ASSERT_TRUE(db_.write_address_balance(addr, 10'000'000));

  StorageLongHash base_hash = db_.compute_full_db_hash();
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_a(block_tx);
  ASSERT_TRUE(itx_a.request_deploy_contract(
      addr, hash, std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(itx_a.sync_balance_locks());

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_b(block_tx);
  ASSERT_TRUE(itx_b.request_deploy_contract(
      addr, hash, std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(itx_b.sync_balance_locks());

  ASSERT_TRUE(itx_a.commit());
  ASSERT_TRUE(itx_b.commit());

  auto incremental_hash = block_tx.get().close(base_hash);
  ASSERT_TRUE(incremental_hash);
  ASSERT_TRUE(block_tx.get().commit());

  EXPECT_EQ(contract_refcount(hash.hash), 1U);
  EXPECT_EQ(*incremental_hash, db_.compute_full_db_hash());
}

TEST_F(HogDbTest, ContractRefcountIgnoresAbortedDeployment)
{
  auto hash = make_test_deployed_hash("refcount aborted", 32);
  Address aborted = make_address(kAddress + 409);
  Address kept = make_address(kAddress + 410);
  ASSERT_TRUE(db_.write_address_balance(aborted, 10'000'000));
  ASSERT_TRUE(db_.write_address_balance(kept, 10'000'000));

  StorageLongHash base_hash = db_.compute_full_db_hash();
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_a(block_tx);
  ASSERT_TRUE(itx_a.request_deploy_contract(
      aborted, hash, std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(itx_a.sync_balance_locks());
  itx_a.abort();

  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx_b(block_tx);
  ASSERT_TRUE(itx_b.request_deploy_contract(
      kept, hash, std::to_underlying(StorageDeltaFlags::None)));
  ASSERT_TRUE(itx_b.sync_balance_locks());
  ASSERT_TRUE(itx_b.commit());

  auto incremental_hash = block_tx.get().close(base_hash);
  ASSERT_TRUE(incremental_hash);
  ASSERT_TRUE(block_tx.get().commit());

  EXPECT_EQ(contract_refcount(hash.hash), 1U);
  EXPECT_FALSE(db_.read_address_metadata(aborted));
  EXPECT_EQ(*incremental_hash, db_.compute_full_db_hash());
}

// Bumping a refcount sets up its hash's lock, which can allocate: in production
// the commit can run on a thread that has not yet touched the block's lock map.
// InvokeTX::commit bumps after the transaction's other keys have committed, so
// a failed allocation must come back as kInternal, which InvokeTX::commit turns
// into a poisoned block, and never throw out of the commit with the transaction
// half applied.
TEST_F(HogDbTest, ContractRefcountSetupAllocationFailureIsInternal)
{
#if HOGD_SANITIZER_OWNS_OPERATOR_NEW
  GTEST_SKIP() << "faulting an allocation means replacing the global operator "
                  "new, which the sanitizer runtime already defines";
#else
  auto hash = make_test_deployed_hash("refcount allocation fault", 32);

  int failed_bumps = 0;
  for (int nth = 0;; ++nth) {
    PerThreadARC<BlockTX> block_tx(
        db_, cost_model_, background_commit_worker_, 1,
        BlockExecutionMode::kBlockExecutionModeProposal,
        static_cast<uint32_t>(kMaxSavepointDepth));

    std::optional<HogDbStatus<void>> bumped;
    bool threw = false;
    std::thread([&] {
      try {
        test::ScopedAllocationFailure fail_nth_allocation(nth);
        bumped = block_tx.get().bump_contract_refcount(hash.hash);
      } catch (...) {
        threw = true;
      }
    }).join();
    ASSERT_FALSE(threw) << "allocation " << nth << " escaped the bump";
    if (!bumped.has_value()) {
      FAIL() << "allocation " << nth << ": the bump did not return";
    }
    const HogDbStatus<void> &result = *bumped;
    if (result) {
      // The bump made fewer than nth+1 allocations: every one has now been
      // faulted once.
      break;
    }
    EXPECT_EQ(result.error().code(), HogDbCode::kInternal)
        << "allocation " << nth;
    ++failed_bumps;
  }
  EXPECT_GE(failed_bumps, 1);
#endif
}

// Transactions on many threads deploy one hash to distinct addresses, so the
// first commits race to set up the hash's lock and add to it.
TEST_F(HogDbTest, ContractRefcountCountsConcurrentDeployments)
{
  constexpr size_t kDeployers = 32;
  auto hash = make_test_deployed_hash("refcount concurrent", 32);
  ASSERT_TRUE(db_.write_contract_refcount(hash.hash, 5));
  std::vector<Address> addrs;
  for (size_t i = 0; i < kDeployers; ++i) {
    addrs.push_back(make_address(kAddress + 500 + i));
    ASSERT_TRUE(db_.write_address_balance(addrs.back(), 10'000'000));
  }

  StorageLongHash base_hash = db_.compute_full_db_hash();
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  std::latch start{1};
  std::atomic<size_t> failures{0};
  std::vector<std::thread> threads;
  threads.reserve(kDeployers);
  for (auto const &addr : addrs) {
    threads.emplace_back([&, addr] {
      start.wait();
      if (!block_tx.try_acquire_reference()) {
        ++failures;
        return;
      }
      InvokeTX itx(block_tx);
      if (!itx.request_deploy_contract(
              addr, hash, std::to_underlying(StorageDeltaFlags::None)) ||
          !itx.sync_balance_locks() || !itx.commit()) {
        ++failures;
      }
    });
  }
  start.count_down();
  for (auto &thread : threads) {
    thread.join();
  }
  ASSERT_EQ(failures.load(), 0U);

  auto incremental_hash = block_tx.get().close(base_hash);
  ASSERT_TRUE(incremental_hash);
  ASSERT_TRUE(block_tx.get().commit());

  EXPECT_EQ(contract_refcount(hash.hash), 5 + kDeployers);
  EXPECT_EQ(*incremental_hash, db_.compute_full_db_hash());
}

// A ContractRefcount stages the parent count plus every delta added to it,
// from any thread, and a sum that leaves the count unchanged stages nothing.
TEST_F(HogDbTest, ContractRefcountSumsConcurrentDeltas)
{
  SHA256Hash to_zero{};
  to_zero[0] = 0xE0;
  SHA256Hash to_more{};
  to_more[0] = 0xE1;
  SHA256Hash cancelled{};
  cancelled[0] = 0xE2;
  ASSERT_TRUE(db_.write_contract_refcount(to_zero, 2));
  ASSERT_TRUE(db_.write_contract_refcount(cancelled, 7));

  ContractRefcount zero_count(2);
  ContractRefcount more_count(0);
  ContractRefcount cancelled_count(7);
  constexpr size_t kAdds = 64;
  std::vector<int> work(kAdds);
  WorkerPool::get_default_pool().for_each_parallel(
      work,
      [&more_count, &cancelled_count](int & /*unused*/) {
        more_count.add(1);
        cancelled_count.add(1);
        cancelled_count.add(-1);
      },
      1);
  zero_count.add(-2);

  auto changes = db_.create_changeset();
  for (auto [hash, count] :
       {std::pair{to_zero, &zero_count}, std::pair{to_more, &more_count},
        std::pair{cancelled, &cancelled_count}}) {
    count->stage(hash, changes);
  }
  ASSERT_TRUE(db_.apply(changes));

  EXPECT_EQ(contract_refcount(to_zero), 0U);
  auto zero_key = make_contract_refcount_key(to_zero);
  EXPECT_FALSE(db_.get_ramdb().get(std::as_bytes(std::span(zero_key))));
  EXPECT_EQ(contract_refcount(to_more), kAdds);
  EXPECT_EQ(contract_refcount(cancelled), 7U);
}

// ContractRefcountInvariant compares, per code hash, how a block moved the
// number of metadata rows naming it with how it moved its refcount row.
namespace {

HogDbStatus<DBItem>
absent_item()
{
  return HogDbError(HogDbCode::kNotFound);
}

} // namespace

TEST_F(HogDbTest, ContractRefcountInvariantMatchesCountedDeployments)
{
  auto hash = make_test_deployed_hash("invariant counted", 32);
  Address a = make_address(kAddress + 420);
  Address b = make_address(kAddress + 421);
  auto key_a = make_address_key(a, Prefix::kAddressMetadata);
  auto key_b = make_address_key(b, Prefix::kAddressMetadata);
  auto refcount_key = make_contract_refcount_key(hash.hash);
  ASSERT_TRUE(db_.write_address_metadata(a, hash));
  ASSERT_TRUE(db_.write_address_metadata(b, hash));
  ASSERT_TRUE(db_.write_contract_refcount(hash.hash, 2));

  ContractRefcountInvariant invariant;
  invariant.log_item_change(key_a, absent_item(), db_.get_ramdb().get(key_a));
  invariant.log_item_change(key_b, absent_item(), db_.get_ramdb().get(key_b));
  invariant.log_item_change(refcount_key, absent_item(),
                            db_.get_ramdb().get(refcount_key));
  EXPECT_TRUE(invariant.check());
}

TEST_F(HogDbTest, ContractRefcountInvariantRejectsUncountedDeployment)
{
  auto hash = make_test_deployed_hash("invariant uncounted", 32);
  Address addr = make_address(kAddress + 422);
  auto key = make_address_key(addr, Prefix::kAddressMetadata);
  ASSERT_TRUE(db_.write_address_metadata(addr, hash));

  ContractRefcountInvariant invariant;
  invariant.log_item_change(key, absent_item(), db_.get_ramdb().get(key));
  EXPECT_FALSE(invariant.check());
}

TEST_F(HogDbTest, ContractRefcountInvariantRejectsRefcountWithoutDeployment)
{
  SHA256Hash hash{};
  hash[0] = 0xF0;
  auto key = make_contract_refcount_key(hash);
  ASSERT_TRUE(db_.write_contract_refcount(hash, 1));

  ContractRefcountInvariant invariant;
  invariant.log_item_change(key, absent_item(), db_.get_ramdb().get(key));
  EXPECT_FALSE(invariant.check());
}

// An overwritten metadata row moves one reference from the old hash to the
// new one, and the old hash's row going from 1 to no row is that -1.
TEST_F(HogDbTest, ContractRefcountInvariantFollowsOverwrittenDeployment)
{
  auto old_hash = make_test_deployed_hash("invariant old", 32);
  auto new_hash = make_test_deployed_hash("invariant new", 32);
  Address addr = make_address(kAddress + 423);
  auto key = make_address_key(addr, Prefix::kAddressMetadata);
  auto old_refcount_key = make_contract_refcount_key(old_hash.hash);
  auto new_refcount_key = make_contract_refcount_key(new_hash.hash);

  ASSERT_TRUE(db_.write_address_metadata(addr, old_hash));
  ASSERT_TRUE(db_.write_contract_refcount(old_hash.hash, 1));
  auto metadata_before = db_.get_ramdb().get(key);
  auto old_refcount_before = db_.get_ramdb().get(old_refcount_key);

  ASSERT_TRUE(db_.write_address_metadata(addr, new_hash));
  ASSERT_TRUE(db_.write_contract_refcount(old_hash.hash, 0));
  ASSERT_TRUE(db_.write_contract_refcount(new_hash.hash, 1));

  ContractRefcountInvariant invariant;
  invariant.log_item_change(key, metadata_before, db_.get_ramdb().get(key));
  invariant.log_item_change(old_refcount_key, old_refcount_before,
                            db_.get_ramdb().get(old_refcount_key));
  invariant.log_item_change(new_refcount_key, absent_item(),
                            db_.get_ramdb().get(new_refcount_key));
  EXPECT_TRUE(invariant.check());
}

TEST_F(HogDbTest, ContractRefcountInvariantRejectsUndecodableRefcountRow)
{
  SHA256Hash hash{};
  hash[0] = 0xF1;
  auto key = make_contract_refcount_key(hash);
  auto key_span = std::as_bytes(std::span(key));
  ASSERT_TRUE(db_.get_ramdb().put(key_span, kBytes, int128_to_xdr_bytes(1)));

  ContractRefcountInvariant invariant;
  invariant.log_item_change(key_span, absent_item(),
                            db_.get_ramdb().get(key_span));
  EXPECT_FALSE(invariant.check());
}

// Through the commit path: a block of deployments passes every debug
// invariant, and a refcount row staged with no deployment behind it fails.
TEST_F(HogDbTest, DebugInvariantsCheckBlockContractRefcounts)
{
  if (!is_debug_build()) {
    GTEST_SKIP() << "debug invariants are only fed in debug builds";
  }
  auto hash = make_test_deployed_hash("invariant block", 32);
  Address a = make_address(kAddress + 424);
  Address b = make_address(kAddress + 425);
  ASSERT_TRUE(db_.write_address_balance(a, 10'000'000));
  ASSERT_TRUE(db_.write_address_balance(b, 10'000'000));

  db_.enable_debug_invariants(cost_model_, kSingleShardIdentity);
  commit_block_expect_db_hash_matches_full(1, [&](InvokeTX &invoke_tx) {
    ASSERT_TRUE(invoke_tx.request_deploy_contract(
        a, hash, std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(invoke_tx.request_deploy_contract(
        b, hash, std::to_underlying(StorageDeltaFlags::None)));
  });
  EXPECT_TRUE(db_.check_invariants());

  db_.enable_debug_invariants(cost_model_, kSingleShardIdentity);
  ContractRefcount refcount(2);
  refcount.add(1);
  auto changes = db_.create_changeset();
  refcount.stage(hash.hash, changes);
  ASSERT_TRUE(db_.apply(changes));
  EXPECT_FALSE(db_.check_invariants());
}

TEST_F(HogDbTest, InvalidateSiblingBlockTX)
{
  PerThreadARC<BlockTX> block_a(db_, cost_model_, background_commit_worker_, 1,
                                BlockExecutionMode::kBlockExecutionModeProposal,
                                static_cast<uint32_t>(kMaxSavepointDepth));
  PerThreadARC<BlockTX> block_b(db_, cost_model_, background_commit_worker_, 1,
                                BlockExecutionMode::kBlockExecutionModeProposal,
                                static_cast<uint32_t>(kMaxSavepointDepth));

  EXPECT_FALSE(block_a.get().is_invalidated());
  EXPECT_FALSE(block_b.get().is_invalidated());

  block_b.get().invalidate();

  EXPECT_FALSE(block_a.get().is_invalidated());
  EXPECT_TRUE(block_b.get().is_invalidated());
}

TEST_F(HogDbTest, InvalidatedBlockTXReadReturnsStaleBlock)
{
  constexpr uint64_t kInvalidAddr = 0xABCD0001;
  Address addr = make_address(kInvalidAddr);
  setup_contract_address(addr);

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ItemKey key = make_item_key(addr, 0);
  auto result_before = block_tx.get().read_nnint128_base(key);
  ASSERT_TRUE(result_before.has_value());

  block_tx.get().invalidate();

  auto result_after = block_tx.get().read_nnint128_base(key);
  ASSERT_FALSE(result_after.has_value());
  EXPECT_EQ(result_after.error().code(), HogDbCode::kStaleBlock);
}

TEST_F(HogDbTest, InvalidatedBlockTXBalanceReadReturnsStaleBlock)
{
  constexpr uint64_t kInvalidAddr = 0xABCD0002;
  Address addr = make_address(kInvalidAddr);
  setup_contract_address(addr);

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  auto result_before = block_tx.get().read_balance_base(addr);
  ASSERT_TRUE(result_before.has_value());

  block_tx.get().invalidate();

  auto result_after = block_tx.get().read_balance_base(addr);
  ASSERT_FALSE(result_after.has_value());
  EXPECT_EQ(result_after.error().code(), HogDbCode::kStaleBlock);
}

TEST_F(HogDbTest, InvalidatedBlockTXLockReturnsStaleBlock)
{
  constexpr uint64_t kInvalidAddr = 0xABCD0003;
  Address addr = make_address(kInvalidAddr);
  setup_contract_address(addr);

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  block_tx.get().invalidate();

  ItemKey key = make_item_key(addr, 0);
  ItemChange change = ItemChange(NNInt128(0, 10));
  auto result = block_tx.get().lock(key, change);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), HogDbCode::kStaleBlock);
}

// #4899: an overflowing refund on an invalidated block reports kStaleBlock.
TEST_F(HogDbTest, InvalidatedBlockTXReleaseBalanceOverflowReturnsStaleBlock)
{
  constexpr uint64_t kOverflowAddr = 0xABCD0004;
  Address addr = make_address(kOverflowAddr);
  setup_contract_address(addr);
  ASSERT_TRUE(
      db_.write_address_balance(addr, std::numeric_limits<int128_t>::max()));

  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  block_tx.get().invalidate();

  auto result = block_tx.get().release_balance(addr, 1);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), HogDbCode::kStaleBlock);
}

TEST_F(HogDbTest, ViewingBlockTXLockRejectsWrite)
{
  constexpr uint64_t kViewingAddr = 0xABCD0010;
  Address addr = make_address(kViewingAddr);
  setup_contract_address(addr);

  PerThreadARC<BlockTX> block_tx(db_, cost_model_, background_commit_worker_, 1,
                                 BlockExecutionMode::kBlockExecutionModeViewing,
                                 static_cast<uint32_t>(kMaxSavepointDepth));

  ItemKey key = make_item_key(addr, 0);
  ItemChange change = ItemChange(NNInt128(0, 10));
  auto result = block_tx.get().lock(key, change);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), HogDbCode::kInvalidExecutorBehavior);
}

TEST_F(HogDbTest, ViewingBlockTXCommitRejectsWrite)
{
  PerThreadARC<BlockTX> block_tx(db_, cost_model_, background_commit_worker_, 1,
                                 BlockExecutionMode::kBlockExecutionModeViewing,
                                 static_cast<uint32_t>(kMaxSavepointDepth));

  auto result = block_tx.get().commit();
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code(), HogDbCode::kInvalidExecutorBehavior);
}

// Regression test for issue #1750: a stale sibling block could read the live
// DAO's storage cost after another sibling committed, inflating refunds.
// The staleness guard (PR #1895) must reject the stale block's lock attempt.
TEST_F(HogDbTest, StaleSiblingBytestringLockRejectsAfterSiblingCommit)
{
  Address addr = make_address(kAddress + 301);
  ItemKey j_key = make_item_key(addr, 1);
  ItemKey k_key = make_item_key(addr, 2);

  const int128_t initial_balance = 10'000'000;
  ASSERT_TRUE(db_.write_address_balance(addr, initial_balance));
  ASSERT_TRUE(db_.write_address_metadata(
      addr,
      DeployedContractHash{.hash = sha256(std::as_bytes(std::span("stale"))),
                           .contract_size = 10,
                           .contract_type = ContractType::kRv32}));

  PerThreadARC<BlockTX> block_a(db_, cost_model_, background_commit_worker_, 1,
                                BlockExecutionMode::kBlockExecutionModeProposal,
                                static_cast<uint32_t>(kMaxSavepointDepth));
  PerThreadARC<BlockTX> block_b(db_, cost_model_, background_commit_worker_, 1,
                                BlockExecutionMode::kBlockExecutionModeProposal,
                                static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(block_a.try_acquire_reference());
  {
    InvokeTX itx_a(block_a);
    ASSERT_TRUE(
        itx_a.request_nnint128(j_key, 1,
                               std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(itx_a.sync_balance_locks());
    ASSERT_TRUE(itx_a.commit());
  }

  std::array<std::byte, 1024> large_value;
  large_value.fill(std::byte{0x42});
  ASSERT_TRUE(block_b.try_acquire_reference());
  {
    InvokeTX itx_b(block_b);
    ASSERT_TRUE(
        itx_b.request_bytes(k_key, std::span(large_value),
                            std::to_underlying(StorageDeltaFlags::None)));
    ASSERT_TRUE(itx_b.sync_balance_locks());
    ASSERT_TRUE(itx_b.commit());
  }
  ASSERT_TRUE(block_b.get().close_skip_hash_for_testing());
  ASSERT_TRUE(block_b.get().commit());

  // Simulate what RPCContext::invalidate_siblings does when B commits.
  block_a.get().invalidate();

  // Block A is now stale — sibling B committed, advancing the tip.
  // The staleness guard must reject A's attempt to lock key K.
  // Without the guard, lock() would read B's 1024-byte cost from the live DAO
  // as A's snapshot cost, producing a spurious storage refund.
  ASSERT_TRUE(block_a.try_acquire_reference());
  {
    InvokeTX itx_a(block_a);
    constexpr std::array<std::byte, 1> kSmallValue = {std::byte{0x7F}};
    auto result =
        itx_a.request_bytes(k_key, std::span(kSmallValue),
                            std::to_underlying(StorageDeltaFlags::None));
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), HogDbCode::kStaleBlock);

    itx_a.abort();
  }
}

TEST_F(HogDbTest, ExclusiveRCQCommitStaleBlock)
{
  constexpr auto kNoFlags = std::to_underlying(StorageDeltaFlags::None);
  constexpr auto kExclusiveFlags =
      std::to_underlying(StorageDeltaFlags::ExclusiveLock);

  Address trigger_addr = make_address(kAddress + 18);
  Address control_addr = make_address(kAddress + 19);
  ItemKey trigger_key = make_key(kAddress + 18, 1);
  ItemKey control_key = make_key(kAddress + 19, 1);
  setup_contract_address(trigger_addr);
  setup_contract_address(control_addr);

  auto make_insert_delta = [](uint8_t byte) {
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{byte});
    return delta;
  };

  StorageLongHash parent_hash =
      commit_block_and_return_db_hash(1, [&](InvokeTX &itx) {
        auto trigger_seed = make_insert_delta(0x11);
        ASSERT_TRUE(itx.request_retrocausal_queue(trigger_key,
                                                  std::move(trigger_seed),
                                                  kNoFlags));
        auto control_seed = make_insert_delta(0x22);
        ASSERT_TRUE(itx.request_retrocausal_queue(control_key,
                                                  std::move(control_seed),
                                                  kNoFlags));
      });
  ASSERT_TRUE(db_.read_retrocausal_queue_metadata(trigger_key));
  ASSERT_TRUE(db_.read_retrocausal_queue_metadata(control_key));

  PerThreadARC<BlockTX> stale_block_tx(
      db_, cost_model_, background_commit_worker_, 2,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(stale_block_tx.try_acquire_reference());
  InvokeTX insert_only_tx(stale_block_tx);
  ASSERT_TRUE(insert_only_tx.request_deletion(control_key, kExclusiveFlags));
  auto control_delta = make_insert_delta(0x33);
  ASSERT_TRUE(insert_only_tx.request_retrocausal_queue(control_key,
                                                       std::move(control_delta),
                                                       kNoFlags));
  ASSERT_TRUE(insert_only_tx.sync_balance_locks());

  ASSERT_TRUE(stale_block_tx.try_acquire_reference());
  InvokeTX consuming_tx(stale_block_tx);
  ASSERT_TRUE(consuming_tx.request_deletion(trigger_key, kExclusiveFlags));
  auto consuming_delta = make_insert_delta(0x44);
  consuming_delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
  consuming_delta.consume.delta()
      ->past_block_consume.max_fully_consumed_block_number = 1;
  consuming_delta.consume.delta()->past_block_consume.partial_consumed_number =
      0;
  ASSERT_TRUE(consuming_tx.request_retrocausal_queue(trigger_key,
                                                     std::move(consuming_delta),
                                                     kNoFlags));
  ASSERT_TRUE(consuming_tx.sync_balance_locks());

  PerThreadARC<BlockTX> sibling_block_tx(
      db_, cost_model_, background_commit_worker_, 2,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(sibling_block_tx.try_acquire_reference());
  {
    InvokeTX sibling_tx(sibling_block_tx);
    ASSERT_TRUE(sibling_tx.request_deletion(trigger_key, kNoFlags));
    ASSERT_TRUE(sibling_tx.request_deletion(control_key, kNoFlags));
    ASSERT_TRUE(sibling_tx.sync_balance_locks());
    ASSERT_TRUE(sibling_tx.commit());
  }

  ASSERT_TRUE(sibling_block_tx.get().close(parent_hash));
  stale_block_tx.get().invalidate();
  ASSERT_TRUE(sibling_block_tx.get().commit());
  ASSERT_FALSE(db_.read_retrocausal_queue_metadata(trigger_key));
  ASSERT_FALSE(db_.read_retrocausal_queue_metadata(control_key));

  // Insert-only exclusive RCQ commit is now rejected on a stale block: the
  // exclusive commit path rechecks staleness after reading the live DAO and
  // returns kStaleBlock (#2997). Previously this commit was allowed to succeed
  // (its re-validation had no past-block consume to fail against the DAO), but
  // its committed cost could drift past the reservation once a sibling
  // published a larger queue at the same key.
  auto insert_only_r = insert_only_tx.commit();
  ASSERT_FALSE(insert_only_r.has_value());
  EXPECT_EQ(insert_only_r.error().code(), HogDbCode::kStaleBlock);

  // Consuming exclusive RCQ commit fails: the re-validation reads deleted
  // RCQ blocks from the live DAO.
  auto r = consuming_tx.commit();
  ASSERT_FALSE(r.has_value());

  // The failed commit poisons the BlockTX.
  ASSERT_TRUE(stale_block_tx.get().is_poisoned());

  // A poisoned BlockTX refuses to close or commit.
  ASSERT_FALSE(stale_block_tx.get().close(parent_hash).has_value());
}

TEST_F(HogDbTest, ExclusiveRCQCommitNonStaleBlockSucceeds)
{
  constexpr auto kNoFlags = std::to_underlying(StorageDeltaFlags::None);
  constexpr auto kExclusiveFlags =
      std::to_underlying(StorageDeltaFlags::ExclusiveLock);

  Address addr = make_address(kAddress + 20);
  ItemKey key = make_key(kAddress + 20, 1);
  setup_contract_address(addr);

  auto make_insert_delta = [](uint8_t byte) {
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{byte});
    return delta;
  };

  StorageLongHash parent_hash =
      commit_block_and_return_db_hash(1, [&](InvokeTX &itx) {
        auto seed = make_insert_delta(0x11);
        ASSERT_TRUE(
            itx.request_retrocausal_queue(key, std::move(seed), kNoFlags));
      });
  ASSERT_TRUE(db_.read_retrocausal_queue_metadata(key));

  // Exclusive RCQ delete + recreate with consume on a non-stale block.
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 2,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(block_tx.try_acquire_reference());
  InvokeTX itx(block_tx);
  ASSERT_TRUE(itx.request_deletion(key, kExclusiveFlags));
  auto consuming_delta = make_insert_delta(0x22);
  consuming_delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
  consuming_delta.consume.delta()
      ->past_block_consume.max_fully_consumed_block_number = 1;
  consuming_delta.consume.delta()->past_block_consume.partial_consumed_number =
      0;
  ASSERT_TRUE(
      itx.request_retrocausal_queue(key, std::move(consuming_delta), kNoFlags));
  ASSERT_TRUE(itx.sync_balance_locks());

  // Commit succeeds on a non-stale block.
  ASSERT_TRUE(itx.commit());

  // Block is not poisoned, close and commit succeed.
  ASSERT_FALSE(block_tx.get().is_poisoned());
  ASSERT_TRUE(block_tx.get().close(parent_hash));
  ASSERT_TRUE(block_tx.get().commit());
}

// Regression: rollback_to_savepoint must not crash or leave inconsistent state
// when restoring an RCQ consume whose past block was pruned by a committed
// sibling block. modify_lock re-derives the consume's past-block cost from the
// live DAO; a sibling that deletes the queue and commits removes that block
// (and invalidates this block, as invalidate_siblings would). The restore's
// re-read then returns kNotFound. rollback_to_savepoint must surface that as a
// stale block rather than assert(ret)-crash / desync the lock from changes_.
TEST_F(HogDbTest, RollbackToSavepointStaleRCQConsumeReturnsStaleBlock)
{
  constexpr auto kNoFlags = std::to_underlying(StorageDeltaFlags::None);

  Address queue_addr = make_address(kAddress + 31);
  Address other_addr = make_address(kAddress + 32);
  ItemKey queue_key = make_key(kAddress + 31, 1);
  ItemKey other_key = make_key(kAddress + 32, 1);
  setup_contract_address(queue_addr);
  setup_contract_address(other_addr);

  // A delta that consumes `partial` entries from past block 1 and inserts
  // `inserts`. The past-block consume forces try_atomic_change_lock to read
  // block 1's size from the DAO.
  auto make_consume_insert_delta = [](uint64_t partial,
                                      const std::vector<uint8_t> &inserts) {
    RetrocausalQueueDelta delta;
    for (uint8_t b : inserts) {
      delta.insert.added_entries.push_back(QueueEntry{b});
    }
    delta.consume.status(RetrocausalQueueConsume::kRcqConsume);
    delta.consume.delta()->past_block_consume.max_fully_consumed_block_number =
        0;
    delta.consume.delta()->past_block_consume.partial_consumed_number = partial;
    return delta;
  };

  // Block 1: seed the queue with one entry, producing block 1 in the DAO.
  StorageLongHash parent_hash =
      commit_block_and_return_db_hash(1, [&](InvokeTX &itx) {
        RetrocausalQueueDelta seed;
        seed.insert.added_entries.push_back(QueueEntry{uint8_t{0x11}});
        ASSERT_TRUE(itx.request_retrocausal_queue(queue_key, std::move(seed),
                                                  kNoFlags));
      });
  ASSERT_TRUE(db_.read_retrocausal_queue_block(queue_key, 1));

  // Block 2 (the to-be-stale block): a consume that reads past block 1, then a
  // savepoint and a second consume that grows the insert high-water mark so the
  // restore takes the shrink branch.
  PerThreadARC<BlockTX> stale_block_tx(
      db_, cost_model_, background_commit_worker_, 2,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(stale_block_tx.try_acquire_reference());
  InvokeTX stale_tx(stale_block_tx);

  auto depth0 = make_consume_insert_delta(/*partial=*/1, {0xAA});
  ASSERT_TRUE(stale_tx.request_retrocausal_queue(queue_key, std::move(depth0),
                                                 kNoFlags));

  int savepoint = stale_tx.create_savepoint();
  auto depth1 = make_consume_insert_delta(/*partial=*/1, {0xAA, 0xBB});
  ASSERT_TRUE(stale_tx.request_retrocausal_queue(queue_key, std::move(depth1),
                                                 kNoFlags));

  // A sibling block-2 deletes the same queue and commits, pruning block 1 from
  // the live DAO and invalidating the stale block (as invalidate_siblings
  // would during commit publication).
  PerThreadARC<BlockTX> sibling_block_tx(
      db_, cost_model_, background_commit_worker_, 2,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(sibling_block_tx.try_acquire_reference());
  {
    InvokeTX sibling_tx(sibling_block_tx);
    ASSERT_TRUE(sibling_tx.request_deletion(queue_key, kNoFlags));
    ASSERT_TRUE(sibling_tx.sync_balance_locks());
    ASSERT_TRUE(sibling_tx.commit());
  }
  ASSERT_TRUE(sibling_block_tx.get().close(parent_hash));
  stale_block_tx.get().invalidate();
  ASSERT_TRUE(sibling_block_tx.get().commit());
  ASSERT_FALSE(db_.read_retrocausal_queue_block(queue_key, 1));

  // Roll back the savepoint. The restore re-derives the depth-0 consume cost by
  // reading the now-deleted block 1. Before the fix this asserted(ret) and
  // crashed; now it must return cleanly.
  stale_tx.rollback_to_savepoint(savepoint - 1);

  // The block stays invalidated and the caller observes kStaleBlock on its next
  // locked operation.
  EXPECT_TRUE(stale_block_tx.get().is_invalidated());
  std::array<std::byte, 1> follow_up_buf{std::byte{0x01}};
  auto follow_up = stale_tx.request_bytes(other_key, follow_up_buf, kNoFlags);
  ASSERT_FALSE(follow_up.has_value());
  EXPECT_EQ(follow_up.error().code(), HogDbCode::kStaleBlock);
}

// Regression test for #2959: an InvokeTX that still owns its counted BlockTX
// reference must release it when destroyed, so the reference always outlives
// destructor-time cleanup (abort/assert_is_valid dereference the block).
TEST_F(HogDbTest, InvokeTxDestructorReleasesBlockTxReference)
{
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(block_tx.try_acquire_reference());
  {
    InvokeTX invoke_tx(block_tx);
  }
  // The InvokeTX held the only reference; after its destruction, shutdown
  // must see no outstanding references.
  EXPECT_TRUE(block_tx.initiate_shutdown());
}

// Companion to the above: moving an InvokeTX (as RPCContext::get_invoke_tx
// does when inserting into its map) transfers the reference, so destroying
// both the moved-from and moved-to objects releases it exactly once (a
// double release would corrupt the refcount and trip the shutdown CHECKs).
TEST_F(HogDbTest, InvokeTxMoveTransfersBlockTxReference)
{
  PerThreadARC<BlockTX> block_tx(
      db_, cost_model_, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(block_tx.try_acquire_reference());
  {
    InvokeTX source(block_tx);
    InvokeTX moved(std::move(source));
  }
  EXPECT_TRUE(block_tx.initiate_shutdown());
}

TEST_F(HogDbTest, ExclusiveRCQCommitStaleBlockExceedsReservedStorageCost)
{
  constexpr auto kNoFlags = std::to_underlying(StorageDeltaFlags::None);
  constexpr auto kExclusiveFlags =
      std::to_underlying(StorageDeltaFlags::ExclusiveLock);

  StorageCostModel rcq_cost_model(StorageCostModelXdr{
      .ext = ExtensionPoint(0),
      .base_data_item_cost = 12000,
      .bytestring_cost_per_byte = 10,
      .base_contract_deployment_cost = 12000,
      .contract_deployment_cost_per_byte = 10,
      .auth_per_key_cost = 1111,
      .rcq_cost_per_entry = 8,
      .replay_cache_cost_per_entry = 7,
      .balance_cost = 0,
  });

  Address addr = make_address(kAddress + 302);
  ItemKey key = make_key(kAddress + 302, 1);
  setup_contract_address(addr);
  ASSERT_FALSE(db_.read_retrocausal_queue_metadata(key));

  auto make_insert_delta = [](uint8_t byte) {
    RetrocausalQueueDelta delta;
    delta.insert.added_entries.push_back(QueueEntry{byte});
    return delta;
  };

  const int128_t one_entry_cost = rcq_cost_model.get_retrocausal_queue_cost(1);
  ASSERT_EQ(one_entry_cost, int128_t{12008});
  ASSERT_EQ(rcq_cost_model.get_retrocausal_queue_cost(2) - one_entry_cost,
            int128_t{8});

  StorageLongHash parent_hash = db_.compute_full_db_hash();
  PerThreadARC<BlockTX> stale_block_tx(
      db_, rcq_cost_model, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));

  ASSERT_TRUE(stale_block_tx.try_acquire_reference());
  InvokeTX stale_tx(stale_block_tx);
  ASSERT_TRUE(stale_tx.request_deletion(key, kExclusiveFlags));
  auto stale_delta = make_insert_delta(0xAA);
  ASSERT_TRUE(stale_tx.request_retrocausal_queue(key, std::move(stale_delta),
                                                 kNoFlags));
  ASSERT_TRUE(stale_tx.sync_balance_locks());

  PerThreadARC<BlockTX> sibling_block_tx(
      db_, rcq_cost_model, background_commit_worker_, 1,
      BlockExecutionMode::kBlockExecutionModeProposal,
      static_cast<uint32_t>(kMaxSavepointDepth));
  ASSERT_TRUE(sibling_block_tx.try_acquire_reference());
  {
    InvokeTX sibling_tx(sibling_block_tx);
    auto sibling_delta = make_insert_delta(0xBB);
    ASSERT_TRUE(sibling_tx.request_retrocausal_queue(key,
                                                     std::move(sibling_delta),
                                                     kNoFlags));
    ASSERT_TRUE(sibling_tx.sync_balance_locks());
    ASSERT_TRUE(sibling_tx.commit());
  }

  ASSERT_TRUE(sibling_block_tx.get().close(parent_hash));
  stale_block_tx.get().invalidate();
  ASSERT_TRUE(sibling_block_tx.get().commit());
  ASSERT_TRUE(db_.read_retrocausal_queue_metadata(key));

  // Before the fix, the stale exclusive commit computed a committed cost
  // (12016, one live sibling entry plus its own) exceeding the reserved
  // standalone cost (12008) and tripped InvokeTX::commit()'s CHECK_LE. The
  // exclusive commit path now rechecks staleness after reading the live DAO
  // and rejects the doomed block with kStaleBlock instead of aborting.
  auto r = stale_tx.commit();
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code(), HogDbCode::kStaleBlock);

  // The failed commit poisons the BlockTX, which then refuses to close.
  EXPECT_TRUE(stale_block_tx.get().is_poisoned());
  EXPECT_FALSE(stale_block_tx.get().close(parent_hash).has_value());
}

// #4977: an observation-only RCQ commit over a bytestring snapshot refunds
// the bytestring's cost.  A later insert must not refund it again.
TEST_F(HogDbTest, ObservationOnlyRCQCommitRefundsSnapshotOnce)
{
  constexpr int128_t kInitialBalance = 10'000'000;
  constexpr auto kNoFlags = std::to_underlying(StorageDeltaFlags::None);
  Address owner = make_address(kAddress + 400);
  ItemKey key = make_item_key(owner, 1);
  std::array<std::byte, 1> bytes{std::byte{0x42}};
  QueueEntry entry{0x7a};

  ASSERT_TRUE(db_.write_address_balance(owner, kInitialBalance));
  ASSERT_TRUE(db_.write_bytes(key, bytes));
  StorageLongHash base_hash = db_.compute_full_db_hash();

  PerThreadARC<BlockTX> block(db_, cost_model_, background_commit_worker_, 1,
                              BlockExecutionMode::kBlockExecutionModeValidation,
                              static_cast<uint32_t>(kMaxSavepointDepth));
  for (bool observe : {true, false}) {
    ASSERT_TRUE(block.try_acquire_reference());
    InvokeTX tx(block);
    RetrocausalQueueDelta delta;
    if (observe) {
      delta.observed_concurrent_entries.push_back(entry);
    }
    else {
      delta.insert.added_entries.push_back(entry);
    }
    ASSERT_TRUE(tx.request_retrocausal_queue(key, std::move(delta), kNoFlags));
    ASSERT_TRUE(tx.sync_balance_locks());
    ASSERT_TRUE(tx.commit());
  }

  auto hash = block.get().close(base_hash);
  ASSERT_TRUE(hash.has_value());
  ASSERT_TRUE(block.get().commit());
  EXPECT_EQ(*hash, db_.compute_full_db_hash());

  auto balance = db_.read_address_balance(owner);
  ASSERT_TRUE(balance.has_value());
  EXPECT_EQ(*balance, kInitialBalance +
                          cost_model_.get_bytestring_cost(bytes.size()) -
                          cost_model_.get_retrocausal_queue_cost(1));
}

} // namespace hogd

int
main(int argc, char *argv[])
{
  int ret = hogd::hogd_init(argc, argv, false);
  if (ret)
    return ret;
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
