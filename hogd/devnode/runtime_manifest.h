#pragma once

#include "types.hh"
#include <expected>
#include <filesystem>
#include <string>

namespace hogd {

class HogDevnodeNode;

struct RuntimeManifestPointer {
  std::filesystem::path manifest_path;
  SHA256Hash manifest_hash;
  std::string readiness_payload;
};

std::string format_manifest_hash(SHA256Hash const &hash);

std::expected<RuntimeManifestPointer, std::string>
write_hog_devnode_runtime_manifest(HogDevnodeNode const &node,
                                   NetworkHash const &network_hash);

} // namespace hogd
