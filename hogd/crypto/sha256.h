// sha256.h - SHA-256 (FIPS 180-4), from the Rust sha2 crate

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "hogd/rust/crypto/bindings.h"

namespace hogd {

// Streaming SHA-256. All hashing is sha2's (hogd/rust/crypto/src/sha256.rs);
// this class only owns the Rust hasher, held inline. Copyable, so copying
// forks the hash.
class Sha256 {
public:
  static constexpr size_t kDigestBytes = 32;
  using Digest = std::array<uint8_t, kDigestBytes>;

  Sha256() { sha256_state_init(&state_); }
  Sha256(const Sha256 &other) { sha256_state_clone(&state_, &other.state_); }
  Sha256 &operator=(const Sha256 &other)
  {
    if (this != &other) {
      sha256_state_drop(&state_);
      sha256_state_clone(&state_, &other.state_);
    }
    return *this;
  }
  ~Sha256() { sha256_state_drop(&state_); }

  void update(std::span<const uint8_t> data)
  {
    sha256_state_update(&state_, MessageSpan{.message_ptr = data.data(),
                                             .message_len = data.size()});
  }

  void update(std::span<const std::byte> data)
  {
    update(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(data.data()),
                                 data.size()));
  }

  // finalize returns the digest of everything passed to update, and resets
  // the hasher.
  Digest finalize()
  {
    Digest out;
    sha256_state_finalize(&state_, reinterpret_cast<uint8_t (*)[kDigestBytes]>(
                                       out.data()));
    return out;
  }

private:
  Sha256State state_;
};

} // namespace hogd
