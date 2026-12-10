#include "hogd/genesis/genesis_configuration.h"
#include "hogd/genesis/genesis_constants.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#ifdef HOGD_SHIELDED_POOL_DEVNET
#include "experiments/shielded_pool/devnet.h"
#endif

#ifdef HOGD_PRIVATE_INFERENCE_DEVNET
#include "experiments/private_inference/native_network.h"
#endif

#include "address_auth.hh"
#include "built_contracts/contract_loader.h"
#include "built_contracts/genesis_root.h"
#include "built_contracts/genesis_root.hh"
#include "contract.hh"
#include "genesis.hh"
#include "hogd/base/log.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "network_config.hh"
#include "precompiles.hh"
#include "storage_item.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/vec.h"

namespace hogd {

namespace {
std::tuple<std::int64_t, std::uint64_t>
make_contract_i128(int128_t value)
{
  return {static_cast<std::int64_t>(value >> 64),
          static_cast<std::uint64_t>(value)};
}

std::shared_ptr<const Contract>
make_native_contract(HogexecPrecompiledNativeContracts contract_id)
{
  auto out = std::make_shared<Contract>();
  out->contract_type(ContractType::kNative);
  out->native_contract_id() = contract_id;
  return out;
}

DeployedContractHash
make_deployed_contract_hash(std::shared_ptr<const Contract> const &contract)
{
  assert(contract);
  switch (contract->contract_type()) {
  case ContractType::kNative:
  case ContractType::kMockTest:
    return DeployedContractHash{.hash = sha256(*contract),
                                .contract_size = 0,
                                .contract_type = contract->contract_type()};
  case ContractType::kRv32:
    return DeployedContractHash{.hash = sha256(*contract),
                                .contract_size = static_cast<uint32_t>(
                                    contract->rv32_contract().data.size()),
                                .contract_type = ContractType::kRv32};
  }
  // ContractType is an XDR union discriminant, rejected at parse time if it is
  // not one of the arms above, so this is unreachable.
  panic("make_deployed_contract_hash: unsupported contract type: {}",
        contract->contract_type());
}
} // namespace

DeployedContractHash
native_default_wallet_hash()
{
  return make_deployed_contract_hash(make_native_contract(
      HogexecPrecompiledNativeContracts::kNativeContractDefaultWallet));
}

void
visit_genesis_execution_prerequisites(
    GenesisConfiguration const &config,
    std::function<void(std::shared_ptr<const Contract>)> const &visit_contract,
    std::function<void(ContractAddress const &,
                       DeployedContractHash const &)> const &visit_deployment,
    std::function<void(ContractAddress const &, AddressAuthData const &)> const
        &visit_auth_data)
{
  auto root = std::make_shared<Contract>(config.root_contract);
  visit_contract(root);
  visit_deployment(kGenesisRootContractAddress,
                   make_deployed_contract_hash(root));

  AddressAuthData root_auth{};
  root_auth.required_weight = 0;
  root_auth.last_written_height = 0;
  visit_auth_data(kGenesisRootContractAddress, root_auth);

#ifdef HOGD_PRIVATE_INFERENCE_DEVNET
  if (config.network_hash == private_inference::kNetwork ||
      private_inference::is_shared_network(config.network_hash)) {
    auto evaluator =
        make_native_contract(static_cast<HogexecPrecompiledNativeContracts>(
            private_inference::kNativeId));
    visit_contract(evaluator);
    visit_deployment(private_inference::kAddress,
                     make_deployed_contract_hash(evaluator));
  }
#endif
#ifdef HOGD_SHIELDED_POOL_DEVNET
  if (config.network_hash == shielded_pool::kNetwork) {
    auto pool = make_native_contract(static_cast<HogexecPrecompiledNativeContracts>(shielded_pool::kNativeId));
    visit_contract(pool);
    visit_deployment(shielded_pool::kAddress, make_deployed_contract_hash(pool));
  }
#endif
  auto token = make_native_contract(
      HogexecPrecompiledNativeContracts::kNativeContractNativeToken);
  visit_contract(token);
  visit_deployment(kNativeTokenContractAddress,
                   make_deployed_contract_hash(token));

  auto wallet = make_native_contract(
      HogexecPrecompiledNativeContracts::kNativeContractDefaultWallet);
  visit_contract(wallet);
}

std::shared_ptr<const Contract>
load_stock_genesis_root_contract()
{
  auto contract = std::make_shared<Contract>(ContractType::kRv32);
  contract->rv32_contract() = load_contract_blob("genesis_root.rv32a");
  return contract;
}

NetworkConfig
stock_network_config()
{
  // Stating every parameter keeps any later default change visible in the
  // config hash.
  return NetworkConfigParams::stated_defaults();
}

GenesisConfiguration
GenesisConfigurationBuilder::build(NetworkHash const &network_hash,
                                   StorageCostModel const &cost_model,
                                   Contract const &root_contract,
                                   NetworkConfig const &network_config) const
{
  CHECK_EQ(root_contract.contract_type(), ContractType::kRv32);
  CHECK(!root_contract.rv32_contract().data.empty());

  return GenesisConfiguration{
      .network_hash = network_hash,
      .storage_cost_model = cost_model.to_xdr(),
      .network_config = network_config,
      .root_contract = root_contract,
      .default_wallet =
          default_wallet_override_.value_or(native_default_wallet_hash()),
  };
}

std::expected<std::vector<SignedTransaction>, GenesisCeremonyError>
GenesisConfigurationBuilder::try_make_genesis_ceremony_transactions(
    StorageCostModel const &cost_model) const
{
  using root_meta_t = ContractTraitMeta<genesis_root::GenesisRoot>;
  // Ample for a distribution chunk, and within the default max_tx_gas: a
  // chain whose cap refused its own ceremony could not reach height 1.
  constexpr static GasAmount kDistributionGas = 1'000'000'000;
  // RV32 contracts have a 64 KiB address space. Keep the decoded distribution
  // vector comfortably below that limit, including allocator and contract
  // stack space. A ceremony is one atomic height-1 block, but it may contain
  // several root transactions.
  constexpr static std::size_t kDistributionsPerTransaction = 16;
  // The same limit in bytes, for initializers with large calldata: the stock
  // distributor holds several copies of each initializer's calldata, and
  // fails at about 10 KiB of it (five ML-DSA-65 public keys pass, six fail).
  // A single initializer over the budget is an error here, not a height-1
  // block that cannot execute.
  constexpr static std::size_t kInitializerCalldataBytesPerTransaction = 4096;
  // Full transactions of initializers up to 256 bytes split only by count, as
  // they did before the byte budget, so those ceremonies do not change.
  static_assert(kDistributionsPerTransaction * 256 <=
                kInitializerCalldataBytesPerTransaction);

  auto initializer_bytes = [](Entry const &entry) -> std::size_t {
    auto const *deployment = std::get_if<Deployment>(&entry.target);
    return deployment != nullptr ? deployment->calldata.size() : 0;
  };
  for (Entry const &entry : entries_) {
    if (initializer_bytes(entry) > kInitializerCalldataBytesPerTransaction) {
      return std::unexpected(GenesisCeremonyError::kInitializerTooLarge);
    }
  }

  // [begin, end) of each ceremony transaction's entries. Every entry fits a
  // transaction on its own, so each chunk takes at least one.
  std::vector<std::pair<std::size_t, std::size_t>> chunks;
  for (std::size_t begin = 0; begin < entries_.size();) {
    std::size_t end = begin;
    std::size_t calldata_bytes = 0;
    while (end < entries_.size() &&
           end - begin < kDistributionsPerTransaction &&
           calldata_bytes + initializer_bytes(entries_[end]) <=
               kInitializerCalldataBytesPerTransaction) {
      calldata_bytes += initializer_bytes(entries_[end]);
      ++end;
    }
    chunks.emplace_back(begin, end);
    begin = end;
  }
  // No entries still make one (empty) ceremony transaction.
  if (chunks.empty()) {
    chunks.emplace_back(0, 0);
  }

  // Every transaction executes independently against the height-0 snapshot,
  // so make each one self-funding. The minted funding is consumed by the rows
  // that transaction creates; no economic state needs to be prewritten.
  const uint128_t root_funding =
      static_cast<uint128_t>(cost_model.get_balance_cost()) +
      static_cast<uint128_t>(cost_model.get_replay_cache_cost(1));
  const uint128_t token_funding =
      static_cast<uint128_t>(cost_model.get_balance_cost()) +
      static_cast<uint128_t>(cost_model.get_nnint_cost());

  // The root contract mints each distribution plus enough native token to
  // create the root replay/balance rows and token supply/balance rows for every
  // ceremony transaction. Total supply is a nonnegative int128, so reject the
  // artifact before emitting transactions if all of those mints would take it
  // past INT128_MAX.
  auto remaining_supply =
      static_cast<uint128_t>(std::numeric_limits<int128_t>::max());
  const std::size_t transaction_count = chunks.size();
  for (std::size_t i = 0; i < transaction_count; ++i) {
    if (root_funding > remaining_supply) {
      return std::unexpected(GenesisCeremonyError::kSupplyExceeded);
    }
    remaining_supply -= root_funding;
    if (token_funding > remaining_supply) {
      return std::unexpected(GenesisCeremonyError::kSupplyExceeded);
    }
    remaining_supply -= token_funding;
  }
  for (Entry const &entry : entries_) {
    if (entry.amount < 0) {
      return std::unexpected(GenesisCeremonyError::kNegativeDistribution);
    }
    const auto amount = static_cast<uint128_t>(entry.amount);
    if (amount > remaining_supply) {
      return std::unexpected(GenesisCeremonyError::kSupplyExceeded);
    }
    remaining_supply -= amount;
  }

  std::vector<SignedTransaction> transactions;
  transactions.reserve(transaction_count);

  for (auto const &[begin, end] : chunks) {
    x23::Vec<genesis_root::Distribution, UINT32_MAX> distributions;
    x23::Vec<genesis_root::AccountAllocation, UINT32_MAX> account_allocations;
    decltype(Transaction{}.contracts_to_deploy) contracts_to_deploy;
    std::unordered_set<SHA256Hash, SipHash24Hasher> attached_contract_hashes;
    distributions.reserve(end - begin);
    attached_contract_hashes.reserve(end - begin);
    for (std::size_t i = begin; i < end; ++i) {
      auto const &entry = entries_[i];
      if (auto const *address = std::get_if<ContractAddress>(&entry.target)) {
        account_allocations.push_back(genesis_root::AccountAllocation{
            .address = *address,
            .allocation = to_xdr(entry.amount),
        });
      }
      else {
        auto const &deployment = std::get<Deployment>(entry.target);
        distributions.push_back(genesis_root::Distribution{
            .nonce = deployment.initial_nonce,
            .contract_hash = deployment.contract_hash,
            .initializer = deployment.entrypoint,
            .initializer_calldata = deployment.calldata,
            .allocation = to_xdr(entry.amount),
        });
        // Attach each distinct artifact only once within the transaction.
        if (attached_contract_hashes.insert(deployment.contract_hash).second) {
          contracts_to_deploy.push_back(*deployment.deployed_contract);
        }
      }
    }

    // Fail where the artifact is built, not at a height-1 block the chain's
    // own rules refuse to execute.
    if (contracts_to_deploy.size() > kDefaultMaxNewContractsPerTx) {
      return std::unexpected(GenesisCeremonyError::kTooManyDistinctContracts);
    }

    transactions.push_back(SignedTransaction{
        .tx = Transaction{
            .invocation = root_meta_t::make_invocation<u8"distribute">(
                kGenesisRootContractAddress, kDistributionGas, distributions,
                account_allocations,
                make_contract_i128(static_cast<int128_t>(root_funding)),
                make_contract_i128(static_cast<int128_t>(token_funding))),
            // Every ceremony transaction invokes the root, and hog-db keeps
            // at most kReplayCacheNoncesMaxLen nonces per address and expiry
            // height, so each run of that many moves one height down.
            .uniquifier =
                {
                    .block_expiry_height =
                        std::numeric_limits<BlockHeight>::max() -
                        static_cast<BlockHeight>(transactions.size() /
                                                 kReplayCacheNoncesMaxLen),
                    .nonce = transactions.size(),
                },
            .contracts_to_deploy = std::move(contracts_to_deploy),
        }});
  }
  return transactions;
}

std::vector<SignedTransaction>
GenesisConfigurationBuilder::make_genesis_ceremony_transactions(
    StorageCostModel const &cost_model) const
{
  auto transactions = try_make_genesis_ceremony_transactions(cost_model);
  CHECK(transactions.has_value());
  return std::move(*transactions);
}

ContractAddress
calculate_genesis_deployment_address(SHA256Hash const &contract_hash,
                                     SHA256Hash const &nonce)
{
  ContractDeploymentHashPreimage preimage{
      .deployer_address = kGenesisRootContractAddress,
      .nonce = nonce,
      .contract_hash = contract_hash,
  };

  return sha256(preimage);
}

void
GenesisConfigurationBuilder::add_account_allocation(
    ContractAddress const &address, int128_t amount)
{
  entries_.push_back({.target = address, .amount = amount});
}

void
GenesisConfigurationBuilder::add_distribution(
    std::shared_ptr<const Contract> const &contract, SHA256Hash const &nonce,
    ContractEntrypointID entrypoint, Calldata calldata, int128_t amount)
{
  entries_.push_back({
      .target =
          Deployment{
              .initial_nonce = nonce,
              .contract_hash = sha256(*contract),
              .entrypoint = entrypoint,
              .calldata = std::move(calldata),
              .deployed_contract = contract,
          },
      .amount = amount,
  });
}
} // namespace hogd
