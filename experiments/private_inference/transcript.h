// Files are created exclusively in a fresh client-only directory. Each frame
// ends with its own size to permit reverse streaming the hash chain.
#pragma once
#include "emp-tool/runtime/core/utils.h"
#include "wiring.h"
#include <array>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <sys/stat.h>
#include <vector>

namespace inference {
class Transcript {
  std::filesystem::path dir;
  FILE *program{}, *inputs{}, *outputs{};
  std::vector<unsigned char> frame;
  size_t input_count{};
  std::optional<Wiring> wiring;
  bool wide;
  uint32_t gates_in_frame{};
  static void write(FILE *file, const void *data, size_t n)
  {
    if (std::fwrite(data, 1, n, file) != n)
      throw std::runtime_error("transcript write failed");
  }
  void flush()
  {
    if (frame.empty())
      return;
    unsigned char size[]{(unsigned char)frame.size(),
                         (unsigned char)(frame.size() >> 8)};
    write(program, size, 2);
    write(program, frame.data(), frame.size());
    write(program, size, 2);
    frame.clear();
  }

  void flush_tables()
  {
    if (!gates_in_frame)
      return;
    uint32_t size = frame.size();
    write(program, &gates_in_frame, 4);
    write(program, &size, 4);
    if (size)
      write(program, frame.data(), size);
    gates_in_frame = 0;
    frame.clear();
  }

public:
  explicit Transcript(const char *path, bool shared = false,
                      bool extended = false)
    : dir(path), wide(extended)
  {
    if (wide && !shared)
      throw std::runtime_error("extended sessions require --export-shared");
    if (::mkdir(path, 0700) != 0)
      throw std::runtime_error("expected a fresh session directory");
    if (shared)
      wiring.emplace(nullptr, wide);
    program = std::fopen((dir / "program").c_str(), "wbx");
    inputs = std::fopen((dir / "inputs").c_str(), "wbx");
    outputs = std::fopen((dir / "decoder.private").c_str(), "wbx");
    if (!program || !inputs || !outputs)
      throw std::runtime_error("cannot create session files");
  }
  void seed(emp::block s) { write(inputs, &s, 16); }
  void input(unsigned id, emp::block active)
  {
    if (id != input_count++ || id >= 64)
      throw std::runtime_error("unexpected input slot");
    write(inputs, &active, 16);
  }
  void gate(unsigned a, unsigned b, unsigned dst, const emp::block *tables)
  {
    if (wiring) {
      wiring->gate(a, b, dst, tables != nullptr);
      if (tables) {
        auto p = reinterpret_cast<const unsigned char *>(tables);
        frame.insert(frame.end(), p, p + 32);
      }
      ++gates_in_frame;
      if (gates_in_frame == 1024)
        flush_tables();
      return;
    }
    if (std::max({a, b, dst}) > UINT16_MAX)
      throw std::runtime_error("register limit");
    if (frame.size() + (tables ? 39 : 7) > 2048)
      flush();
    frame.push_back(tables != nullptr);
    for (auto reg : {a, b, dst}) {
      frame.push_back(reg & 255);
      frame.push_back(reg >> 8);
    }
    if (tables) {
      auto p = reinterpret_cast<const unsigned char *>(tables);
      frame.insert(frame.end(), p, p + 32);
    }
  }
  void output(unsigned reg, emp::block zero, emp::block one)
  {
    unsigned char id[]{(unsigned char)reg, (unsigned char)(reg >> 8)};
    write(outputs, id, 2);
    if (wide) {
      unsigned char high = reg >> 16;
      write(outputs, &high, 1);
    }
    write(outputs, &zero, 16);
    write(outputs, &one, 16);
  }
  void finish()
  {
    if (wiring) {
      flush_tables();
      auto digest = wiring->finish();
      write(inputs, digest.data(), digest.size());
    }
    else
      flush();
    for (auto file : {inputs, outputs, program})
      if (std::fclose(file))
        throw std::runtime_error("transcript finalization failed");
    // Presence signals that all three files are complete.
    std::filesystem::rename(dir / "program",
                            dir / (wiring ? "tables.ready" : "program.ready"));
  }
};
} // namespace inference
