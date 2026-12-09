#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <openssl/evp.h>
#include <stdexcept>
#include <string>
#include <vector>

namespace inference {
// The canonical byte representation identifies the model circuit, allocation
// order and arithmetic version. Hash in blocks to avoid a crypto call per gate.
class Wiring {
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash{EVP_MD_CTX_new(),
                                                               EVP_MD_CTX_free};
  std::unique_ptr<FILE, decltype(&std::fclose)> file{nullptr, std::fclose};
  std::unique_ptr<FILE, decltype(&std::fclose)> manifest{nullptr, std::fclose};
  bool wide;
  std::vector<unsigned char> bytes;
  size_t used{};
  void flush()
  {
    if (!used)
      return;
    unsigned char digest[32];
    if (wide &&
        (EVP_Digest(bytes.data(), used, digest, nullptr, EVP_sha256(),
                    nullptr) != 1 ||
         (manifest && std::fwrite(digest, 1, 32, manifest.get()) != 32)))
      throw std::runtime_error("cannot record schedule chunk digest");
    if (EVP_DigestUpdate(hash.get(), wide ? digest : bytes.data(),
                         wide ? 32 : used) != 1 ||
        (file && std::fwrite(bytes.data(), 1, used, file.get()) != used))
      throw std::runtime_error("cannot record public circuit");
    used = 0;
  }

public:
  explicit Wiring(const char *output = nullptr, bool extended = false)
    : wide(extended), bytes(wide ? 10 * 65536 : 7 * 4096)
  {
    if (!hash || EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) != 1)
      throw std::runtime_error("SHA256 initialization failed");
    if (output) {
      file.reset(std::fopen(output, "wbx"));
      if (wide)
        manifest.reset(
            std::fopen((std::string(output) + ".chunks").c_str(), "wbx"));
      if (!file || (wide && !manifest))
        throw std::runtime_error("expected a new schedule file");
    }
  }
  void gate(unsigned a, unsigned b, unsigned dst, bool nonlinear)
  {
    if ((a | b | dst) > (wide ? 0xffffffU : UINT16_MAX))
      throw std::runtime_error("register limit");
    bytes[used++] = nonlinear;
    for (auto r : {a, b, dst}) {
      bytes[used++] = static_cast<unsigned char>(r);
      bytes[used++] = static_cast<unsigned char>(r >> 8);
      if (wide)
        bytes[used++] = static_cast<unsigned char>(r >> 16);
    }
    if (used == bytes.size())
      flush();
  }
  std::array<unsigned char, 32> finish()
  {
    flush();
    std::array<unsigned char, 32> result;
    if (EVP_DigestFinal_ex(hash.get(), result.data(), nullptr) != 1 ||
        (file && std::fclose(file.release()) != 0) ||
        (manifest && std::fclose(manifest.release()) != 0))
      throw std::runtime_error("schedule finalization failed");
    return result;
  }
};
} // namespace inference
