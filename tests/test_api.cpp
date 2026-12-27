#include "heartbeat/api.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <string>

using namespace heartbeat;
using namespace std::chrono_literals;

namespace {

TimePoint at(long long seconds) { return TimePoint{} + std::chrono::seconds(seconds); }

http::Request request(const std::string& method, const std::string& path,
                      const std::string& query = "") {
  http::Request value;
  value.method = method;
  value.path = path;
  value.query = query;
  value.target = path + (query.empty() ? "" : "?" + query);
  value.version = "HTTP/1.1";
  return value;
}

class ApiTest : public ::testing::Test {
 protected:
  TimePoint now = at(1000);
  Monitor monitor{[this] { return now; }};
  Api api{monitor};
};

TEST_F(ApiTest, HealthzAndUnsupportedMethod) {
  const auto ok = api.handle(request("GET", "/healthz"));
  EXPECT_EQ(ok.status, 200);
  EXPECT_NE(ok.body.find("\"status\":\"ok\""), std::string::npos);
  EXPECT_EQ(api.handle(request("POST", "/healthz")).status, 405);
}

TEST_F(ApiTest, AddCheckAndGetCheck) {
  const auto created = api.handle(request("POST", "/api/checks",
      "id=backup&period_sec=5&grace_sec=2"));
  EXPECT_EQ(created.status, 201);
  EXPECT_NE(created.body.find("\"id\":\"backup\""), std::string::npos);
  EXPECT_NE(created.body.find("\"state\":\"waiting\""), std::string::npos);
  EXPECT_NE(created.body.find("\"period_sec\":5"), std::string::npos);

  const auto fetched = api.handle(request("GET", "/api/checks/backup"));
  EXPECT_EQ(fetched.status, 200);
  EXPECT_EQ(fetched.body, created.body);
  ASSERT_TRUE(monitor.snapshot("backup").has_value());
  EXPECT_EQ(monitor.snapshot("backup")->grace_sec, 2);
}

TEST_F(ApiTest, AddCheckUsesDefaultsAndRejectsInvalidInput) {
  const auto created = api.handle(request("POST", "/api/checks", "id=defaults"));
  EXPECT_EQ(created.status, 201);
  EXPECT_EQ(monitor.snapshot("defaults")->period_sec, 60);
  EXPECT_EQ(monitor.snapshot("defaults")->grace_sec, 10);
  EXPECT_EQ(api.handle(request("POST", "/api/checks")).status, 400);
  EXPECT_EQ(api.handle(request("POST", "/api/checks", "id=bad&period_sec=abc")).status, 400);
  EXPECT_EQ(api.handle(request("POST", "/api/checks", "id=zero&period_sec=0")).status, 400);
  EXPECT_EQ(api.handle(request("POST", "/api/checks", "id=bad%20id")).status, 400);
  EXPECT_EQ(api.handle(request("POST", "/api/checks", "id=defaults")).status, 409);
  EXPECT_EQ(monitor.size(), 1u);
}

TEST_F(ApiTest, PingDrivesStateAndDeadline) {
  ASSERT_EQ(monitor.add_check("backup", 5, 2), AddResult::Ok);
  const auto ping = api.handle(request("POST", "/ping/backup"));
  EXPECT_EQ(ping.status, 200);
  EXPECT_EQ(monitor.snapshot("backup")->state, CheckState::Up);
  const auto check = api.handle(request("GET", "/api/checks/backup"));
  EXPECT_NE(check.body.find("\"deadline_in_sec\":7"), std::string::npos);
  EXPECT_NE(check.body.find("\"last_ping_age_sec\":0"), std::string::npos);
  EXPECT_EQ(api.handle(request("GET", "/ping/backup")).status, 200);
}

TEST_F(ApiTest, GetCheckReflectsTimeoutAndRecovery) {
  ASSERT_EQ(monitor.add_check("backup", 5, 2), AddResult::Ok);
  monitor.ping("backup");
  now += 7s;
  const auto timed_out = api.handle(request("GET", "/api/checks/backup"));
  EXPECT_EQ(timed_out.status, 200);
  EXPECT_NE(timed_out.body.find("\"state\":\"down\""), std::string::npos);
  EXPECT_NE(timed_out.body.find("\"timeouts\":1"), std::string::npos);
  EXPECT_EQ(api.handle(request("POST", "/ping/backup")).status, 200);
  const auto recovered = api.handle(request("GET", "/api/checks/backup"));
  EXPECT_NE(recovered.body.find("\"state\":\"up\""), std::string::npos);
  EXPECT_NE(recovered.body.find("\"recoveries\":1"), std::string::npos);
}

TEST_F(ApiTest, ListReturnsAllChecks) {
  monitor.add_check("beta", 30, 0);
  monitor.add_check("alpha", 60, 0);
  const auto response = api.handle(request("GET", "/api/checks"));
  EXPECT_EQ(response.status, 200);
  EXPECT_EQ(response.body.front(), '[');
  const std::size_t alpha = response.body.find("\"id\":\"alpha\"");
  const std::size_t beta = response.body.find("\"id\":\"beta\"");
  ASSERT_NE(alpha, std::string::npos);
  ASSERT_NE(beta, std::string::npos);
  EXPECT_LT(alpha, beta);
}

TEST_F(ApiTest, MissingRoutesAndMethodsReturn404Or405) {
  EXPECT_EQ(api.handle(request("GET", "/api/checks/missing")).status, 404);
  EXPECT_EQ(api.handle(request("POST", "/ping/missing")).status, 404);
  EXPECT_EQ(api.handle(request("GET", "/no-such-route")).status, 404);
  EXPECT_EQ(api.handle(request("DELETE", "/api/checks")).status, 405);
  EXPECT_EQ(api.handle(request("POST", "/api/checks/missing")).status, 405);
}

TEST_F(ApiTest, RootListsEndpoints) {
  const auto response = api.handle(request("GET", "/"));
  EXPECT_EQ(response.status, 200);
  EXPECT_NE(response.body.find("/ping/"), std::string::npos);
  EXPECT_NE(response.body.find("/api/checks"), std::string::npos);
}


TEST_F(ApiTest, MetricsExposeStateAndCounters) {
  ASSERT_EQ(monitor.add_check("backup", 5, 1), AddResult::Ok);
  ASSERT_TRUE(monitor.ping("backup"));
  now += 6s;
  ASSERT_EQ(monitor.tick_once(), 1);
  const auto response = api.handle(request("GET", "/metrics"));
  EXPECT_EQ(response.status, 200);
  EXPECT_NE(response.content_type.find("text/plain"), std::string::npos);
  EXPECT_NE(response.body.find("heartbeat_checks{state=\"down\"} 1"), std::string::npos);
  EXPECT_NE(response.body.find("heartbeat_timeouts_total 1"), std::string::npos);
  EXPECT_EQ(api.handle(request("POST", "/metrics")).status, 405);
}

TEST_F(ApiTest, RootListsMetricsEndpoint) {
  const auto response = api.handle(request("GET", "/"));
  EXPECT_NE(response.body.find("/metrics"), std::string::npos);
}

}  // namespace