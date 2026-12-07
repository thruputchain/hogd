#include "hogd/shape_intro.h"

#include <gtest/gtest.h>

#include <cstdint>

#include "db_gateway.hh"
#include "hogd/program_digests.h"
#include "indexer.hh"
#include "sched_gateway.hh"
#include "shape_intro.hh"
#include "view_gateway.hh"

namespace hogd {
namespace {

constexpr std::uint32_t kProgram = SchedGateway1::program;
constexpr std::uint32_t kVersion = SchedGateway1::version;

ProcedureShape
served_shape(std::uint32_t procedure)
{
  const ProcedureDigest *digest =
      find_procedure_digest(kProgram, kVersion, procedure);
  EXPECT_NE(digest, nullptr) << "procedure " << procedure;
  ProcedureShape shape{.procedure = procedure, .digest = {}};
  if (digest != nullptr) {
    shape.digest = digest->digest;
  }
  return shape;
}

// The table is generated from protocol/program-digests.json; every gateway
// program's intro_shapes procedure must be in it, or a gateway cannot
// introduce the shape of the intro itself.
TEST(ShapeIntro, DigestTableCoversGatewayIntroShapes)
{
  EXPECT_NE(find_procedure_digest(SchedGateway1::program,
                                  SchedGateway1::version, 6),
            nullptr);
  EXPECT_NE(find_procedure_digest(DbGateway1::program, DbGateway1::version, 4),
            nullptr);
  EXPECT_NE(find_procedure_digest(ViewGateway1::program, ViewGateway1::version,
                                  3),
            nullptr);
  EXPECT_NE(find_procedure_digest(IndexerBlockExplorer1::program,
                                  IndexerBlockExplorer1::version, 7),
            nullptr);
  EXPECT_EQ(find_procedure_digest(kProgram, kVersion, 99), nullptr);
  EXPECT_EQ(find_procedure_digest(kProgram, kVersion + 1, 0), nullptr);
}

TEST(ShapeIntro, AcceptsMatchingDigests)
{
  ProcedureShapeList shapes;
  for (std::uint32_t procedure = 0; procedure <= 6; ++procedure) {
    shapes.push_back(served_shape(procedure));
  }

  ShapeIntroResult result = check_procedure_shapes(kProgram, kVersion, shapes);
  EXPECT_EQ(result.outcome(), ShapeIntroOutcome::SHAPE_INTRO_ACCEPTED);
}

TEST(ShapeIntro, ReportsDigestMismatch)
{
  ProcedureShapeList shapes;
  shapes.push_back(served_shape(0));
  ProcedureShape changed = served_shape(1);
  const ShapeDigest server_digest = changed.digest;
  changed.digest[7] ^= 0x01;
  shapes.push_back(changed);
  shapes.push_back(served_shape(2));

  ShapeIntroResult result = check_procedure_shapes(kProgram, kVersion, shapes);
  ASSERT_EQ(result.outcome(), ShapeIntroOutcome::SHAPE_INTRO_MISMATCHED);
  ASSERT_EQ(result.mismatches().size(), 1U);
  const ShapeMismatch &mismatch = result.mismatches()[0];
  EXPECT_EQ(mismatch.procedure, 1U);
  EXPECT_EQ(mismatch.client_digest, changed.digest);
  ASSERT_TRUE(mismatch.server_digest);
  EXPECT_EQ(*mismatch.server_digest, server_digest);
}

TEST(ShapeIntro, ReportsUnknownProcedure)
{
  ProcedureShapeList shapes;
  shapes.push_back(served_shape(0));
  ProcedureShape unknown{.procedure = 99, .digest = {}};
  unknown.digest.fill(0xab);
  shapes.push_back(unknown);

  ShapeIntroResult result = check_procedure_shapes(kProgram, kVersion, shapes);
  ASSERT_EQ(result.outcome(), ShapeIntroOutcome::SHAPE_INTRO_MISMATCHED);
  ASSERT_EQ(result.mismatches().size(), 1U);
  const ShapeMismatch &mismatch = result.mismatches()[0];
  EXPECT_EQ(mismatch.procedure, 99U);
  EXPECT_EQ(mismatch.client_digest, unknown.digest);
  EXPECT_FALSE(mismatch.server_digest);
}

// A digest is only compared within its own program: SchedGateway's
// procedure 1 digest sent to DbGateway procedure 1 is a mismatch.
TEST(ShapeIntro, ComparesWithinProgram)
{
  ProcedureShapeList shapes;
  shapes.push_back(served_shape(1));

  ShapeIntroResult result =
      check_procedure_shapes(DbGateway1::program, DbGateway1::version, shapes);
  ASSERT_EQ(result.outcome(), ShapeIntroOutcome::SHAPE_INTRO_MISMATCHED);
  ASSERT_EQ(result.mismatches().size(), 1U);
  EXPECT_TRUE(result.mismatches()[0].server_digest);
}

TEST(ShapeIntro, EmptyListAccepted)
{
  ShapeIntroResult result =
      check_procedure_shapes(kProgram, kVersion, ProcedureShapeList{});
  EXPECT_EQ(result.outcome(), ShapeIntroOutcome::SHAPE_INTRO_ACCEPTED);
}

} // namespace
} // namespace hogd
