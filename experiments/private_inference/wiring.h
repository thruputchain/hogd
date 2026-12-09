#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <openssl/evp.h>
#include <stdexcept>

namespace inference {
// The canonical byte representation identifies the model circuit, allocation
// order and arithmetic version. Hash in blocks to avoid a crypto call per gate.
class Wiring {
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash{EVP_MD_CTX_new(),
                                                               EVP_MD_CTX_free};
  std::unique_ptr<FILE, decltype(&std::fclose)> file{nullptr, std::fclose};
  std::array<unsigned char, 7 * 4096> bytes{};
  size_t used{};
  void flush()
  {
    if (EVP_DigestUpdate(hash.get(), bytes.data(), used) != 1 ||
        (file && std::fwrite(bytes.data(), 1, used, file.get()) != used))
      throw std::runtime_error("cannot record public circuit");
    used = 0;
  }

public:
  explicit Wiring(const char *output = nullptr)
  {
    if (!hash || EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) != 1)
      throw std::runtime_error("SHA256 initialization failed");
    if (output) {
      file.reset(std::fopen(output, "wbx"));
      if (!file)
        throw std::runtime_error("expected a new schedule file");
    }
  }
  void gate(unsigned a, unsigned b, unsigned dst, bool nonlinear)
  {
    if ((a | b | dst) > UINT16_MAX)
      throw std::runtime_error("register limit");
    bytes[used++] = nonlinear;
    for (auto r : {a, b, dst}) {
      bytes[used++] = static_cast<unsigned char>(r);
      bytes[used++] = static_cast<unsigned char>(r >> 8);
    }
    if (used == bytes.size())
      flush();
  }
  std::array<unsigned char, 32> finish()
  {
    flush();
    std::array<unsigned char, 32> result;
    if (EVP_DigestFinal_ex(hash.get(), result.data(), nullptr) != 1 ||
        (file && std::fclose(file.release()) != 0))
      throw std::runtime_error("schedule finalization failed");
    return result;
  }
};
} // namespace inference
