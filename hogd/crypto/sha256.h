// sha256.h - SHA-256 (FIPS 180-4); compression is the Rust sha2 crate's

#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "hogd/rust/crypto/bindings.h"

namespace hogd {

// SHA-256. sha2 compresses the blocks (hogd/rust/crypto/src/sha256.rs).
// Buffering and padding are done here, inline, so a message shorter than a
// block costs one call into Rust and no calls into libc. Copyable, so copying
// forks the hash.
class Sha256 {
public:
  static constexpr size_t kDigestBytes = 32;
  static constexpr size_t kBlockBytes = 64;
  using Digest = std::array<uint8_t, kDigestBytes>;

  // digest returns the hash of data.
  static Digest digest(std::span<const uint8_t> data)
  {
    uint32_t state[8];
    std::memcpy(state, kInitialState, sizeof(state));
    const size_t tail_len = data.size() % kBlockBytes;
    const size_t blocks = data.size() / kBlockBytes;
    if (blocks != 0) {
      sha256_compress(&state, data.data(), blocks);
    }
    uint8_t last[kBlockBytes] = {};
    if (tail_len != 0) {
      copy_short(last, data.data() + (data.size() - tail_len), tail_len);
    }
    return finish(state, last, tail_len, data.size());
  }

  static Digest digest(std::span<const std::byte> data)
  {
    return digest(as_uint8_span(data));
  }

  Sha256() { std::memcpy(state_, kInitialState, sizeof(state_)); }

  void update(std::span<const uint8_t> data)
  {
    const uint8_t *src = data.data();
    size_t len = data.size();
    if (len == 0) {
      return;
    }
    const size_t buffered = length_ % kBlockBytes;
    length_ += len;
    if (buffered != 0) {
      const size_t room = kBlockBytes - buffered;
      if (len < room) {
        copy_short(buffer_ + buffered, src, len);
        return;
      }
      std::memcpy(buffer_ + buffered, src, room);
      sha256_compress(&state_, buffer_, 1);
      std::memset(buffer_, 0, kBlockBytes);
      src += room;
      len -= room;
    }
    const size_t blocks = len / kBlockBytes;
    if (blocks != 0) {
      sha256_compress(&state_, src, blocks);
      src += blocks * kBlockBytes;
      len -= blocks * kBlockBytes;
    }
    if (len != 0) {
      copy_short(buffer_, src, len);
    }
  }

  void update(std::span<const std::byte> data) { update(as_uint8_span(data)); }

  // finalize returns the digest of everything passed to update, and resets
  // the hasher.
  Digest finalize()
  {
    const Digest out = finish(state_, buffer_, length_ % kBlockBytes, length_);
    *this = Sha256();
    return out;
  }

private:
  static constexpr uint32_t kInitialState[8] = {
      0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
      0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
  };

  // copy_short copies len bytes, 0 < len < kBlockBytes, as two fixed-size
  // moves that may overlap. Unlike memcpy with a run-time length, it compiles
  // to a few inline loads and stores.
  static void copy_short(uint8_t *dst, const uint8_t *src, size_t len)
  {
    const auto two = [&](size_t width) __attribute__((always_inline)) {
      uint8_t head[32];
      uint8_t tail[32];
      std::memcpy(head, src, width);
      std::memcpy(tail, src + len - width, width);
      std::memcpy(dst, head, width);
      std::memcpy(dst + len - width, tail, width);
    };
    if (len >= 32) {
      two(32);
    }
    else if (len >= 16) {
      two(16);
    }
    else if (len >= 8) {
      two(8);
    }
    else if (len >= 4) {
      two(4);
    }
    else {
      dst[0] = src[0];
      dst[len / 2] = src[len / 2];
      dst[len - 1] = src[len - 1];
    }
  }

  // finish pads and compresses the end of a message of total_len bytes. Its
  // last tail_len < kBlockBytes bytes are at the start of last, and the rest
  // of last is zero.
  static Digest finish(uint32_t (&state)[8], uint8_t (&last)[kBlockBytes],
                       size_t tail_len, uint64_t total_len)
  {
    static_assert(std::endian::native == std::endian::little);
    const uint64_t bits = std::byteswap(total_len << 3);
    constexpr size_t kLengthOffset = kBlockBytes - sizeof(bits);
    last[tail_len] = 0x80;
    if (tail_len < kLengthOffset) {
      std::memcpy(last + kLengthOffset, &bits, sizeof(bits));
      sha256_compress(&state, last, 1);
    }
    else {
      // No room for the length after the 0x80: it goes in a block of its own.
      sha256_compress(&state, last, 1);
      uint8_t extra[kBlockBytes] = {};
      std::memcpy(extra + kLengthOffset, &bits, sizeof(bits));
      sha256_compress(&state, extra, 1);
    }
    Digest out;
    for (size_t i = 0; i < 8; ++i) {
      const uint32_t word = std::byteswap(state[i]);
      std::memcpy(out.data() + 4 * i, &word, sizeof(word));
    }
    return out;
  }

  static std::span<const uint8_t> as_uint8_span(std::span<const std::byte> data)
  {
    return {reinterpret_cast<const uint8_t *>(data.data()), data.size()};
  }

  uint32_t state_[8];
  // Bytes hashed so far. length_ % kBlockBytes of them are in buffer_.
  uint64_t length_ = 0;
  // Bytes past the buffered ones are always zero, so finalize has nothing to
  // clear. Aligned so that none of the compression function's 16-byte loads
  // straddles a cache line.
  alignas(16) uint8_t buffer_[kBlockBytes] = {};
};

} // namespace hogd
