#include "hogd/hog_exec/components/contract_trait.h"

#include <bit>
#include <cstring>
#include <string_view>
#include <utility>

#include "contract.hh"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/components/method_id.h"
#include "x23/debug.h"
#include "x23/vec.h"

namespace hogd {

namespace {
// Returns the SDK/spec "major version" fold of a semver string, matching
// sdk_rs contract-util::major_version and built_contracts/generate_header.py:
//
//   MAJOR.MINOR.PATCH[-prerelease][+build]:
//     major > 0                    -> "MAJOR"
//     major == 0, minor > 0        -> "MAJOR.MINOR"
//     major == minor == 0, patch>0 -> "MAJOR.MINOR.PATCH"
//     all three zero               -> the full original string (prerelease and
//                                      build metadata included)
//
// The result is a prefix of the input. char8_t literals keep the fold
// independent of the ordinary execution charset (`-fexec-charset`, #2898).
std::u8string_view
major_version(std::u8string_view version)
{
  auto is_digit = [](char8_t c) { return c >= u8'0' && c <= u8'9'; };

  // Consume a run of digits from `pos`; return {run_is_nonzero, end_pos}.
  auto scan_number = [&](size_t pos) -> std::pair<bool, size_t> {
    size_t start = pos;
    bool nonzero = false;
    while (pos < version.size() && is_digit(version[pos])) {
      if (version[pos] != u8'0') {
        nonzero = true;
      }
      ++pos;
    }
    x23assert(pos > start); // at least one digit
    return {nonzero, pos};
  };

  auto [major_nonzero, after_major] = scan_number(0);
  if (major_nonzero) {
    return version.substr(0, after_major);
  }
  x23assert(after_major < version.size() && version[after_major] == u8'.');

  auto [minor_nonzero, after_minor] = scan_number(after_major + 1);
  if (minor_nonzero) {
    return version.substr(0, after_minor);
  }
  x23assert(after_minor < version.size() && version[after_minor] == u8'.');

  auto [patch_nonzero, after_patch] = scan_number(after_minor + 1);
  if (patch_nonzero) {
    return version.substr(0, after_patch);
  }

  return version;
}

// Separates the components of an id's preimage, so that distinct component
// lists cannot collide on the same preimage (#2573).
constexpr std::u8string_view kSeparator = u8"::";

} // namespace

ContractEntrypointID
sdk_entrypoint_derivation(std::u8string_view identifier_name,
                          std::u8string_view identifier_version,
                          std::u8string_view method_name)
{
  x23::Buf preimage;
  preimage.append_range(identifier_name);
  preimage.append_range(kSeparator);
  preimage.append_range(major_version(identifier_version));
  preimage.append_range(kSeparator);
  preimage.append_range(method_name);

  auto h = sha256(preimage);

  ContractEntrypointID out{};
  auto *out_ptr = reinterpret_cast<uint8_t *>(&out);
  std::memcpy(out_ptr, h.data(), 8);
  static_assert(sizeof(out) == 8);
  return out;
}

InterfaceId
sdk_interface_id_derivation(std::u8string_view identifier_name,
                            std::u8string_view identifier_version)
{
  // The domain tag keeps interface ids apart from entrypoint ids, whose
  // preimage is otherwise the same name::major prefix.
  constexpr std::u8string_view kDomain = u8"thruput-interface";

  x23::Buf preimage;
  preimage.append_range(kDomain);
  preimage.append_range(kSeparator);
  preimage.append_range(identifier_name);
  preimage.append_range(kSeparator);
  preimage.append_range(major_version(identifier_version));

  auto h = sha256(preimage);

  InterfaceId out{};
  static_assert(sizeof(out) <= sizeof(h));
  std::memcpy(out.data(), h.data(), out.size());
  return out;
}

MethodID
sdk_method_id(ContractEntrypointID entry_point_id)
{
  MethodID out{};
  std::memcpy(reinterpret_cast<uint8_t *>(&out), entry_point_id.data(),
              sizeof(entry_point_id));
  static_assert(sizeof(out) == sizeof(entry_point_id));
  return std::byteswap(out);
}

// inverse of sdk_method_id
ContractEntrypointID
entrypoint_from_method_id(MethodID method_id)
{
  ContractEntrypointID out{};
  uint64_t byteswapped = std::byteswap(method_id);
  std::memcpy(reinterpret_cast<uint8_t *>(&out), &byteswapped,
              sizeof(byteswapped));
  static_assert(sizeof(out) == sizeof(method_id));
  return out;
}

} // namespace hogd
