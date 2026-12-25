#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "genesis.hh"
#include "hogd/base/types.h"
#include "hogd/devnode/bootstrap_accounts.h"
#include "transaction.hh"
#include "types.hh"

namespace hogd {

inline constexpr NetworkHash kDefaultHostedDevnetNetworkHash{};

struct HostedFaucetConfig {
  Ed25519PublicKey public_key;
  std::uint64_t storage_tokens = 0;
};

struct HostedFaucetMetadata {
  ContractAddress wallet_address;
  Ed25519PublicKey public_key;
  std::uint64_t initial_storage_tokens;
};

struct HostedBootstrapGeneratorConfig {
  NetworkHash network_hash = kDefaultHostedDevnetNetworkHash;
  BootstrapAccountConfig bootstrap_config{
      .count = 10,
      .seed = "thruput-dev-accounts",
      .storage_tokens = 1'000'000'000,
  };
  std::optional<HostedFaucetConfig> faucet;

  std::expected<void, std::string>
  write_coordinator_genesis(std::filesystem::path const &path) const;
};

struct HostedBootstrapArtifact {
  GenesisConfiguration genesis_configuration;
  std::vector<SignedTransaction> initialization_txs;
  std::vector<BootstrapAccountMetadata> accounts;
  std::optional<HostedFaucetMetadata> faucet;
  std::string genesis_json;
  std::string metadata_json;
};

std::expected<HostedBootstrapArtifact, std::string>
build_hosted_bootstrap_artifact(HostedBootstrapGeneratorConfig const &config);

std::expected<void, std::string>
write_hosted_bootstrap_artifact(HostedBootstrapGeneratorConfig const &config,
                                std::filesystem::path const &genesis_out,
                                std::filesystem::path const &metadata_out);

} // namespace hogd
