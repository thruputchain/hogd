#include "hogd/devnode/hosted_bootstrap_generator.h"

#include "hogd/base/network_hash.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

#include "contract.hh"
#include "genesis.hh"
#include "hogd/base/base58.h"
#include "hogd/base/cleanup.h"
#include "hogd/base/io.h"
#include "hogd/base/json.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/status.h"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/devnode/bootstrap_accounts.h"
#include "hogd/genesis/genesis_configuration.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "hogd/version.h"
#include "hogd/xdr/protocol_token.h"
#include "network_config.hh"
#include "storage_cost.hh"
#include "types.hh"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {

namespace {

constexpr std::string_view kStorageCostModelHashTag =
    "groundhog-storage-cost-model-v1";
constexpr int kHostedBootstrapTempOpenFlags =
    O_WRONLY | O_CREAT | O_EXCL; // NOLINT(misc-include-cleaner)

std::string
unique_temp_filename(std::string_view filename)
{
  static std::atomic_uint64_t sequence{0};
  const auto timestamp =
      std::chrono::steady_clock::now().time_since_epoch().count();
  return std::format(".{}.tmp.{}.{}.{}", filename, getpid(), timestamp,
                     sequence.fetch_add(1, std::memory_order_relaxed));
}

std::string
xdr_hex(std::span<const std::byte> bytes)
{
  return encode_hex(bytes);
}

template<std::size_t N>
std::string
xdr_hex(std::array<std::uint8_t, N> const &bytes)
{
  return xdr_hex(std::as_bytes(std::span(bytes)));
}

std::string
uint64_string(std::uint64_t value)
{
  return std::to_string(value);
}

// JSON-XDR carries a uint64 arm as a decimal string, as storage_cost_model
// does, since a JSON number need not hold one exactly.
void
write_config_param_value(json::Writer &w, ConfigParam const &param)
{
  const std::uint64_t value = config_param_value(param);
  if (config_param_max_value(param.param()) >
      std::numeric_limits<std::uint32_t>::max()) {
    w.field(config_param_name(param.param()), uint64_string(value));
  }
  else {
    w.field(config_param_name(param.param()), static_cast<std::int64_t>(value));
  }
}

std::string
int128_to_decimal(int128_t value)
{
  if (value == 0) {
    return "0";
  }

  const bool negative = value < 0;
  uint128_t remaining = negative ? static_cast<uint128_t>(-(value + 1)) + 1
                                 : static_cast<uint128_t>(value);

  std::string out;
  while (remaining != 0) {
    const auto digit = static_cast<unsigned>(remaining % 10);
    out.push_back(static_cast<char>('0' + digit));
    remaining /= 10;
  }
  if (negative) {
    out.push_back('-');
  }
  std::ranges::reverse(out);
  return out;
}

void
hash_field(SHA256Hasher &hasher, std::string_view value)
{
  hasher.update(std::as_bytes(std::span(value.data(), value.size())));
  constexpr char kSeparator = '\0';
  hasher.update(std::as_bytes(std::span(&kSeparator, 1)));
}

SHA256Hash
storage_cost_model_hash(StorageCostModel const &model)
{
  SHA256Hasher hasher;
  hash_field(hasher, kStorageCostModelHashTag);
  hash_field(hasher, int128_to_decimal(model.kBaseItemCost));
  hash_field(hasher, std::to_string(model.kBytestringCostPerByte));
  hash_field(hasher, int128_to_decimal(model.kBaseContractDeploymentCost));
  hash_field(hasher, int128_to_decimal(model.kContractDeploymentCostPerByte));
  hash_field(hasher, int128_to_decimal(model.kAuthPerKeyCost));
  hash_field(hasher, int128_to_decimal(model.kRCQCostPerEntry));
  hash_field(hasher, int128_to_decimal(model.kReplayCacheCostPerEntry));
  hash_field(hasher, int128_to_decimal(model.kBalanceCost));
  return hasher.finalize();
}

void
write_storage_cost_model(json::Writer &w, StorageCostModel const &model)
{
  w.field("hash", encode_base58(storage_cost_model_hash(model)));
  w.field("baseDataItemCost", int128_to_decimal(model.kBaseItemCost));
  w.field("bytestringCostPerByte",
          std::to_string(model.kBytestringCostPerByte));
  w.field("baseContractDeploymentCost",
          int128_to_decimal(model.kBaseContractDeploymentCost));
  w.field("contractDeploymentCostPerByte",
          int128_to_decimal(model.kContractDeploymentCostPerByte));
  w.field("authPerKeyCost", int128_to_decimal(model.kAuthPerKeyCost));
  w.field("rcqCostPerEntry", int128_to_decimal(model.kRCQCostPerEntry));
  w.field("replayCacheCostPerEntry",
          int128_to_decimal(model.kReplayCacheCostPerEntry));
  w.field("balanceCost", int128_to_decimal(model.kBalanceCost));
}

void
write_storage_cost_model_xdr(json::Writer &w, StorageCostModelXdr const &model)
{
  w.field("base_data_item_cost", uint64_string(model.base_data_item_cost));
  w.field("bytestring_cost_per_byte",
          uint64_string(model.bytestring_cost_per_byte));
  w.field("base_contract_deployment_cost",
          uint64_string(model.base_contract_deployment_cost));
  w.field("contract_deployment_cost_per_byte",
          uint64_string(model.contract_deployment_cost_per_byte));
  w.field("auth_per_key_cost", uint64_string(model.auth_per_key_cost));
  w.field("rcq_cost_per_entry", uint64_string(model.rcq_cost_per_entry));
  w.field("replay_cache_cost_per_entry",
          uint64_string(model.replay_cache_cost_per_entry));
  w.field("balance_cost", uint64_string(model.balance_cost));
}

std::string
build_genesis_json(GenesisConfiguration const &genesis)
{
  std::string buffer;
  json::Writer(buffer).object([&](json::Writer &w) {
    w.field("network_hash", xdr_hex(genesis.network_hash));
    w.object_field("storage_cost_model", [&](json::Writer &w) {
      write_storage_cost_model_xdr(w, genesis.storage_cost_model);
    });
    w.object_field("network_config", [&](json::Writer &w) {
      // Genesis needs JSON-XDR unions, not a flat effective-value summary.
      // Preserve the stated parameter list: expanding defaults changes its
      // hash.
      const NetworkConfig &config = genesis.network_config;
      w.object_field(std::format("{}", config.v()), [&](json::Writer &w) {
        w.object_field("v0", [&](json::Writer &w) {
          w.array_field("params", [&](json::Writer &w) {
            for (const ConfigParam &param : config.v0().params) {
              w.object([&](json::Writer &w) {
                w.object_field(std::format("{}", param.param()),
                               [&](json::Writer &w) {
                                 write_config_param_value(w, param);
                               });
              });
            }
          });
        });
      });
    });
    w.object_field("root_contract", [&](json::Writer &w) {
      w.field("contract_type",
              std::format("{}", genesis.root_contract.contract_type()));
      w.object_field("rv32_contract", [&](json::Writer &w) {
        w.field("data", xdr_hex(std::as_bytes(std::span(
                            genesis.root_contract.rv32_contract().data))));
      });
    });
    w.object_field("default_wallet", [&](json::Writer &w) {
      w.field("hash", xdr_hex(genesis.default_wallet.hash));
      w.field("contract_size",
              static_cast<std::int64_t>(genesis.default_wallet.contract_size));
      w.field("contract_type",
              std::format("{}", genesis.default_wallet.contract_type));
    });
  });
  return buffer;
}

enum class HostedFormat { kChuckd, kCoordinator };

std::string
build_metadata_json(HostedBootstrapGeneratorConfig const &config,
                    HostedBootstrapArtifact const &artifact,
                    HostedFormat format)
{
  const StorageCostModel storage_cost_model(
      artifact.genesis_configuration.storage_cost_model);

  std::string buffer;
  json::Writer(buffer).object([&](json::Writer &w) {
    if (format == HostedFormat::kCoordinator) {
      w.field("schemaVersion", std::int64_t{1});
      w.field("kind", "hosted-coordinator-genesis");
      const auto bytes = x23::serialize(artifact.genesis_configuration);
      w.field("genesisConfigXdr",
              xdr_hex(std::as_bytes(std::span(bytes.data(), bytes.size()))));
    }
    else {
      w.field("schemaVersion", std::int64_t{3});
      w.field("kind", "hog-hosted-bootstrap");
    }
    w.field("networkHash", format_network_hash(config.network_hash));
    w.field("protocol", protocol_text(version::kHogdProtocol()));
    w.object_field("bootstrapConfig", [&](json::Writer &w) {
      w.field("devAccounts",
              static_cast<std::int64_t>(config.bootstrap_config.count));
      w.field("devAccountSeed", config.bootstrap_config.seed);
      w.field("devAccountTokens",
              std::to_string(config.bootstrap_config.storage_tokens));
    });
    w.object_field("bootstrapAccountDerivation", [&](json::Writer &w) {
      w.field("scheme", "thruput-bootstrap-account-v1");
      w.field("seed", config.bootstrap_config.seed);
    });
    w.array_field("bootstrapAccounts", [&](json::Writer &w) {
      for (BootstrapAccountMetadata const &account : artifact.accounts) {
        w.object([&](json::Writer &w) {
          w.field("index", static_cast<std::int64_t>(account.index));
          w.field("role", "hosted_dev_account");
          w.field("publicKey", encode_base58(account.public_key));
          w.field("walletAddress", encode_base58(account.address));
          w.field("initialStorageTokens",
                  std::to_string(account.initial_storage_tokens));
        });
      }
    });
    if (artifact.faucet.has_value()) {
      w.object_field("faucet", [&](json::Writer &w) {
        w.field("role", "faucet");
        w.field("publicKey", encode_base58(artifact.faucet->public_key));
        w.field("walletAddress",
                encode_base58(artifact.faucet->wallet_address));
        w.field("initialStorageTokens",
                std::to_string(artifact.faucet->initial_storage_tokens));
      });
    }
    w.array_field("initializationTransactions", [&](json::Writer &w) {
      for (std::size_t i = 0; i < artifact.initialization_txs.size(); ++i) {
        w.object([&](json::Writer &w) {
          x23::Buf tx_xdr = x23::serialize(artifact.initialization_txs[i]);
          w.field("index", static_cast<std::int64_t>(i));
          w.field("hash",
                  encode_base58(sha256(artifact.initialization_txs[i].tx)));
          w.field("xdr", xdr_hex(std::as_bytes(
                             std::span(tx_xdr.data(), tx_xdr.size()))));
        });
      }
    });
    w.object_field("bootstrap", [&](json::Writer &w) {
      w.object_field("storageCostModel", [&](json::Writer &w) {
        write_storage_cost_model(w, storage_cost_model);
      });
    });
  });
  return buffer;
}

std::optional<std::string>
read_file_if_exists(std::filesystem::path const &path)
{
  std::error_code ec;
  const bool exists = std::filesystem::exists(path, ec);
  if (ec) {
    throw std::runtime_error(
        std::format("could not inspect '{}': {}", path.string(), ec.message()));
  }
  if (!exists) {
    return std::nullopt;
  }
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    throw std::runtime_error(std::format("failed to open {}", path.string()));
  }
  return std::string(std::istreambuf_iterator<char>(input),
                     std::istreambuf_iterator<char>());
}

[[noreturn]] void
throw_io_error(std::string_view operation, Errno const &error)
{
  throw std::runtime_error(std::format("{} failed: {}", operation, error));
}

template<typename T>
T
require_io(ErrnoStatus<T> status, std::string_view operation)
{
  if (!status.has_value()) {
    throw_io_error(operation, status.error());
  }
  return std::move(*status);
}

void
require_io(ErrnoStatus<void> status, std::string_view operation)
{
  if (!status.has_value()) {
    throw_io_error(operation, status.error());
  }
}

void
write_file_atomically(std::filesystem::path const &path,
                      std::string_view contents, mode_t mode)
{
  std::filesystem::path parent = path.parent_path();
  if (parent.empty()) {
    parent = ".";
  }

  Directory dir = require_io(Directory::open(parent.string(), /*create=*/false),
                             "open hosted bootstrap output directory");
  const std::string filename = path.filename().string();
  const std::string tmp_filename = unique_temp_filename(filename);
  Defer cleanup_tmp([&] { std::ignore = dir.unlink(tmp_filename); });
  File file =
      require_io(dir.openat(tmp_filename, kHostedBootstrapTempOpenFlags, mode),
                 "open hosted bootstrap temp file");

  std::span<const std::byte> remaining =
      std::as_bytes(std::span(contents.data(), contents.size()));
  while (!remaining.empty()) {
    const std::size_t count =
        require_io(file.write(remaining), "write hosted bootstrap temp file");
    if (count == 0) {
      throw std::runtime_error(
          "write hosted bootstrap temp file wrote 0 bytes");
    }
    remaining = remaining.subspan(count);
  }
  require_io(file.sync(), "fsync hosted bootstrap temp file");
  require_io(file.close(), "close hosted bootstrap temp file");
  require_io(dir.rename(tmp_filename, filename),
             "rename hosted bootstrap file");
  require_io(dir.sync(), "fsync hosted bootstrap output directory");
}

void
write_file_if_absent_or_same(std::filesystem::path const &path,
                             std::string_view contents, mode_t mode)
{
  std::optional<std::string> existing = read_file_if_exists(path);
  if (existing.has_value()) {
    if (*existing != contents) {
      throw std::runtime_error(std::format(
          "refusing to overwrite mismatched hosted bootstrap file: {}",
          path.string()));
    }
    return;
  }

  std::error_code ec;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
      throw std::runtime_error(
          std::format("could not create directory '{}': {}",
                      path.parent_path().string(), ec.message()));
    }
  }

  write_file_atomically(path, contents, mode);
}

HostedBootstrapArtifact
build_ceremony(HostedBootstrapGeneratorConfig const &config)
{
  if (config.bootstrap_config.seed.empty()) {
    throw std::runtime_error(
        "hosted bootstrap dev account seed must not be empty");
  }

  GenesisConfigurationBuilder builder;
  std::vector<BootstrapAccountMetadata> accounts;
  if (config.bootstrap_config.count != 0) {
    accounts = append_bootstrap_accounts(builder, config.bootstrap_config);
  }
  std::optional<HostedFaucetMetadata> faucet;
  if (config.faucet.has_value()) {
    if (config.faucet->storage_tokens == 0) {
      throw std::runtime_error(
          "hosted bootstrap faucet tokens must be greater than zero");
    }
    if (std::ranges::all_of(config.faucet->public_key,
                            [](std::uint8_t byte) { return byte == 0; })) {
      throw std::runtime_error(
          "hosted bootstrap faucet public key must not be all zeroes");
    }
    for (std::uint32_t index = 0; index < kMaxBootstrapAccounts; ++index) {
      if (derive_bootstrap_account_keypair(config.bootstrap_config.seed, index)
              .first == config.faucet->public_key) {
        throw std::runtime_error(
            "hosted bootstrap faucet public key is derived from the published "
            "dev account seed");
      }
    }

    const ContractAddress wallet_address =
        derive_bootstrap_account_address(config.faucet->public_key);

    for (BootstrapAccountMetadata const &account : accounts) {
      if (account.address == wallet_address) {
        throw std::runtime_error(
            "hosted bootstrap faucet wallet collides with a dev account");
      }
    }

    builder.add_account_allocation(wallet_address,
                                   static_cast<int128_t>(
                                       config.faucet->storage_tokens));
    faucet = HostedFaucetMetadata{
        .wallet_address = wallet_address,
        .public_key = config.faucet->public_key,
        .initial_storage_tokens = config.faucet->storage_tokens,
    };
  }

  const StorageCostModel cost_model = StorageCostModel::default_cost_model();
  auto initialization_txs =
      builder.try_make_genesis_ceremony_transactions(cost_model);
  if (!initialization_txs.has_value()) {
    throw std::runtime_error(
        "hosted bootstrap accounts, faucet, and ceremony funding exceed the "
        "native token supply");
  }

  return HostedBootstrapArtifact{
      .genesis_configuration =
          builder.build(config.network_hash, cost_model,
                        *load_stock_genesis_root_contract(),
                        stock_network_config()),
      .initialization_txs = std::move(*initialization_txs),
      .accounts = std::move(accounts),
      .faucet = std::move(faucet),
  };
}

} // namespace

void
HostedBootstrapGeneratorConfig::write_coordinator_genesis(
    std::filesystem::path const &path) const
{
  const auto artifact = build_ceremony(*this);
  write_file_if_absent_or_same(path,
                               build_metadata_json(*this, artifact,
                                                   HostedFormat::kCoordinator),
                               0600);
}

HostedBootstrapArtifact
build_hosted_bootstrap_artifact(HostedBootstrapGeneratorConfig const &config)
{
  auto artifact = build_ceremony(config);
  // Chuckd verifies a single-transaction ceremony commitment.
  if (artifact.initialization_txs.size() != 1) {
    throw std::runtime_error(
        "hosted bootstrap allocations exceed the single-transaction ceremony "
        "limit; reduce the dev account count");
  }
  artifact.genesis_json = build_genesis_json(artifact.genesis_configuration);
  artifact.metadata_json =
      build_metadata_json(config, artifact, HostedFormat::kChuckd);
  return artifact;
}

void
write_hosted_bootstrap_artifact(HostedBootstrapGeneratorConfig const &config,
                                std::filesystem::path const &genesis_out,
                                std::filesystem::path const &metadata_out)
{
  if (genesis_out.empty()) {
    throw std::runtime_error("--genesis-out path must not be empty");
  }
  if (metadata_out.empty()) {
    throw std::runtime_error("--metadata-out path must not be empty");
  }

  HostedBootstrapArtifact artifact = build_hosted_bootstrap_artifact(config);
  write_file_if_absent_or_same(genesis_out, artifact.genesis_json,
                               kDefaultMode);
  // Local Docker runs chuckd with the generator's group but a different uid.
  write_file_if_absent_or_same(metadata_out, artifact.metadata_json, 0640);
}

} // namespace hogd
