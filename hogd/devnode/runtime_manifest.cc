#include "hogd/devnode/runtime_manifest.h"

#include "hogd/base/base58.h"
#include "hogd/base/network_hash.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "hogd/base/cleanup.h"
#include "hogd/base/io.h"
#include "hogd/base/json.h"
#include "hogd/base/network.h"
#include "hogd/base/status.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/devnode/bootstrap_accounts.h"
#include "hogd/devnode/hog_devnode_node.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "hogd/version.h"
#include "hogd/xdr/protocol_token.h"
#include "types.hh"

namespace hogd {

namespace {

static_assert('A' == 0x41 && '0' == 0x30 && '_' == 0x5F,
              "ordinary literal encoding must be ASCII-compatible");

constexpr std::string_view kManifestFileName = "runtime-manifest.json";
constexpr std::string_view kManifestTmpSuffix = ".tmp";
constexpr std::string_view kStorageCostModelHashTag =
    "groundhog-storage-cost-model-v1";
constexpr int kManifestTempOpenFlags =
    O_WRONLY | O_CREAT | O_TRUNC; // NOLINT(misc-include-cleaner)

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

SHA256Hash
hash_bytes(std::string_view bytes)
{
  SHA256Hasher hasher;
  hasher.update(std::as_bytes(std::span(bytes.data(), bytes.size())));
  return hasher.finalize();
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

std::string
build_runtime_manifest_json(HogDevnodeNode const &node,
                            NetworkHash const &network_hash)
{
  const StorageCostModel storage_cost_model(
      node.genesis_configuration().storage_cost_model);

  std::string buffer;
  json::Writer(buffer).object([&](json::Writer &w) {
    w.field("schemaVersion", std::int64_t{5});
    w.field("kind", "hogd-dev-runtime");
    w.field("chainState",
            node.recovered_existing_chain() ? "recovered" : "fresh");
    w.field("networkHash", format_network_hash(network_hash));
    w.field("protocol", protocol_text(version::kHogdProtocol()));
    w.object_field("producer", [&](json::Writer &w) {
      w.field("binary", "hog-devnode");
      w.field("version", version::kHogdVersion);
      std::string_view commit_hash = version::kHogdGitHash;
      if (!commit_hash.empty() && commit_hash != "unknown") {
        w.field("commitHash", commit_hash);
      }
    });
    w.object_field("endpoints", [&](json::Writer &w) {
      w.field("scheduler", format_advertised_address(node.bind_host(),
                                                     node.scheduler_port()));
      w.field("schedulerGateway",
              format_advertised_address(node.bind_host(),
                                        node.scheduler_gateway_port()));
      w.field("indexer",
              format_advertised_address(node.bind_host(), node.read_port()));
      w.field("dbGateway",
              format_advertised_address(node.bind_host(), node.gateway_port()));
      w.field("viewGateway",
              format_advertised_address(node.bind_host(),
                                        node.view_gateway_port()));
    });
    w.array_field("bootstrapAccounts", [&](json::Writer &w) {
      for (BootstrapAccountMetadata const &account :
           node.bootstrap_accounts()) {
        w.object([&](json::Writer &w) {
          w.field("role", account.role == BootstrapAccountRole::kFaucet
                              ? "faucet"
                              : "local_user");
          w.field("publicKey", encode_base58(account.public_key));
          w.field("walletAddress", encode_base58(account.address));
          w.field("initialStorageTokens",
                  std::to_string(account.initial_storage_tokens));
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

std::unexpected<std::string>
io_error(std::string_view operation, Errno const &error)
{
  return std::unexpected(std::format("{} failed: {}", operation, error));
}

void
ignore_io_error(ErrnoStatus<void> status)
{
  (void)status.has_value();
}

std::expected<void, std::string>
write_manifest_atomically(std::filesystem::path const &path,
                          std::string_view bytes)
{
  ErrnoStatus<Directory> dir =
      Directory::open(path.parent_path().string(), /*create=*/false);
  if (!dir) {
    return io_error("open runtime manifest directory", dir.error());
  }
  const std::string filename = path.filename().string();
  const std::string tmp_filename =
      std::format("{}{}", filename, kManifestTmpSuffix);

  bool renamed = false;
  Defer cleanup_tmp([&] {
    if (!renamed) {
      ignore_io_error(dir->unlink(tmp_filename));
    }
  });

  ErrnoStatus<File> file =
      dir->openat(tmp_filename, kManifestTempOpenFlags, 0600);
  if (!file) {
    return io_error("open runtime manifest temp file", file.error());
  }
  std::span<const std::byte> remaining =
      std::as_bytes(std::span(bytes.data(), bytes.size()));
  while (!remaining.empty()) {
    ErrnoStatus<std::size_t> count = file->write(remaining);
    if (!count) {
      return io_error("write runtime manifest temp file", count.error());
    }
    if (*count == 0) {
      return std::unexpected<std::string>(
          "write runtime manifest temp file wrote 0 bytes");
    }
    remaining = remaining.subspan(*count);
  }
  if (auto synced = file->sync(); !synced) {
    return io_error("fsync runtime manifest temp file", synced.error());
  }
  if (auto closed = file->close(); !closed) {
    return io_error("close runtime manifest temp file", closed.error());
  }
  if (auto moved = dir->rename(tmp_filename, filename); !moved) {
    return io_error("rename runtime manifest", moved.error());
  }
  renamed = true;
  if (auto synced = dir->sync(); !synced) {
    return io_error("fsync runtime manifest directory", synced.error());
  }
  return {};
}

std::string
build_readiness_payload(std::filesystem::path const &manifest_path,
                        SHA256Hash const &manifest_hash)
{
  std::string buffer;
  json::Writer(buffer).object([&](json::Writer &w) {
    w.field("schemaVersion", std::int64_t{4});
    w.field("status", "ready");
    w.field("manifestPath", manifest_path.string());
    w.field("manifestHash", encode_base58(manifest_hash));
  });
  return buffer;
}

} // namespace

std::string
format_manifest_hash(SHA256Hash const &hash)
{
  return encode_base58(hash);
}

std::expected<RuntimeManifestPointer, std::string>
write_hog_devnode_runtime_manifest(HogDevnodeNode const &node,
                                   NetworkHash const &network_hash)
{
  std::filesystem::path manifest_path =
      std::filesystem::path(node.runtime_dir()) / kManifestFileName;
  std::string manifest = build_runtime_manifest_json(node, network_hash);
  if (auto written = write_manifest_atomically(manifest_path, manifest);
      !written) {
    return std::unexpected(std::move(written.error()));
  }

  SHA256Hash manifest_hash = hash_bytes(manifest);
  std::string readiness_payload =
      build_readiness_payload(manifest_path, manifest_hash);
  return RuntimeManifestPointer{
      .manifest_path = std::move(manifest_path),
      .manifest_hash = manifest_hash,
      .readiness_payload = std::move(readiness_payload),
  };
}

} // namespace hogd
