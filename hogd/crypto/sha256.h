// sha256.h - SHA-256 (FIPS 180-4), from the Rust sha2 crate

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "hogd/rust/crypto/bindings.h"

namespace hogd {

// SHA-256. All hashing is sha2's (hogd/rust/crypto/src/sha256.rs). For
// streaming, this class only owns the Rust hasher, held inline. Copyable, so
// copying forks the hash.
class Sha256 {
public:
  static constexpr size_t kDigestBytes = 32;
  using Digest = std::array<uint8_t, kDigestBytes>;

  // digest returns the hash of data. For a message that is all in memory it
  // is one call into Rust, where streaming takes three.
  static Digest digest(std::span<const uint8_t> data)
  {
    Digest out;
    sha256_digest(to_message_span(data),
                  reinterpret_cast<uint8_t (*)[kDigestBytes]>(out.data()));
    return out;
  }

  static Digest digest(std::span<const std::byte> data)
  {
    return digest(as_uint8_span(data));
  }

  Sha256() { sha256_state_init(&state_); }
  Sha256(const Sha256 &other) { sha256_state_clone(&state_, &other.state_); }
  Sha256 &operator=(const Sha256 &other)
  {
    if (this != &other) {
      sha256_state_clone(&state_, &other.state_);
    }
    return *this;
  }

  void update(std::span<const uint8_t> data)
  {
    sha256_state_update(&state_, to_message_span(data));
  }

  void update(std::span<const std::byte> data) { update(as_uint8_span(data)); }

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
  static MessageSpan to_message_span(std::span<const uint8_t> data)
  {
    return MessageSpan{.message_ptr = data.data(), .message_len = data.size()};
  }

  static std::span<const uint8_t> as_uint8_span(std::span<const std::byte> data)
  {
    return {reinterpret_cast<const uint8_t *>(data.data()), data.size()};
  }

  Sha256State state_;
};

} // namespace hogd
