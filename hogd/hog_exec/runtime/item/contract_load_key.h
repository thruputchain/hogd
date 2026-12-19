#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>

#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "types.hh"

namespace hogd {

// A contract a transaction loads from hog_db, as FrameItemKey is a storage
// item: whether it is a deployment or code, then the deployment's address or
// the code's hash, laid out contiguously, plus the SipHash of those bytes,
// computed once when the key is built.
//
// The hash is SipHash24 under the process-wide random key, as FrameItemKey's
// is: a deployer grinds the nonce that picks its address, and a contract's
// code picks its hash, so a set of these has to be keyed. Nothing about the
// bytes' layout is consensus-relevant; it is an in-memory index.
class ContractLoadKey {
public:
  static constexpr size_t kKindBytes = sizeof(uint8_t);
  static constexpr size_t kIdBytes = sizeof(ContractAddress);
  static constexpr size_t kBytes = kKindBytes + kIdBytes;
  static_assert(sizeof(SHA256Hash) == kIdBytes);
  using Bytes = std::array<uint8_t, kBytes>;

  // The deployment at [address]: whether a contract is deployed there, and
  // which.
  static ContractLoadKey deployment(ContractAddress const &address)
  {
    return lay_out(Kind::kDeployment, address);
  }

  // The contract code whose hash is [hash].
  static ContractLoadKey code(SHA256Hash const &hash)
  {
    return lay_out(Kind::kCode, hash);
  }

  size_t hash() const noexcept { return hash_; }
  // The laid-out bytes, for a container that stores keys by their parts
  // (FlatKeySet).
  Bytes const &bytes() const noexcept { return bytes_; }

  bool operator==(ContractLoadKey const &other) const noexcept
  {
    return hash_ == other.hash_ && bytes_ == other.bytes_;
  }

private:
  enum class Kind : uint8_t {
    kDeployment = 0,
    kCode = 1,
  };

  explicit ContractLoadKey(Bytes const &bytes)
    : bytes_(bytes),
      hash_(SipHash24::get_default()(std::as_bytes(std::span(bytes_))))
  {}

  static ContractLoadKey lay_out(Kind kind,
                                 std::array<uint8_t, kIdBytes> const &id)
  {
    Bytes bytes{};
    bytes[0] = std::to_underlying(kind);
    std::memcpy(bytes.data() + kKindBytes, id.data(), kIdBytes);
    return ContractLoadKey(bytes);
  }

  Bytes bytes_;
  size_t hash_;
};

} // namespace hogd
