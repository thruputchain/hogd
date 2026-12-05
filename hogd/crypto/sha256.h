// sha256.h - streaming SHA-256 (FIPS 180-4)

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "hogd/rust/crypto/bindings.h"

namespace hogd {

// Streaming SHA-256; compression comes from sha256_compress_blocks (Rust sha2).
// Copyable, so copying forks the hash.
class Sha256 {
public:
  static constexpr size_t kDigestBytes = 32;
  static constexpr size_t kBlockBytes = 64;
  // The message length in bits, at the end of the last block.
  static constexpr size_t kLengthBytes = 8;
  using Digest = std::array<uint8_t, kDigestBytes>;

  void update(std::span<const uint8_t> data)
  {
    // An empty span may carry a null pointer, which memcpy must not see.
    if (data.empty()) {
      return;
    }
    total_bytes_ += data.size();
    if (buffered_ > 0) {
      const size_t take = std::min(kBlockBytes - buffered_, data.size());
      std::memcpy(buffer_.data() + buffered_, data.data(), take);
      buffered_ += take;
      data = data.subspan(take);
      if (buffered_ < kBlockBytes) {
        return;
      }
      sha256_compress_blocks(state_.data(), buffer_.data(), 1);
      buffered_ = 0;
    }
    const size_t whole_blocks = data.size() / kBlockBytes;
    sha256_compress_blocks(state_.data(), data.data(), whole_blocks);
    data = data.subspan(whole_blocks * kBlockBytes);
    if (!data.empty()) {
      std::memcpy(buffer_.data(), data.data(), data.size());
      buffered_ = data.size();
    }
  }

  void update(std::span<const std::byte> data)
  {
    update(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(data.data()),
                                 data.size()));
  }

  // finalize returns the digest of everything passed to update. The Sha256
  // must not be used afterwards.
  Digest finalize()
  {
    const uint64_t bit_length = total_bytes_ * 8;
    buffer_[buffered_++] = 0x80;
    if (buffered_ > kBlockBytes - kLengthBytes) {
      std::fill(buffer_.begin() + buffered_, buffer_.end(), 0);
      sha256_compress_blocks(state_.data(), buffer_.data(), 1);
      buffered_ = 0;
    }
    std::fill(buffer_.begin() + buffered_, buffer_.end() - kLengthBytes, 0);
    for (size_t i = 0; i < kLengthBytes; i++) {
      buffer_[kBlockBytes - 1 - i] =
          static_cast<uint8_t>(bit_length >> (8 * i));
    }
    sha256_compress_blocks(state_.data(), buffer_.data(), 1);

    Digest out;
    for (size_t i = 0; i < state_.size(); i++) {
      out[(4 * i) + 0] = static_cast<uint8_t>(state_[i] >> 24);
      out[(4 * i) + 1] = static_cast<uint8_t>(state_[i] >> 16);
      out[(4 * i) + 2] = static_cast<uint8_t>(state_[i] >> 8);
      out[(4 * i) + 3] = static_cast<uint8_t>(state_[i]);
    }
    return out;
  }

private:
  // FIPS 180-4, 5.3.3.
  std::array<uint32_t, 8> state_ = {0x6a09e667, 0xbb67ae85, 0x3c6ef372,
                                    0xa54ff53a, 0x510e527f, 0x9b05688c,
                                    0x1f83d9ab, 0x5be0cd19};
  std::array<uint8_t, kBlockBytes> buffer_{};
  size_t buffered_ = 0;
  uint64_t total_bytes_ = 0;
};

} // namespace hogd
