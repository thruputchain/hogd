#include <gtest/gtest.h>

#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "address_auth.hh"
#include "built_contracts/contract_loader.h"
#include "consensus.hh"
#include "contract.hh"
#include "db_sched.hh"
#include "genesis.hh"
#include "hog_exec_constants.hh"
#include "hogd/base/io.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/rpc_message_size.h"
#include "hogd/base/status.h"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/genesis/genesis_configuration.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/rpc_context.h"
#include "hogd/hog_db/rpc_from_sched.h"
#include "hogd/hog_exec/common/limits.h"
#include "hogd/hog_exec/runtime/rv32/program.h"
#include "hogd/hog_mempool/config_hash.h"
#include "hogd/ramdb/db.h"
#include "hogd/ramdb/db_status.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "network_config.hh"
#include "storage_item.hh"
#include "syscall.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/tests/death_test.h"

namespace hogd {

// NOLINTBEGIN(bugprone-unchecked-optional-access)

namespace {
constexpr auto kContractCeiling =
    static_cast<uint32_t>(kContractSizeCeilingBytes);
} // namespace

// A genesis states max_bytestring_len, and the wire type only admits values up
// to kBytestringCeilingLen. Loading is the one place that bound is checked, so
// a chain naming more has to be refused here rather than aborting later on a
// write the syscall let through. The same goes for max_contract_size_bytes
// against what this build can store and commit.
class GenesisConfigValidationTest : public testing::Test {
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
    ctx_opt_.emplace(HogDbDAO(RAMDB(std::move(*db))), nullptr);
  }

  // Loads a genesis stating `max_bytestring_len` and reports the result. The
  // header is built to match, so anything other than OK is this parameter's
  // check rather than the canonicity or hash gates ahead of it.
  DbSchedResult load_with_bytestring_limit(uint32_t max_bytestring_len)
  {
    NetworkConfig config = stock_network_config();
    NetworkConfigParams::set_param(config,
                                   ConfigParamID::kConfigParamMaxBytestringLen,
                                   max_bytestring_len);
    return load(config, std::nullopt);
  }

  // Loads a genesis stating `max_contract_size_bytes` and
  // `max_new_contracts_per_tx` and reports the result. Both, because the
  // commit-batch bound is on the pair.
  DbSchedResult load_with_contract_limits(uint32_t max_contract_size_bytes,
                                          uint32_t max_new_contracts_per_tx)
  {
    NetworkConfig config = stock_network_config();
    NetworkConfigParams::set_param(
        config, ConfigParamID::kConfigParamMaxContractSizeBytes,
        max_contract_size_bytes);
    NetworkConfigParams::set_param(
        config, ConfigParamID::kConfigParamMaxNewContractsPerTx,
        max_new_contracts_per_tx);
    return load(config, std::nullopt);
  }

  // Loads a genesis naming `default_wallet` and reports the result.
  DbSchedResult
  load_with_default_wallet(DeployedContractHash const &default_wallet)
  {
    return load(stock_network_config(), default_wallet);
  }

  // Loads a genesis built from `config`, overriding the default wallet where
  // one is given. The header is always built to match, so anything other than
  // OK comes from a check past the canonicity and hash gates.
  DbSchedResult load(NetworkConfig const &config,
                     std::optional<DeployedContractHash> const &default_wallet)
  {
    GenesisConfigurationBuilder builder;
    if (default_wallet.has_value()) {
      builder.set_default_wallet(*default_wallet);
    }
    const StorageCostModel cost_model = StorageCostModel::default_cost_model();
    GenesisConfiguration genesis =
        builder.build(NetworkHash{}, cost_model,
                      *load_stock_genesis_root_contract(), config);

    ConsensusValue value{};
    value.proposal_header.block_height = 0;
    value.proposal_header.network_hash = genesis.network_hash;
    value.proposal_header.config_hash = compute_config_hash(genesis);

    HogDbSchedRpc sched_rpc(*ctx_opt_);
    return sched_rpc.dbsched_load_genesis_configuration(std::move(genesis),
                                                        std::move(value))();
  }

  std::optional<RPCContext> ctx_opt_;
};

// recover_to_height finds the block at height h as the commit with LSN h, so
// genesis must be the first commit in the database.
TEST_F(GenesisConfigValidationTest, DiesIfGenesisIsNotTheFirstCommit)
{
  // RPCContext starts a thread, so the child must re-exec instead of fork.
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  ASSERT_TRUE(ctx_opt_->get_db().commit().has_value());
  X23_EXPECT_DEATH((void)load(stock_network_config(), std::nullopt),
                   "CHECK FAILED");
}

// The ceiling itself is admissible: it is the largest bytestring the wire
// format carries, so a chain may configure exactly it.
TEST_F(GenesisConfigValidationTest, AcceptsBytestringLimitAtCeiling)
{
  EXPECT_EQ(load_with_bytestring_limit(
                static_cast<uint32_t>(kBytestringCeilingLen)),
            DbSchedResult::DbSchedResultOK);
}

// One byte past it is refused. Without this the write path would admit a
// bytestring no peer could decode, and BytestringItem::validate would turn a
// configuration error into an abort.
TEST_F(GenesisConfigValidationTest, RejectsBytestringLimitAboveCeiling)
{
  EXPECT_EQ(load_with_bytestring_limit(
                static_cast<uint32_t>(kBytestringCeilingLen) + 1),
            DbSchedResult::DbSchedResultError);
}

// A database loads genesis once, so each case below ends in at most one
// successful load, after any it expects refused.

// max_subtransaction_output_bytes may be as large as one executor->HogDb
// message; one byte past that is refused.
TEST_F(GenesisConfigValidationTest, BoundsSubtransactionOutputLimitByLink)
{
  const auto load_with_limit = [this](uint32_t limit) {
    NetworkConfig config = stock_network_config();
    NetworkConfigParams::set_param(
        config, ConfigParamID::kConfigParamMaxSubtransactionOutputBytes, limit);
    return load(config, std::nullopt);
  };
  constexpr auto kLinkCap = static_cast<uint32_t>(kBulkRpcMaxMessageSize);
  EXPECT_EQ(load_with_limit(kLinkCap + 1), DbSchedResult::DbSchedResultError);
  EXPECT_EQ(load_with_limit(kLinkCap), DbSchedResult::DbSchedResultOK);
}

// A contract at the ceiling loads with the stock attachment count; one byte
// past it is refused.
TEST_F(GenesisConfigValidationTest, BoundsContractSizeLimitByCeiling)
{
  EXPECT_EQ(load_with_contract_limits(kContractCeiling + 1, 1),
            DbSchedResult::DbSchedResultError);
  const uint32_t stock_count =
      NetworkConfigParams(stock_network_config().v0()).max_new_contracts_per_tx;
  EXPECT_EQ(load_with_contract_limits(kContractCeiling, stock_count),
            DbSchedResult::DbSchedResultOK);
}

// The commit-batch bound is on what a transaction can realize, not the
// product of the two maxima, so a count at the ceiling still loads. Pinned
// from the constants.
TEST_F(GenesisConfigValidationTest, CommitBatchIsNotTheProductOfTheMaxima)
{
  constexpr size_t kBatchOverhead = 1_KiB;
  const auto product_fits = static_cast<uint32_t>(
      (kExecToDbMessageCap - kBatchOverhead) / kMaxSerializedContractBytes);
  ASSERT_GE(product_fits, 1U);
  EXPECT_EQ(load_with_contract_limits(kContractCeiling, product_fits + 1),
            DbSchedResult::DbSchedResultOK);
}

// Past the count whose per-row slack alone overflows the message, the pair is
// refused whatever the size, and one fewer is admitted.
TEST_F(GenesisConfigValidationTest,
       CommitBatchIsBoundedByWhatATransactionCarries)
{
  constexpr size_t kBatchOverhead = 1_KiB;
  const auto slack_fits = static_cast<uint32_t>(
      (kExecToDbMessageCap - kBatchOverhead - kContractSizeCeilingBytes) /
      kSerializedContractEnvelopeBytes);
  ASSERT_GT(slack_fits, 1U);
  EXPECT_EQ(load_with_contract_limits(kContractCeiling, slack_fits + 1),
            DbSchedResult::DbSchedResultError);
  EXPECT_EQ(load_with_contract_limits(1_KiB, slack_fits + 1),
            DbSchedResult::DbSchedResultError);
  EXPECT_EQ(load_with_contract_limits(kContractCeiling, slack_fits),
            DbSchedResult::DbSchedResultOK);
}

// Savepoint depth may be lowered freely and raised up to the executor's
// ceiling; past it the executor could not honour the configuration.
TEST_F(GenesisConfigValidationTest, BoundsSavepointDepthByExecutorCeiling)
{
  auto load_with_savepoint_depth = [&](uint32_t depth) {
    NetworkConfig config = stock_network_config();
    NetworkConfigParams::set_param(config,
                                   ConfigParamID::kConfigParamMaxSavepointDepth,
                                   depth);
    return load(config, std::nullopt);
  };
  EXPECT_EQ(load_with_savepoint_depth(kSavepointDepthCeiling + 1),
            DbSchedResult::DbSchedResultError);
  EXPECT_EQ(load_with_savepoint_depth(kSavepointDepthCeiling),
            DbSchedResult::DbSchedResultOK);
}

// Root commits need one savepoint even when child TryInvokes are disabled.
TEST_F(GenesisConfigValidationTest, RequiresSavepointForRootCommit)
{
  NetworkConfig config = stock_network_config();
  NetworkConfigParams::set_param(config,
                                 ConfigParamID::kConfigParamMaxSavepointDepth,
                                 0);
  EXPECT_EQ(load(config, std::nullopt), DbSchedResult::DbSchedResultError);
  NetworkConfigParams::set_param(config,
                                 ConfigParamID::kConfigParamMaxSavepointDepth,
                                 1);
  EXPECT_EQ(load(config, std::nullopt), DbSchedResult::DbSchedResultOK);
}

// The RV32 bounds may be raised up to what the VM provisions and translates.
TEST_F(GenesisConfigValidationTest, BoundsRv32LimitsByVmCeilings)
{
  auto load_with_rv32 = [&](ConfigParamID id, uint32_t value) {
    NetworkConfig config = stock_network_config();
    NetworkConfigParams::set_param(config, id, value);
    return load(config, std::nullopt);
  };
  EXPECT_EQ(load_with_rv32(ConfigParamID::kConfigParamMaxRv32CodeBytes,
                           rv32::kCodeCeilingBytes + 1),
            DbSchedResult::DbSchedResultError);
  EXPECT_EQ(load_with_rv32(ConfigParamID::kConfigParamMaxRv32MemoryBytes,
                           rv32::kMemoryCeilingBytes + 1),
            DbSchedResult::DbSchedResultError);
  EXPECT_EQ(load_with_rv32(ConfigParamID::kConfigParamMaxRv32MemoryBytes,
                           rv32::kMemoryCeilingBytes),
            DbSchedResult::DbSchedResultOK);
}

TEST_F(GenesisConfigValidationTest, AcceptsRv32CodeLimitAtVmCeiling)
{
  NetworkConfig config = stock_network_config();
  NetworkConfigParams::set_param(config,
                                 ConfigParamID::kConfigParamMaxRv32CodeBytes,
                                 rv32::kCodeCeilingBytes);
  EXPECT_EQ(load(config, std::nullopt), DbSchedResult::DbSchedResultOK);
}

// The admitted versions must be a range within the formats this build reads.
TEST_F(GenesisConfigValidationTest, BoundsRv32ArtifactVersionsByVmFormats)
{
  auto load_with_versions = [&](uint32_t min, uint32_t max) {
    NetworkConfig config = stock_network_config();
    NetworkConfigParams::set_param(
        config, ConfigParamID::kConfigParamMinRv32ArtifactVersion, min);
    NetworkConfigParams::set_param(
        config, ConfigParamID::kConfigParamMaxRv32ArtifactVersion, max);
    return load(config, std::nullopt);
  };
  constexpr uint32_t kOldest = kMinRv32ArtifactVersion;
  constexpr uint32_t kNewest = kMaxRv32ArtifactVersion;
  ASSERT_LT(kOldest, kNewest);

  EXPECT_EQ(load_with_versions(kOldest - 1, kNewest),
            DbSchedResult::DbSchedResultError);
  EXPECT_EQ(load_with_versions(kOldest, kNewest + 1),
            DbSchedResult::DbSchedResultError);
  EXPECT_EQ(load_with_versions(kNewest, kOldest),
            DbSchedResult::DbSchedResultError);
  EXPECT_EQ(load_with_versions(kNewest, kNewest),
            DbSchedResult::DbSchedResultOK);
}

// The admitted syscall API minors must be a range within what this build
// implements.
TEST_F(GenesisConfigValidationTest, BoundsSyscallApiMinorsByTheBuild)
{
  // set_param states every lower id, so build the list by hand to state a
  // value the named setters would refuse.
  auto load_with_minors = [&](uint32_t min, uint32_t max) {
    NetworkConfig config = stock_network_config();
    auto &params = config.v0().params;
    params.at(std::to_underlying(ConfigParamID::kConfigParamMinSyscallApiMinor))
        .min_syscall_api_minor() = min;
    params.at(std::to_underlying(ConfigParamID::kConfigParamMaxSyscallApiMinor))
        .max_syscall_api_minor() = max;
    return load(config, std::nullopt);
  };
  constexpr uint32_t kNewest = kSyscallApiMinor;
  ASSERT_GT(kNewest, 0U);

  EXPECT_EQ(load_with_minors(0, kNewest + 1),
            DbSchedResult::DbSchedResultError);
  EXPECT_EQ(load_with_minors(kNewest, kNewest - 1),
            DbSchedResult::DbSchedResultError);
  EXPECT_EQ(load_with_minors(kNewest, kNewest), DbSchedResult::DbSchedResultOK);
}

TEST_F(GenesisConfigValidationTest, AcceptsOnlyTheOldestRv32ArtifactVersion)
{
  NetworkConfig config = stock_network_config();
  NetworkConfigParams::set_param(
      config, ConfigParamID::kConfigParamMaxRv32ArtifactVersion,
      kMinRv32ArtifactVersion);
  EXPECT_EQ(load(config, std::nullopt), DbSchedResult::DbSchedResultOK);
}

// Genesis writes its deployments outside any block, so it writes their
// refcount rows itself: each code hash the prerequisites deploy is counted once
// per address. The default wallet's code is written but deployed to no
// address (an address with no metadata row runs it implicitly), so it has no
// refcount row.
TEST_F(GenesisConfigValidationTest, WritesRefcountsForGenesisDeployments)
{
  ASSERT_EQ(load(stock_network_config(), std::nullopt),
            DbSchedResult::DbSchedResultOK);

  GenesisConfiguration genesis = GenesisConfigurationBuilder().build(
      NetworkHash{}, StorageCostModel::default_cost_model(),
      *load_stock_genesis_root_contract(), stock_network_config());
  std::unordered_map<SHA256Hash, uint64_t, SipHash24Hasher> deployed;
  std::vector<SHA256Hash> written;
  visit_genesis_execution_prerequisites(
      genesis,
      [&written](std::shared_ptr<const Contract> const &contract) {
        written.push_back(sha256(*contract));
      },
      [&deployed](ContractAddress const & /*address*/,
                  DeployedContractHash const &hash) { ++deployed[hash.hash]; },
      [](ContractAddress const & /*address*/,
         AddressAuthData const & /*auth*/) {});
  ASSERT_FALSE(deployed.empty());

  HogDbDAO &db = ctx_opt_->get_db();
  for (auto const &[hash, count] : deployed) {
    auto stored = db.read_contract_refcount(hash);
    ASSERT_TRUE(stored);
    EXPECT_EQ(*stored, count);
  }
  for (auto const &hash : written) {
    if (deployed.contains(hash)) {
      continue;
    }
    auto stored = db.read_contract_refcount(hash);
    ASSERT_TRUE(stored);
    EXPECT_EQ(*stored, 0U);
  }
  auto wallet = db.read_contract_refcount(native_default_wallet_hash().hash);
  ASSERT_TRUE(wallet);
  EXPECT_EQ(*wallet, 0U);
}

// The stock wallet is written among the genesis prerequisites, so a genesis
// that does not override it loads.
TEST_F(GenesisConfigValidationTest, AcceptsStockDefaultWallet)
{
  EXPECT_EQ(load_with_default_wallet(native_default_wallet_hash()),
            DbSchedResult::DbSchedResultOK);
}

// So is one naming a wallet with no height-0 contract row. A chain may fund
// its accounts with its own wallet artifact and name that as its default, and
// the ceremony attaches that code in the height-1 block -- so requiring the
// row here would refuse a supported chain. validate_recovered_tip carries the
// requirement instead, from the ceremony onward.
TEST_F(GenesisConfigValidationTest, AcceptsDefaultWalletTheCeremonyDeploys)
{
  DeployedContractHash ceremony_deployed = native_default_wallet_hash();
  ceremony_deployed.hash.fill(0xE7);
  EXPECT_EQ(load_with_default_wallet(ceremony_deployed),
            DbSchedResult::DbSchedResultOK);
}

TEST(GenesisCeremonyBuilder, DirectAllocationsRejectNegativeAndExcessSupply)
{
  const auto cost_model = StorageCostModel::default_cost_model();
  const ContractAddress account = sha256(uint64_t{123});
  GenesisConfigurationBuilder negative;
  negative.add_account_allocation(account, -1);
  auto negative_result =
      negative.try_make_genesis_ceremony_transactions(cost_model);
  ASSERT_FALSE(negative_result.has_value());
  EXPECT_EQ(negative_result.error(),
            GenesisCeremonyError::kNegativeDistribution);

  const int128_t supply = std::numeric_limits<int128_t>::max();
  const int128_t ceremony_funding = (2 * cost_model.get_balance_cost()) +
                                    cost_model.get_replay_cache_cost(1) +
                                    cost_model.get_nnint_cost();
  GenesisConfigurationBuilder excessive;
  excessive.add_account_allocation(account, supply - ceremony_funding + 1);
  auto excessive_result =
      excessive.try_make_genesis_ceremony_transactions(cost_model);
  ASSERT_FALSE(excessive_result.has_value());
  EXPECT_EQ(excessive_result.error(), GenesisCeremonyError::kSupplyExceeded);

  GenesisConfigurationBuilder exact;
  exact.add_account_allocation(account, supply - ceremony_funding);
  auto exact_result = exact.try_make_genesis_ceremony_transactions(cost_model);
  ASSERT_TRUE(exact_result.has_value());
  ASSERT_EQ(exact_result->size(), 1);
  EXPECT_TRUE(exact_result->front().tx.contracts_to_deploy.empty());
}

TEST(GenesisCeremonyBuilder,
     MixedAllocationsShareBatchLimitAndFundingAccounting)
{
  const auto cost_model = StorageCostModel::default_cost_model();
  const int128_t supply = std::numeric_limits<int128_t>::max();
  const int128_t ceremony_funding = (2 * cost_model.get_balance_cost()) +
                                    cost_model.get_replay_cache_cost(1) +
                                    cost_model.get_nnint_cost();
  auto contract = std::make_shared<Contract>(ContractType::kRv32);
  contract->rv32_contract() = load_contract_blob("fibonacci.rv32a");
  GenesisConfigurationBuilder builder;
  builder.add_account_allocation(sha256(uint64_t{0}),
                                 supply - (2 * ceremony_funding));
  for (uint64_t index = 1; index < 15; ++index) {
    builder.add_account_allocation(sha256(index), 0);
  }
  builder.add_distribution(contract, sha256(uint64_t{100}), {}, {}, 0);
  builder.add_distribution(contract, sha256(uint64_t{101}), {}, {}, 0);
  auto result = builder.try_make_genesis_ceremony_transactions(cost_model);
  ASSERT_TRUE(result.has_value());
  ASSERT_EQ(result->size(), 2);
  EXPECT_EQ((*result)[0].tx.contracts_to_deploy.size(), 1);
  EXPECT_EQ((*result)[1].tx.contracts_to_deploy.size(), 1);
  EXPECT_EQ((*result)[0].tx.uniquifier.nonce, 0);
  EXPECT_EQ((*result)[1].tx.uniquifier.nonce, 1);

  // A third transaction needs its own root/token funding even for zero
  // allocations.
  for (uint64_t index = 17; index < 33; ++index) {
    builder.add_account_allocation(sha256(index), 0);
  }
  auto excessive = builder.try_make_genesis_ceremony_transactions(cost_model);
  ASSERT_FALSE(excessive.has_value());
  EXPECT_EQ(excessive.error(), GenesisCeremonyError::kSupplyExceeded);
}

// Initializers with large calldata, such as wallets that take an ML-DSA-65
// public key, split the ceremony by calldata bytes before the per-transaction
// count does: the distributor contract has a 64 KiB address space.
TEST(GenesisCeremonyBuilder, LargeInitializerCalldataSplitsByBytes)
{
  const auto cost_model = StorageCostModel::default_cost_model();
  auto contract = std::make_shared<Contract>(ContractType::kRv32);
  contract->rv32_contract() = load_contract_blob("fibonacci.rv32a");

  // 2,000 + 2,000 bytes fit one transaction's 4,096-byte budget; the third
  // entry starts a second transaction.
  GenesisConfigurationBuilder builder;
  for (uint64_t index = 0; index < 3; ++index) {
    builder.add_distribution(contract, sha256(index), {},
                             Calldata(2'000, uint8_t{0}), 0);
  }
  auto result = builder.try_make_genesis_ceremony_transactions(cost_model);
  ASSERT_TRUE(result.has_value());
  ASSERT_EQ(result->size(), 2);
  EXPECT_EQ((*result)[0].tx.uniquifier.nonce, 0);
  EXPECT_EQ((*result)[1].tx.uniquifier.nonce, 1);

  // An initializer of exactly the budget fills a transaction: a 1-byte one
  // after it starts the next. One byte more is an error at build time.
  GenesisConfigurationBuilder at_budget;
  at_budget.add_distribution(contract, sha256(uint64_t{10}), {},
                             Calldata(4'096, uint8_t{0}), 0);
  at_budget.add_distribution(contract, sha256(uint64_t{11}), {},
                             Calldata(1, uint8_t{0}), 0);
  auto at_budget_result =
      at_budget.try_make_genesis_ceremony_transactions(cost_model);
  ASSERT_TRUE(at_budget_result.has_value());
  EXPECT_EQ(at_budget_result->size(), 2);

  GenesisConfigurationBuilder oversized;
  oversized.add_distribution(contract, sha256(uint64_t{12}), {},
                             Calldata(4'097, uint8_t{0}), 0);
  auto oversized_result =
      oversized.try_make_genesis_ceremony_transactions(cost_model);
  ASSERT_FALSE(oversized_result.has_value());
  EXPECT_EQ(oversized_result.error(),
            GenesisCeremonyError::kInitializerTooLarge);

  // Initializers up to 256 bytes still pack 16 to a transaction.
  GenesisConfigurationBuilder small;
  for (uint64_t index = 0; index < 17; ++index) {
    small.add_distribution(contract, sha256(index + 100), {},
                           Calldata(256, uint8_t{0}), 0);
  }
  auto small_result = small.try_make_genesis_ceremony_transactions(cost_model);
  ASSERT_TRUE(small_result.has_value());
  EXPECT_EQ(small_result->size(), 2);
}

// Every ceremony transaction invokes the root, so past
// kReplayCacheNoncesMaxLen of them the uniquifiers move to the next expiry
// height down. Smaller ceremonies keep the maximum height.
TEST(GenesisCeremonyBuilder, LargeCeremoniesSpreadOverExpiryHeights)
{
  const auto cost_model = StorageCostModel::default_cost_model();
  GenesisConfigurationBuilder builder;
  const uint64_t txs = kReplayCacheNoncesMaxLen + 1;
  for (uint64_t index = 0; index < txs * 16; ++index) {
    builder.add_account_allocation(sha256(index), 0);
  }
  auto result = builder.try_make_genesis_ceremony_transactions(cost_model);
  ASSERT_TRUE(result.has_value());
  ASSERT_EQ(result->size(), txs);
  constexpr BlockHeight kMax = std::numeric_limits<BlockHeight>::max();
  EXPECT_EQ((*result)[0].tx.uniquifier.block_expiry_height, kMax);
  EXPECT_EQ((*result)[txs - 2].tx.uniquifier.block_expiry_height, kMax);
  EXPECT_EQ((*result)[txs - 1].tx.uniquifier.block_expiry_height, kMax - 1);
  EXPECT_EQ((*result)[txs - 1].tx.uniquifier.nonce, txs - 1);
}

// Ceremonies within the old limits (16 entries per transaction, initializers
// far under the byte budget) keep the exact bytes the builder made before the
// budget. The digest was taken from that builder, and moves only when the
// built fibonacci contract does (last: SDK 0.67.1).
TEST(GenesisCeremonyBuilder, SmallCeremoniesKeepTheirBytes)
{
  const auto cost_model = StorageCostModel::default_cost_model();
  auto contract = std::make_shared<Contract>(ContractType::kRv32);
  contract->rv32_contract() = load_contract_blob("fibonacci.rv32a");

  GenesisConfigurationBuilder builder;
  for (uint64_t index = 0; index < 40; ++index) {
    builder.add_account_allocation(sha256(index), 1'000 + index);
  }
  for (uint64_t index = 0; index < 20; ++index) {
    builder.add_distribution(contract, sha256(index + 1'000), {},
                             Calldata(index * 12, static_cast<uint8_t>(index)),
                             5 + index);
  }
  auto result = builder.try_make_genesis_ceremony_transactions(cost_model);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->size(), 4);
  SignedTransactionBatch batch;
  batch.append(result->begin(), result->end());
  const SHA256Hash digest = sha256(batch);
  EXPECT_EQ(encode_hex(std::as_bytes(std::span(digest))),
            "2b903f5ff38569efba03799906eea95d778781f45a7b4bad28c3d6fec92e259a");
}

// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace hogd
