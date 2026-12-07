// -*-C++-*-

#pragma once

#include <cstdint>

#include "shape_intro.hh"

namespace hogd {

/// Answer a gateway's `*_intro_shapes` call for one program version.
///
/// Compares each (procedure, digest) the client sends with the digest hogd
/// was built with (hogd/program_digests.h). Accepts when every digest
/// matches, including an empty list. Otherwise lists every mismatched
/// procedure, with the server digest, or no server digest when hogd does not
/// serve that procedure.
ShapeIntroResult check_procedure_shapes(std::uint32_t program,
                                        std::uint32_t version,
                                        const ProcedureShapeList &shapes);

} // namespace hogd
