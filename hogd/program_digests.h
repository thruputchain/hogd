// -*-C++-*-

#pragma once

#include <array>
#include <cstdint>

namespace hogd {

/// The shape digest of one RPC procedure, from protocol/program-digests.json
/// at the protocol commit hogd was built from. The digest is SHA-256 over the
/// canonical wire shape of the procedure's argument and result types, so two
/// protocol commits with equal digests exchange identical bytes for it.
struct ProcedureDigest {
  std::uint32_t program;
  std::uint32_t version;
  std::uint32_t procedure;
  std::array<std::uint8_t, 32> digest;
};

/// The digest of (program, version, procedure), or nullptr when the protocol
/// defines no such procedure. The table is generated at build time by
/// cmake/write_program_digests_cc.cmake.
const ProcedureDigest *find_procedure_digest(std::uint32_t program,
                                             std::uint32_t version,
                                             std::uint32_t procedure);

} // namespace hogd
