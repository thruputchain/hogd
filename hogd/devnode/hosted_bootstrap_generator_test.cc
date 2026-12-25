#include <sys/stat.h>
#include <sys/wait.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <ios>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <vector>

#include "contract.hh"
#include "hogd/base/base58.h"
#include "hogd/base/cleanup.h"
#include "hogd/base/json.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/network_hash.h"
#include "hogd/base/string.h"
#include "hogd/crypto/crypto.h"
#include "hogd/devnode/bootstrap_accounts.h"
#include "hogd/devnode/hosted_bootstrap_generator.h"
#include "hogd/devnode/manifest_hex.h"
#include "hogd/genesis/genesis_configuration.h"
#include "hogd/init.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "hogd/version.h"
#include "hogd/xdr/protocol_token.h"
#include "network_config.hh"
#include "types.hh"
#include "x23/serialize.h"

#ifndef HOG_HOSTED_BOOTSTRAP_BINARY
#error "HOG_HOSTED_BOOTSTRAP_BINARY must be defined by CMake"
#endif

namespace hogd {
namespace {

const json::Value &
require_field(json::Value const &parent, std::string_view key)
{
  const json::Value *field = parent.find(key);
  if (field == nullptr) {
    throw std::runtime_error(std::format("missing field {}", key));
  }
  return *field;
}

std::string_view
require_string(json::Value const &value)
{
  std::optional<std::string_view> string = value.as_string();
  if (!string.has_value()) {
    throw std::runtime_error("expected JSON string");
  }
  return *string;
}

std::filesystem::path
unique_test_dir(std::string_view name)
{
  return std::filesystem::temp_directory_path() /
         std::format(
             "hog-hosted-bootstrap-{}-{}-{}", name, getpid(),
             std::chrono::steady_clock::now().time_since_epoch().count());
}

std::string
read_text_file(std::filesystem::path const &path)
{
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    throw std::runtime_error(std::format("failed to read {}", path.string()));
  }
  return std::string(std::istreambuf_iterator<char>(input),
                     std::istreambuf_iterator<char>());
}

int
run_hosted_bootstrap(std::vector<std::string> args)
{
  args.insert(args.begin(), HOG_HOSTED_BOOTSTRAP_BINARY);
  std::vector<char *> argv;
  argv.reserve(args.size() + 1);
  for (std::string &arg : args) {
    argv.push_back(arg.data());
  }
  argv.push_back(nullptr);

  const auto pid = fork();
  if (pid < 0) {
    throw std::runtime_error("fork failed");
  }
  if (pid == 0) {
    umask(0);
    execv(HOG_HOSTED_BOOTSTRAP_BINARY, argv.data());
    _exit(127);
  }

  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) {
      throw std::runtime_error("waitpid failed");
    }
  }
  return status;
}

TEST(HostedBootstrapGenerator, GeneratesGenesisAndMetadata)
{
  HostedBootstrapGeneratorConfig config{
      .network_hash =
          [] {
            NetworkHash hash{};
            hash.back() = 1;
            return hash;
          }(),
      .bootstrap_config =
          BootstrapAccountConfig{
              .count = 2,
              .seed = "hosted-test-seed",
              .storage_tokens = 12345,
          },
  };

  auto built = build_hosted_bootstrap_artifact(config);
  ASSERT_TRUE(built.has_value()) << built.error();
  HostedBootstrapArtifact const &artifact = *built;

  EXPECT_EQ(artifact.accounts.size(), 2UL);
  EXPECT_EQ(artifact.initialization_txs.size(), 1UL);

  std::expected<json::Value, json::ParseError> genesis =
      json::parse(artifact.genesis_json);
  ASSERT_TRUE(genesis.has_value()) << genesis.error().message;
  EXPECT_EQ(require_string(require_field(*genesis, "network_hash")),
            "0000000000000000000000000000000000000000000000000000000000000001");
  EXPECT_EQ(require_string(
                require_field(require_field(*genesis, "storage_cost_model"),
                              "bytestring_cost_per_byte")),
            "10");
  // The genesis artifact has to carry the execution parameters too: a
  // consumer that rebuilds the configuration without them would compute a
  // different config hash and fail genesis load.
  const json::Value &network_config = require_field(*genesis, "network_config");
  const auto &params =
      require_field(require_field(require_field(network_config, "0"), "v0"),
                    "params");
  ASSERT_EQ(params.type(), json::Value::Type::kArray);
  const auto encoded_params = params.as_array();
  // Hosted genesis states the same config as local devnode chains.
  EXPECT_EQ(artifact.genesis_configuration.network_config,
            stock_network_config());
  const auto &stated_params =
      artifact.genesis_configuration.network_config.v0().params;
  ASSERT_EQ(encoded_params.size(), stated_params.size());
  // Names are pinned in network_config_params_test; check that each stated
  // parameter reaches the artifact under its name.
  for (std::size_t i = 0; i < stated_params.size(); ++i) {
    const ConfigParam &param = stated_params[i];
    const auto &body =
        require_field(encoded_params[i], std::format("{}", param.param()));
    const json::Value &value =
        require_field(body, config_param_name(param.param()));
    // JSON-XDR spells a uint64 arm as a decimal string.
    if (param.param() == ConfigParamID::kConfigParamMaxTxGas) {
      EXPECT_EQ(require_string(value),
                std::to_string(config_param_value(param)));
    }
    else {
      EXPECT_EQ(value.as_integer(),
                static_cast<std::int64_t>(config_param_value(param)));
    }
  }
  EXPECT_EQ(network_config.find("max_sha256_buffers"), nullptr);

  const json::Value &default_wallet = require_field(*genesis, "default_wallet");
  // Genesis-JSON hashes are unprefixed hex (see contract_hash above);
  // hex_string prepends 0x.
  EXPECT_EQ(std::format("0x{}",
                        require_string(require_field(default_wallet, "hash"))),
            hex_string(native_default_wallet_hash().hash));
  EXPECT_EQ(require_field(default_wallet, "contract_size").as_integer(),
            std::optional<std::int64_t>{0});
  EXPECT_EQ(require_string(require_field(default_wallet, "contract_type")),
            "kNative");
  const json::Value &root_contract = require_field(*genesis, "root_contract");
  EXPECT_EQ(require_string(require_field(root_contract, "contract_type")),
            "kRv32");
  EXPECT_FALSE(
      require_string(
          require_field(require_field(root_contract, "rv32_contract"), "data"))
          .empty());

  std::expected<json::Value, json::ParseError> metadata =
      json::parse(artifact.metadata_json);
  ASSERT_TRUE(metadata.has_value()) << metadata.error().message;
  std::optional<std::int64_t> schema_version =
      require_field(*metadata, "schemaVersion").as_integer();
  EXPECT_EQ(schema_version, std::optional<std::int64_t>{3});
  EXPECT_EQ(require_string(require_field(*metadata, "kind")),
            "hog-hosted-bootstrap");
  EXPECT_EQ(require_string(require_field(*metadata, "networkHash")),
            "11111111111111111111111111111112");
  EXPECT_EQ(require_field(*metadata, "bootstrapAccounts").as_array().size(),
            2UL);
  for (const json::Value &account :
       require_field(*metadata, "bootstrapAccounts").as_array()) {
    EXPECT_EQ(require_string(require_field(account, "role")),
              "hosted_dev_account");
  }
  EXPECT_EQ(metadata->find("faucet"), nullptr);
  EXPECT_EQ(require_field(*metadata, "bootstrap").find("devWallet"), nullptr);
  std::span<const json::Value> initialization_txs =
      require_field(*metadata, "initializationTransactions").as_array();
  ASSERT_EQ(initialization_txs.size(), 1UL);
  EXPECT_TRUE(decode_base58_fixed<32>(
                  require_string(require_field(initialization_txs[0], "hash")))
                  .has_value());
  EXPECT_FALSE(require_string(require_field(initialization_txs[0], "xdr"))
                   .starts_with("0x"));
}

TEST(HostedBootstrapGenerator, DefaultRemainsHomogeneousWithoutFaucet)
{
  HostedBootstrapGeneratorConfig config;
  auto built = build_hosted_bootstrap_artifact(config);
  ASSERT_TRUE(built.has_value()) << built.error();
  HostedBootstrapArtifact const &artifact = *built;

  ASSERT_EQ(artifact.accounts.size(), 10UL);
  for (std::uint32_t index = 0; index < artifact.accounts.size(); ++index) {
    EXPECT_EQ(artifact.accounts[index].index, index);
    EXPECT_EQ(artifact.accounts[index].address,
              derive_bootstrap_account_address(
                  artifact.accounts[index].public_key));
    EXPECT_EQ(artifact.accounts[index].role,
              BootstrapAccountRole::kHostedDevAccount);
    EXPECT_EQ(artifact.accounts[index].initial_storage_tokens,
              1'000'000'000ULL);
  }
  EXPECT_FALSE(artifact.faucet.has_value());

  std::expected<json::Value, json::ParseError> metadata =
      json::parse(artifact.metadata_json);
  ASSERT_TRUE(metadata.has_value()) << metadata.error().message;
  EXPECT_EQ(metadata->find("faucet"), nullptr);
  EXPECT_EQ(require_field(*metadata, "bootstrap").find("devWallet"), nullptr);
}

TEST(HostedBootstrapGenerator, GeneratesExplicitFaucetWallet)
{
  const Ed25519PublicKey faucet_public_key =
      derive_bootstrap_account_keypair("faucet-test-seed", 0).first;
  HostedBootstrapGeneratorConfig config;
  config.bootstrap_config.count = 2;
  config.faucet = HostedFaucetConfig{
      .public_key = faucet_public_key,
      .storage_tokens = 987654321,
  };

  auto built_first = build_hosted_bootstrap_artifact(config);
  auto built_second = build_hosted_bootstrap_artifact(config);
  ASSERT_TRUE(built_first.has_value()) << built_first.error();
  ASSERT_TRUE(built_second.has_value()) << built_second.error();
  HostedBootstrapArtifact const &first = *built_first;
  HostedBootstrapArtifact const &second = *built_second;

  if (!first.faucet.has_value() || !second.faucet.has_value()) {
    ADD_FAILURE() << "expected faucet metadata";
    return;
  }
  HostedFaucetMetadata const &first_faucet = first.faucet.value();
  HostedFaucetMetadata const &second_faucet = second.faucet.value();
  EXPECT_EQ(first.accounts.size(), 2UL);
  EXPECT_EQ(first.initialization_txs.size(), 1UL);
  EXPECT_EQ(first_faucet.public_key, faucet_public_key);
  EXPECT_EQ(first_faucet.wallet_address,
            derive_bootstrap_account_address(faucet_public_key));
  EXPECT_TRUE(first.initialization_txs.front().tx.contracts_to_deploy.empty());
  EXPECT_EQ(first_faucet.initial_storage_tokens, 987654321UL);
  EXPECT_EQ(second_faucet.wallet_address, first_faucet.wallet_address);
  EXPECT_EQ(second.genesis_json, first.genesis_json);
  EXPECT_EQ(second.metadata_json, first.metadata_json);

  std::expected<json::Value, json::ParseError> metadata =
      json::parse(first.metadata_json);
  ASSERT_TRUE(metadata.has_value()) << metadata.error().message;
  const json::Value &faucet = require_field(*metadata, "faucet");
  EXPECT_EQ(require_string(require_field(faucet, "role")), "faucet");
  EXPECT_EQ(require_string(require_field(faucet, "publicKey")),
            encode_base58(faucet_public_key));
  EXPECT_EQ(require_string(require_field(faucet, "walletAddress")),
            encode_base58(first_faucet.wallet_address));
  EXPECT_EQ(require_string(require_field(faucet, "initialStorageTokens")),
            "987654321");
  EXPECT_EQ(require_field(*metadata, "bootstrapAccounts").as_array().size(),
            2UL);
}

TEST(HostedBootstrapGenerator, RejectsInvalidFaucetAllocation)
{
  HostedBootstrapGeneratorConfig config;
  config.faucet = HostedFaucetConfig{
      .public_key =
          derive_bootstrap_account_keypair("faucet-test-seed", 0).first,
      .storage_tokens = 0,
  };
  EXPECT_FALSE(build_hosted_bootstrap_artifact(config).has_value());

  config.faucet->storage_tokens = 1;
  config.faucet->public_key = {};
  EXPECT_FALSE(build_hosted_bootstrap_artifact(config).has_value());

  config.faucet->public_key =
      derive_bootstrap_account_keypair(config.bootstrap_config.seed, 0).first;
  EXPECT_FALSE(build_hosted_bootstrap_artifact(config).has_value());
}

TEST(HostedBootstrapGenerator, RejectsMoreThanOneHostedCeremonyTransaction)
{
  HostedBootstrapGeneratorConfig config;
  config.bootstrap_config.count = 16;
  auto built = build_hosted_bootstrap_artifact(config);
  EXPECT_TRUE(built.has_value()) << built.error();
  config.faucet = HostedFaucetConfig{
      .public_key =
          derive_bootstrap_account_keypair("independent-faucet", 0).first,
      .storage_tokens = 1'000'000'000,
  };
  built = build_hosted_bootstrap_artifact(config);
  ASSERT_FALSE(built.has_value())
      << "expected the extra faucet allocation to exceed the ceremony limit";
  EXPECT_NE(built.error().find("single-transaction ceremony"),
            std::string::npos);
}

TEST(HostedBootstrapGenerator,
     RejectsSeedDerivedFaucetKeyOutsideAllocatedAccounts)
{
  HostedBootstrapGeneratorConfig config;
  config.bootstrap_config.count = 1;
  config.faucet = HostedFaucetConfig{
      .public_key =
          derive_bootstrap_account_keypair(config.bootstrap_config.seed, 1)
              .first,
      .storage_tokens = 1,
  };
  EXPECT_FALSE(build_hosted_bootstrap_artifact(config).has_value());

  config.bootstrap_config.count = 0;
  config.faucet->public_key =
      derive_bootstrap_account_keypair(config.bootstrap_config.seed,
                                       kMaxBootstrapAccounts - 1)
          .first;
  EXPECT_FALSE(build_hosted_bootstrap_artifact(config).has_value());
}

TEST(HostedBootstrapGenerator, CliRequiresCompleteFaucetConfiguration)
{
  std::filesystem::path dir = unique_test_dir("cli-partial");
  Defer cleanup([&] {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  });
  const Ed25519PublicKey faucet_public_key =
      derive_bootstrap_account_keypair("faucet-cli-test-seed", 0).first;
  const int status = run_hosted_bootstrap({
      "generate",
      "--faucet-public-key",
      encode_base58(faucet_public_key),
      "--genesis-out",
      (dir / "genesis.json").string(),
      "--metadata-out",
      (dir / "metadata.json").string(),
  });

  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_NE(WEXITSTATUS(status), EXIT_SUCCESS);
  EXPECT_FALSE(std::filesystem::exists(dir / "genesis.json"));
  EXPECT_FALSE(std::filesystem::exists(dir / "metadata.json"));
}

TEST(HostedBootstrapGenerator, CliRejectsMalformedFaucetPublicKey)
{
  std::filesystem::path dir = unique_test_dir("cli-invalid-key");
  Defer cleanup([&] {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  });
  const int status = run_hosted_bootstrap({
      "generate",
      "--faucet-public-key",
      std::string(64, 'g'),
      "--faucet-tokens",
      "456789",
      "--genesis-out",
      (dir / "genesis.json").string(),
      "--metadata-out",
      (dir / "metadata.json").string(),
  });

  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_NE(WEXITSTATUS(status), EXIT_SUCCESS);
  EXPECT_FALSE(std::filesystem::exists(dir / "genesis.json"));
  EXPECT_FALSE(std::filesystem::exists(dir / "metadata.json"));
}

TEST(HostedBootstrapGenerator, CliGeneratesExplicitFaucetWallet)
{
  std::filesystem::path dir = unique_test_dir("cli-faucet");
  Defer cleanup([&] {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  });
  const Ed25519PublicKey faucet_public_key =
      derive_bootstrap_account_keypair("faucet-cli-test-seed", 0).first;
  const std::vector<std::string> args{
      "generate",
      "--dev-accounts",
      "1",
      "--faucet-public-key",
      encode_base58(faucet_public_key),
      "--faucet-tokens",
      "456789",
      "--genesis-out",
      (dir / "genesis.json").string(),
      "--metadata-out",
      (dir / "metadata.json").string(),
  };
  const int status = run_hosted_bootstrap(args);

  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), EXIT_SUCCESS);
  using std::filesystem::perms;
  EXPECT_EQ(std::filesystem::status(dir / "metadata.json").permissions(),
            perms::owner_read | perms::owner_write | perms::group_read);
  const std::string first_genesis = read_text_file(dir / "genesis.json");
  const std::string first_metadata = read_text_file(dir / "metadata.json");

  const int rerun_status = run_hosted_bootstrap(args);
  ASSERT_TRUE(WIFEXITED(rerun_status));
  ASSERT_EQ(WEXITSTATUS(rerun_status), EXIT_SUCCESS);
  EXPECT_EQ(read_text_file(dir / "genesis.json"), first_genesis);
  EXPECT_EQ(read_text_file(dir / "metadata.json"), first_metadata);

  std::expected<json::Value, json::ParseError> metadata =
      json::parse(first_metadata);
  ASSERT_TRUE(metadata.has_value()) << metadata.error().message;
  EXPECT_EQ(require_string(
                require_field(require_field(*metadata, "faucet"), "publicKey")),
            encode_base58(faucet_public_key));
}

TEST(HostedBootstrapGenerator, CoordinatorIncludesEveryCeremonyTransaction)
{
  const auto dir = unique_test_dir("coordinator");
  Defer cleanup([&] {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  });
  const auto path = dir / "input.json";
  NetworkHash network{};
  network.back() = 1;
  const BootstrapAccountConfig accounts{.count = 16, .seed = "hosted-test"};
  const auto faucet =
      derive_bootstrap_account_keypair("independent-faucet", 0).first;
  constexpr std::uint64_t kFaucetTokens = 456789;
  std::vector<std::string> args{
      "generate",
      "--coordinator-out",
      path.string(),
      "--network-hash",
      format_network_hash(network),
      "--faucet-public-key",
      encode_base58(faucet),
      "--faucet-tokens",
      std::to_string(kFaucetTokens),
      "--dev-accounts",
      std::to_string(accounts.count),
      "--dev-account-seed",
      accounts.seed,
  };
  const int status = run_hosted_bootstrap(args);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), EXIT_SUCCESS);
  using std::filesystem::perms;
  EXPECT_EQ(std::filesystem::status(path).permissions(),
            perms::owner_read | perms::owner_write);
  const auto contents = read_text_file(path);
  const auto input = json::parse(contents);
  ASSERT_TRUE(input.has_value()) << input.error().message;
  EXPECT_EQ(require_string(require_field(*input, "kind")),
            "hosted-coordinator-genesis");
  EXPECT_EQ(require_field(*input, "schemaVersion").as_integer(), 1);
  EXPECT_EQ(require_string(require_field(*input, "networkHash")),
            format_network_hash(network));
  EXPECT_EQ(require_string(require_field(*input, "protocol")),
            protocol_text(version::kHogdProtocol()));
  EXPECT_EQ(require_field(*input, "bootstrapAccounts").as_array().size(),
            accounts.count);
  EXPECT_EQ(require_string(
                require_field(require_field(*input, "faucet"), "publicKey")),
            encode_base58(faucet));

  GenesisConfigurationBuilder builder;
  append_bootstrap_accounts(builder, accounts);
  builder.add_account_allocation(derive_bootstrap_account_address(faucet),
                                 kFaucetTokens);
  const auto model = StorageCostModel::default_cost_model();
  const auto genesis =
      builder.build(network, model, *load_stock_genesis_root_contract(),
                    stock_network_config());
  const auto ceremony = builder.make_genesis_ceremony_transactions(model);
  const auto as_hex = [](const auto &value) {
    const auto bytes = x23::serialize(value);
    return encode_hex(std::as_bytes(std::span(bytes.data(), bytes.size())));
  };
  EXPECT_EQ(require_string(require_field(*input, "genesisConfigXdr")),
            as_hex(genesis));
  const auto txs =
      require_field(*input, "initializationTransactions").as_array();
  ASSERT_GT(txs.size(), 1U);
  ASSERT_EQ(txs.size(), ceremony.size());
  for (std::size_t i = 0; i < txs.size(); ++i) {
    const auto &tx = ceremony[i];
    EXPECT_EQ(require_field(txs[i], "index").as_integer(),
              static_cast<std::int64_t>(i));
    EXPECT_EQ(require_string(require_field(txs[i], "xdr")), as_hex(tx));
    EXPECT_EQ(require_string(require_field(txs[i], "hash")),
              encode_base58(sha256(tx.tx)));
  }

  const int rerun = run_hosted_bootstrap(args);
  ASSERT_TRUE(WIFEXITED(rerun));
  ASSERT_EQ(WEXITSTATUS(rerun), EXIT_SUCCESS);
  args.insert(args.end(), {"--dev-account-tokens", "12345"});
  const int changed = run_hosted_bootstrap(args);
  ASSERT_TRUE(WIFEXITED(changed));
  EXPECT_NE(WEXITSTATUS(changed), EXIT_SUCCESS);
  EXPECT_EQ(read_text_file(path), contents);
}

TEST(HostedBootstrapGenerator, RejectsIncompleteOrMixedOutputsBeforeWriting)
{
  const auto dir = unique_test_dir("mixed-outputs");
  Defer cleanup([&] {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  });
  const auto reject = [&](const std::vector<std::string> &args) {
    const int status = run_hosted_bootstrap(args);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), EXIT_FAILURE);
    EXPECT_FALSE(std::filesystem::exists(dir));
  };
  const auto input = (dir / "input.json").string();
  const auto genesis = (dir / "genesis.json").string();
  const auto metadata = (dir / "metadata.json").string();
  reject({"generate"});
  reject({"generate", "--genesis-out", genesis});
  reject({"generate", "--metadata-out", metadata});
  reject({"generate", "--coordinator-out", input, "--genesis-out", genesis});
  reject({"generate", "--coordinator-out", input, "--metadata-out", metadata});
  reject({
      "generate",
      "--genesis-out",
      genesis,
      "--metadata-out",
      metadata,
      "--coordinator-out",
      input,
  });
}

TEST(HostedBootstrapGenerator, AllowsZeroBootstrapAccounts)
{
  HostedBootstrapGeneratorConfig config;
  config.bootstrap_config.count = 0;

  auto built = build_hosted_bootstrap_artifact(config);
  ASSERT_TRUE(built.has_value()) << built.error();
  HostedBootstrapArtifact const &artifact = *built;

  EXPECT_TRUE(artifact.accounts.empty());
  EXPECT_EQ(artifact.initialization_txs.size(), 1UL);

  std::expected<json::Value, json::ParseError> metadata =
      json::parse(artifact.metadata_json);
  ASSERT_TRUE(metadata.has_value()) << metadata.error().message;
  EXPECT_EQ(require_field(*metadata, "bootstrapAccounts").as_array().size(),
            0UL);
}

TEST(HostedBootstrapGenerator, WriteArtifactAllowsIdenticalRerun)
{
  std::filesystem::path dir = unique_test_dir("same");
  Defer cleanup([&] {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  });
  std::filesystem::path genesis = dir / "nested" / "genesis.json";
  std::filesystem::path metadata = dir / "nested" / "metadata.json";

  HostedBootstrapGeneratorConfig config;
  config.bootstrap_config.count = 1;

  auto written = write_hosted_bootstrap_artifact(config, genesis, metadata);
  ASSERT_TRUE(written.has_value()) << written.error();
  std::string first_genesis = read_text_file(genesis);
  std::string first_metadata = read_text_file(metadata);
  auto rewritten = write_hosted_bootstrap_artifact(config, genesis, metadata);
  ASSERT_TRUE(rewritten.has_value()) << rewritten.error();

  EXPECT_EQ(read_text_file(genesis), first_genesis);
  EXPECT_EQ(read_text_file(metadata), first_metadata);
}

TEST(HostedBootstrapGenerator, WriteArtifactRejectsExistingEmptyFile)
{
  std::filesystem::path dir = unique_test_dir("empty");
  Defer cleanup([&] {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  });
  std::filesystem::create_directories(dir);
  std::filesystem::path genesis = dir / "genesis.json";
  std::filesystem::path metadata = dir / "metadata.json";
  {
    std::ofstream output(genesis, std::ios::binary);
    ASSERT_TRUE(output.good());
  }

  HostedBootstrapGeneratorConfig config;
  config.bootstrap_config.count = 1;

  EXPECT_FALSE(
      write_hosted_bootstrap_artifact(config, genesis, metadata).has_value());
}

// A directory opens but fails to read; libstdc++'s ifstream threw there.
TEST(HostedBootstrapGenerator, WriteArtifactRejectsDirectoryOutputPath)
{
  std::filesystem::path dir = unique_test_dir("directory");
  Defer cleanup([&] {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  });
  std::filesystem::path genesis = dir / "genesis.json";
  std::filesystem::create_directories(genesis);

  HostedBootstrapGeneratorConfig config;
  config.bootstrap_config.count = 1;

  auto written =
      write_hosted_bootstrap_artifact(config, genesis, dir / "metadata.json");
  ASSERT_FALSE(written.has_value());
  EXPECT_NE(written.error().find(genesis.string()), std::string::npos)
      << written.error();
}

TEST(HostedBootstrapGenerator, WriteArtifactDoesNotClobberTmpLikeOutputPath)
{
  std::filesystem::path dir = unique_test_dir("tmp-collision");
  Defer cleanup([&] {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  });
  std::filesystem::path genesis = dir / "metadata.json.tmp";
  std::filesystem::path metadata = dir / "metadata.json";

  HostedBootstrapGeneratorConfig config;
  config.bootstrap_config.count = 1;

  auto written = write_hosted_bootstrap_artifact(config, genesis, metadata);
  ASSERT_TRUE(written.has_value()) << written.error();

  EXPECT_TRUE(std::filesystem::exists(genesis));
  EXPECT_TRUE(std::filesystem::exists(metadata));
  EXPECT_NE(read_text_file(genesis), read_text_file(metadata));
}

} // namespace
} // namespace hogd

int
main(int argc, char **argv)
{
  int ret = hogd::hogd_init(argc, argv);
  if (ret) {
    return ret;
  }
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
