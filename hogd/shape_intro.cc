#include "hogd/shape_intro.h"

#include <cstdint>
#include <utility>

#include "hogd/program_digests.h"
#include "shape_intro.hh"
#include "x23/x23.h"

namespace hogd {

ShapeIntroResult
check_procedure_shapes(std::uint32_t program, std::uint32_t version,
                       const ProcedureShapeList &shapes)
{
  ShapeIntroResult result(ShapeIntroOutcome::SHAPE_INTRO_MISMATCHED);
  auto &mismatches = result.mismatches();
  for (const ProcedureShape &shape : shapes) {
    const ProcedureDigest *server =
        find_procedure_digest(program, version, shape.procedure);
    if (server != nullptr && server->digest == shape.digest) {
      continue;
    }
    ShapeMismatch mismatch{.procedure = shape.procedure,
                           .client_digest = shape.digest};
    if (server != nullptr) {
      mismatch.server_digest = x23::Ptr<ShapeDigest>(server->digest);
    }
    mismatches.push_back(std::move(mismatch));
  }
  if (mismatches.empty()) {
    return ShapeIntroResult(ShapeIntroOutcome::SHAPE_INTRO_ACCEPTED);
  }
  return result;
}

} // namespace hogd
