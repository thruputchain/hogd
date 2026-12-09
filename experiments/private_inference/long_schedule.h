// Authenticated random access to the public 100-token circuit. The resident
// manifest is pinned by the devnet ID. Verify each chunk in a private buffer
// before interpreting any instructions, including after a file replacement.
#pragma once
#include "experiments/private_inference/native_network.h"
#include "hogd/crypto/crypto.h"
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <vector>

namespace hogd::private_inference {
class LongSchedule {
  static constexpr size_t kChunkBytes = 10 * 65536;
  std::ifstream file_;
  std::mutex mutex_;
  std::vector<uint8_t> manifest_;

public:
  LongSchedule()
  {
    const char *path = std::getenv("HOGD_INFERENCE_SCHEDULE");
    if (!path)
      throw std::runtime_error("missing inference schedule");
    file_.open(path, std::ios::binary | std::ios::ate);
    if (!file_ || file_.tellg() != std::streamoff(kLongScheduleBytes))
      throw std::runtime_error("invalid long schedule size");
    manifest_.resize(((kLongScheduleBytes + kChunkBytes - 1) / kChunkBytes) *
                     32);
    std::ifstream hashes(std::string(path) + ".chunks", std::ios::binary);
    if (!hashes.read(reinterpret_cast<char *>(manifest_.data()),
                     manifest_.size()) ||
        hashes.peek() != EOF ||
        sha256(std::span<const uint8_t>(manifest_)) != kLongNetwork)
      throw std::runtime_error("invalid long schedule manifest");
  }
  std::vector<uint8_t> read(size_t offset, size_t n)
  {
    if (!n || offset > kLongScheduleBytes || n > kLongScheduleBytes - offset)
      throw std::out_of_range("invalid schedule slice");
    std::vector<uint8_t> out;
    out.reserve(n);
    std::vector<uint8_t> chunk(kChunkBytes);
    while (n) {
      auto base = offset - offset % kChunkBytes;
      auto size = std::min(kChunkBytes, kLongScheduleBytes - base);
      {
        std::lock_guard lock(mutex_);
        file_.seekg(base);
        if (!file_.read(reinterpret_cast<char *>(chunk.data()), size))
          throw std::runtime_error("cannot read schedule chunk");
      }
      auto digest = sha256(std::span<const uint8_t>(chunk.data(), size));
      if (std::memcmp(digest.data(),
                      manifest_.data() + 32 * (base / kChunkBytes), 32))
        throw std::runtime_error("invalid schedule chunk");
      auto begin = chunk.begin() + (offset - base);
      auto take = std::min(n, size - (offset - base));
      out.insert(out.end(), begin, begin + take);
      offset += take;
      n -= take;
    }
    return out;
  }
};
inline LongSchedule &
long_schedule()
{
  static LongSchedule schedule;
  return schedule;
}
} // namespace hogd::private_inference
