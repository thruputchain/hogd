#include <cstdint>
#include <string>
#include <string_view>

#include "hogd/base/json.h"
#include "hogd/base/types.h"
#include "hogd/http/http.h"
#include "hogd/http/http_test.h"
#include "hogd/metrics/health.h"
#include "hogd/metrics/shared.h"
#include "hogd/version.h"
#include "operator.hh"
#include "x23/progname.h"
#include "gtest/gtest.h"

#include <unistd.h>

namespace hogd {
namespace {

void
expect_json_string_field(const json::Value &object, std::string_view field,
                         std::string_view expected)
{
  const json::Value *value = object.find(field);
  ASSERT_NE(value, nullptr) << field;
  EXPECT_EQ(value->as_string(), expected) << field;
}

void
expect_json_integer_field(const json::Value &object, std::string_view field,
                          std::int64_t expected)
{
  const json::Value *value = object.find(field);
  ASSERT_NE(value, nullptr) << field;
  EXPECT_EQ(value->as_integer(), expected) << field;
}

void
expect_status_dump(Health::Status status, std::string_view expected_status)
{
  Health::instance().set_status(status)();

  auto parsed = json::parse(Health::instance().dump_to_string()());
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
  expect_json_string_field(*parsed, "status", expected_status);
}

class HealthTest : public ::testing::Test {
protected:
  void SetUp() override
  {
    Health::instance().set_role("", "")();
    Health::instance().set_status(Health::Status::kStarting)();
    Health::instance().set_current_block_height(-1)();
  }
};

TEST_F(HealthTest, InstanceReturnsSingleton)
{
  EXPECT_EQ(&Health::instance(), &Health::instance());
}

TEST_F(HealthTest, DumpToStringReturnsJsonHealthState)
{
  const std::string contents = Health::instance().dump_to_string()();
  ASSERT_FALSE(contents.empty());

  auto parsed = json::parse(contents);
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message;

  const json::Value *process_name = parsed->find("process_name");
  ASSERT_NE(process_name, nullptr);
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  ASSERT_TRUE(process_name->as_string().has_value());
  EXPECT_FALSE(process_name->as_string()->empty());

  expect_json_integer_field(*parsed, "pid", getpid());
  expect_json_string_field(*parsed, "executable_path", x23::getprogpath());

  const json::Value *timestamp = parsed->find("last_updated_timestamp");
  ASSERT_NE(timestamp, nullptr);
  ASSERT_TRUE(timestamp->as_string().has_value());
  EXPECT_FALSE(timestamp->as_string()->empty());
  const std::string_view timestamp_value = *timestamp->as_string();
  // NOLINTEND(bugprone-unchecked-optional-access)
  EXPECT_NE(timestamp_value.find('T'), std::string_view::npos);
  ASSERT_FALSE(timestamp_value.empty());
  EXPECT_EQ(timestamp_value.back(), 'Z');

  expect_json_string_field(*parsed, "status", "starting");
  expect_json_integer_field(*parsed, "current_block_height", -1);
  expect_json_string_field(*parsed, "schema", "thruput-health-v1");
  expect_json_string_field(*parsed, "role", "");
  expect_json_string_field(*parsed, "readiness", "starting");
  expect_json_string_field(*parsed, "readiness_detail", "");
  const json::Value *build = parsed->find("build");
  ASSERT_NE(build, nullptr);
  expect_json_string_field(*build, "version", version::kHogdVersion);
  expect_json_string_field(*build, "commit", version::kHogdGitHash);
  const json::Value *token = parsed->find("protocol_token");
  ASSERT_NE(token, nullptr);
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  EXPECT_TRUE(token->as_string()->starts_with("hogp/"));
  const json::Value *positions = parsed->find("positions");
  ASSERT_NE(positions, nullptr);
  EXPECT_TRUE(positions->as_array().empty());
}

// The /health JSON and the operator program render one state.
TEST_F(HealthTest, JsonAndOperatorStatusAgree)
{
  Health::instance().set_role("indexer", "indexed")();
  Health::instance().set_status(Health::Status::kOk)();
  Health::instance().set_current_block_height(42)();

  auto parsed = json::parse(Health::instance().dump_to_string()());
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
  const OperatorStatus reply = Health::instance().operator_status()();

  expect_json_string_field(*parsed, "role", "indexer");
  EXPECT_EQ(std::string_view(reply.role), "indexer");
  expect_json_string_field(*parsed, "process_name", reply.process_name);
  expect_json_string_field(*parsed, "protocol_token", reply.protocol_token);
  EXPECT_EQ(std::string_view(reply.build_version), version::kHogdVersion);
  EXPECT_EQ(std::string_view(reply.build_commit), version::kHogdGitHash);
  EXPECT_FALSE(reply.network_hash);

  expect_json_string_field(*parsed, "readiness", "ready");
  EXPECT_EQ(reply.readiness, OperatorReadiness::OPERATOR_READY);

  const json::Value *positions = parsed->find("positions");
  ASSERT_NE(positions, nullptr);
  ASSERT_EQ(positions->as_array().size(), 1U);
  expect_json_string_field(positions->as_array()[0], "name", "indexed");
  expect_json_integer_field(positions->as_array()[0], "height", 42);
  EXPECT_EQ(positions->as_array()[0].find("block_hash"), nullptr);
  ASSERT_EQ(reply.positions.size(), 1U);
  EXPECT_EQ(std::string_view(reply.positions[0].name), "indexed");
  EXPECT_EQ(reply.positions[0].height, 42);
  EXPECT_FALSE(reply.positions[0].block_hash);
}

TEST_F(HealthTest, NoPositionUntilHeightIsKnown)
{
  Health::instance().set_role("indexer", "indexed")();

  auto parsed = json::parse(Health::instance().dump_to_string()());
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
  EXPECT_TRUE(parsed->find("positions")->as_array().empty());
  EXPECT_TRUE(Health::instance().operator_status()().positions.empty());
}

TEST_F(HealthTest, ReadinessFollowsStatus)
{
  struct Case {
    Health::Status status;
    std::string_view readiness;
    OperatorReadiness wire;
  };
  for (const Case &c : {Case{.status = Health::Status::kStarting,
                             .readiness = "starting",
                             .wire = OperatorReadiness::OPERATOR_STARTING},
                        Case{.status = Health::Status::kOk,
                             .readiness = "ready",
                             .wire = OperatorReadiness::OPERATOR_READY},
                        Case{.status = Health::Status::kError,
                             .readiness = "not_ready",
                             .wire = OperatorReadiness::OPERATOR_NOT_READY}}) {
    Health::instance().set_status(c.status, "why")();
    auto parsed = json::parse(Health::instance().dump_to_string()());
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    expect_json_string_field(*parsed, "readiness", c.readiness);
    expect_json_string_field(*parsed, "readiness_detail", "why");
    const OperatorStatus reply = Health::instance().operator_status()();
    EXPECT_EQ(reply.readiness, c.wire);
    EXPECT_EQ(std::string_view(reply.readiness_detail), "why");
  }
  // A later status without a detail clears it.
  Health::instance().set_status(Health::Status::kOk)();
  EXPECT_TRUE(Health::instance().operator_status()().readiness_detail.empty());
}

TEST_F(HealthTest, SettersUpdateDumpedJsonHealthState)
{
  Health::instance().set_status(Health::Status::kError)();
  Health::instance().set_current_block_height(123)();

  auto parsed = json::parse(Health::instance().dump_to_string()());
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message;

  expect_json_string_field(*parsed, "status", "error");
  expect_json_integer_field(*parsed, "current_block_height", 123);
}

TEST_F(HealthTest, DumpsAllStatusValues)
{
  expect_status_dump(Health::Status::kStarting, "starting");
  expect_status_dump(Health::Status::kOk, "ok");
  expect_status_dump(Health::Status::kError, "error");
}

TEST_F(HealthTest, HealthMetricsRoutesReturnExpectedResponses)
{
  HttpServer server;

  add_health_metrics_routes(server);
  uint16_t port = server.start_server(x23::HostPort{"127.0.0.1", 0});

  std::string http_response =
      request(port, "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n");
  EXPECT_NE(http_response.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
  EXPECT_NE(http_response.find("Content-Type: application/json\r\n"),
            std::string::npos);
  EXPECT_NE(http_response.find("\"process_name\""), std::string::npos);
  EXPECT_NE(http_response.find("\"status\""), std::string::npos);

  EXPECT_NE(request(port, "GET /livez HTTP/1.1\r\nHost: localhost\r\n\r\n")
                .find("HTTP/1.1 200 OK\r\n"),
            std::string::npos);
}

TEST_F(HealthTest, ReadyzFollowsStatus)
{
  HttpServer server;
  add_health_metrics_routes(server);
  uint16_t port = server.start_server(x23::HostPort{"127.0.0.1", 0});
  auto readyz = [port] {
    return request(port, "GET /readyz HTTP/1.1\r\nHost: localhost\r\n\r\n");
  };

  std::string response = readyz();
  EXPECT_NE(response.find("HTTP/1.1 503 Service Unavailable\r\n"),
            std::string::npos);
  EXPECT_NE(response.find("starting\n"), std::string::npos);

  Health::instance().set_status(Health::Status::kOk)();
  response = readyz();
  EXPECT_NE(response.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
  EXPECT_NE(response.find("ready\n"), std::string::npos);

  Health::instance().set_status(Health::Status::kError)();
  response = readyz();
  EXPECT_NE(response.find("HTTP/1.1 503 Service Unavailable\r\n"),
            std::string::npos);
  EXPECT_NE(response.find("not_ready\n"), std::string::npos);
}

TEST_F(HealthTest, HeapProfileRouteIsAbsentByDefault)
{
  HttpServer server;
  add_health_metrics_routes(server);
  uint16_t port = server.start_server(x23::HostPort{"127.0.0.1", 0});
  const std::string response =
      request(port,
              "GET /debug/pprof/heap HTTP/1.1\r\nHost: localhost\r\n\r\n");
  EXPECT_NE(response.find("HTTP/1.1 404"), std::string::npos);
}

} // namespace
} // namespace hogd
