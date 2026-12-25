#include "hogd/devnode/bootstrap_accounts.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "hogd/base/log.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/crypto/domain_separators.h"
#include "hogd/genesis/genesis_configuration.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "network_config.hh"
#include "types.hh"

namespace hogd {

namespace {

SHA256Hash
derive_labeled_hash(std::string_view seed, std::string_view label)
{
  SHA256Hasher hasher;
  hasher.update(std::as_bytes(std::span(seed.data(), seed.size())));
  constexpr char kSeparator = ':';
  hasher.update(std::as_bytes(std::span(&kSeparator, 1)));
  hasher.update(std::as_bytes(std::span(label.data(), label.size())));
  return hasher.finalize();
}

SHA256Hash
derive_account_secret_seed(std::string_view seed, std::uint32_t index)
{
  return derive_labeled_hash(seed, std::format("account-{}", index));
}

BootstrapAccountMetadata
append_bootstrap_account(GenesisConfigurationBuilder &builder,
                         std::string_view seed, std::uint32_t index,
                         std::uint64_t storage_tokens,
                         BootstrapAccountRole role)
{
  auto keypair = derive_bootstrap_account_keypair(seed, index);
  ContractAddress address = derive_bootstrap_account_address(keypair.first);
  builder.add_account_allocation(address,
                                 static_cast<int128_t>(storage_tokens));
  return BootstrapAccountMetadata{
      .index = index,
      .role = role,
      .address = address,
      .public_key = keypair.first,
      .initial_storage_tokens = storage_tokens,
      .storage_tokens = storage_tokens,
  };
}

std::expected<BootstrapAccountArtifact, std::string>
finish_bootstrap_artifact(GenesisConfigurationBuilder &builder,
                          std::vector<BootstrapAccountMetadata> accounts,
                          NetworkHash const &network_hash,
                          StorageCostModel const &cost_model,
                          NetworkConfig const &network_config)
{
  auto initialization_txs =
      builder.try_make_genesis_ceremony_transactions(cost_model);
  if (!initialization_txs.has_value()) {
    return std::unexpected<std::string>(
        "bootstrap accounts and ceremony funding exceed the native token "
        "supply");
  }
  return BootstrapAccountArtifact{
      .genesis_configuration =
          builder.build(network_hash, cost_model,
                        *load_stock_genesis_root_contract(), network_config),
      .initialization_txs = std::move(*initialization_txs),
      .accounts = std::move(accounts),
  };
}

} // namespace

std::expected<void, std::string>
add_local_network_config_override(LocalNetworkConfigOverrides &overrides,
                                  std::string_view assignment)
{
  const auto separator = assignment.find('=');
  if (separator == std::string_view::npos) {
    return std::unexpected<std::string>("--network-config expects NAME=VALUE");
  }
  const auto name = assignment.substr(0, separator);
  const auto raw = assignment.substr(separator + 1);
  const std::optional<ConfigParamID> id = config_param_id(name);
  if (!id.has_value()) {
    return std::unexpected(
        std::format("unknown network configuration parameter '{}'", name));
  }
  const std::uint64_t min_value = config_param_min_value(*id);
  const std::uint64_t max_value = config_param_max_value(*id);
  std::uint64_t value = 0;
  const auto [end, error] =
      std::from_chars(raw.data(), raw.data() + raw.size(), value);
  if (error != std::errc{} || end != raw.data() + raw.size() ||
      value < min_value || value > max_value) {
    return std::unexpected(std::format(
        "network parameter '{}' requires a decimal value from {} to {}", name,
        min_value, max_value));
  }
  if (!overrides.emplace(std::string(name), value).second) {
    return std::unexpected(
        std::format("network parameter '{}' specified more than once", name));
  }
  return {};
}

NetworkConfig
local_network_config(LocalNetworkConfigOverrides const &overrides)
{
  auto config = stock_network_config();
  for (auto const &[name, value] : overrides) {
    const std::optional<ConfigParamID> id = config_param_id(name);
    CHECK(id.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
    NetworkConfigParams::set_param(config, *id, value);
  }
  return config;
}

std::pair<Ed25519PublicKey, Ed25519SecretKey>
derive_bootstrap_account_keypair(std::string_view seed, std::uint32_t index)
{
  SHA256Hash secret_seed = derive_account_secret_seed(seed, index);
  return ed25519_keygen_from_seed(std::as_bytes(std::span(secret_seed)));
}

ContractAddress
derive_bootstrap_account_address(Ed25519PublicKey const &public_key)
{
  PublicKey key(CryptographicScheme::Ed25519);
  key.ed25519() = public_key;
  auto address =
      pubkey_auth_address(make_pubkey_account_preimage(key, /*nonce=*/0));
  CHECK(address.has_value());
  return *address; // NOLINT(bugprone-unchecked-optional-access)
}

std::vector<BootstrapAccountMetadata>
append_bootstrap_accounts(GenesisConfigurationBuilder &builder,
                          BootstrapAccountConfig const &config,
                          BootstrapAccountRole role)
{
  CHECK_LE(config.count, kMaxBootstrapAccounts);

  std::vector<BootstrapAccountMetadata> accounts;
  accounts.reserve(config.count);

  for (std::uint32_t i = 0; i < config.count; ++i) {
    accounts.push_back(append_bootstrap_account(builder, config.seed, i,
                                                config.storage_tokens, role));
  }

  return accounts;
}

std::expected<BootstrapAccountArtifact, std::string>
build_local_bootstrap_account_artifact(LocalBootstrapConfig const &config,
                                       NetworkHash const &network_hash,
                                       StorageCostModel const &cost_model)
{
  CHECK_LE(config.accounts.size(), kMaxBootstrapAccounts);
  GenesisConfigurationBuilder builder;
  std::vector<BootstrapAccountMetadata> accounts;
  std::set<Ed25519PublicKey> public_keys;
  auto append = [&](Ed25519PublicKey const &key, std::uint64_t tokens,
                    BootstrapAccountRole role) {
    CHECK_GT(tokens, 0U);
    CHECK_LE(tokens, static_cast<std::uint64_t>(
                         std::numeric_limits<std::int64_t>::max()));
    const bool inserted = public_keys.insert(key).second;
    CHECK(inserted);
    auto address = derive_bootstrap_account_address(key);
    builder.add_account_allocation(address, static_cast<int128_t>(tokens));
    accounts.push_back(BootstrapAccountMetadata{
        .index = static_cast<std::uint32_t>(accounts.size()),
        .role = role,
        .address = address,
        .public_key = key,
        .initial_storage_tokens = tokens,
        .storage_tokens = tokens,
    });
  };
  append(config.faucet_public_key, kLocalFaucetStorageTokens,
         BootstrapAccountRole::kFaucet);
  for (auto const &account : config.accounts) {
    append(account.public_key, account.storage_tokens,
           BootstrapAccountRole::kLocalUser);
  }
  return finish_bootstrap_artifact(builder, std::move(accounts), network_hash,
                                   cost_model,
                                   local_network_config(
                                       config.network_config_overrides));
}

} // namespace hogd
