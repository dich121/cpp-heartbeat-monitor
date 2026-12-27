#include "heartbeat/api.hpp"

#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <sstream>
#include <string_view>
#include <utility>

namespace heartbeat {

namespace {

http::Response json_response(int status, std::string body) {
  http::Response response;
  response.status = status;
  response.body = std::move(body);
  return response;
}

http::Response error_response(int status, std::string_view error) {
  std::string body = "{\"error\":\"";
  body.append(error);
  body += "\"}";
  return json_response(status, std::move(body));
}

std::string json_escape(std::string_view text) {
  std::string escaped;
  escaped.reserve(text.size() + 8);
  char buffer[8];
  for (const unsigned char c : text) {
    switch (c) {
      case '"': escaped += "\\\""; break;
      case '\\': escaped += "\\\\"; break;
      case '\n': escaped += "\\n"; break;
      case '\r': escaped += "\\r"; break;
      case '\t': escaped += "\\t"; break;
      default:
        if (c < 0x20) {
          std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
          escaped += buffer;
        } else {
          escaped.push_back(static_cast<char>(c));
        }
    }
  }
  return escaped;
}

long long seconds_between(TimePoint from, TimePoint to) {
  return std::chrono::duration_cast<std::chrono::seconds>(to - from).count();
}

void append_check_json(std::ostringstream& out, const CheckSnapshot& check, TimePoint now) {
  out << "{\"id\":\"" << json_escape(check.id) << "\",";
  out << "\"state\":\"" << to_string(check.state) << "\",";
  out << "\"period_sec\":" << check.period_sec << ',';
  out << "\"grace_sec\":" << check.grace_sec << ',';
  out << "\"timeouts\":" << check.timeouts << ',';
  out << "\"recoveries\":" << check.recoveries;
  if (check.last_ping) {
    out << ",\"last_ping_age_sec\":" << seconds_between(*check.last_ping, now);
  } else {
    out << ",\"last_ping_age_sec\":null";
  }
  if (check.deadline) {
    out << ",\"deadline_in_sec\":" << seconds_between(now, *check.deadline);
  } else {
    out << ",\"deadline_in_sec\":null";
  }
  if (check.down_since) {
    out << ",\"down_for_sec\":" << seconds_between(*check.down_since, now);
  }
  out << '}';
}

std::string check_json(const CheckSnapshot& check, TimePoint now) {
  std::ostringstream out;
  append_check_json(out, check, now);
  return out.str();
}

std::string checks_json(const std::vector<CheckSnapshot>& checks, TimePoint now) {
  std::ostringstream out;
  out << '[';
  for (std::size_t i = 0; i < checks.size(); ++i) {
    if (i != 0) out << ',';
    append_check_json(out, checks[i], now);
  }
  out << ']';
  return out.str();
}

std::optional<std::int64_t> parse_integer(std::string_view value) {
  if (value.empty()) return std::nullopt;
  std::int64_t result = 0;
  const char* begin = value.data();
  const char* end = value.data() + value.size();
  const auto parsed = std::from_chars(begin, end, result);
  if (parsed.ec != std::errc() || parsed.ptr != end) return std::nullopt;
  return result;
}

bool parse_optional_integer(const std::map<std::string, std::string>& query,
                            const char* name, std::int64_t fallback, std::int64_t& out) {
  auto it = query.find(name);
  if (it == query.end()) {
    out = fallback;
    return true;
  }
  auto parsed = parse_integer(it->second);
  if (!parsed) return false;
  out = *parsed;
  return true;
}

std::string metrics_text(const std::vector<CheckSnapshot>& checks) {
  std::size_t waiting = 0, up = 0, down = 0;
  std::uint64_t timeouts = 0, recoveries = 0;
  for (const auto& check : checks) {
    switch (check.state) {
      case CheckState::Waiting: ++waiting; break;
      case CheckState::Up: ++up; break;
      case CheckState::Down: ++down; break;
    }
    timeouts += check.timeouts;
    recoveries += check.recoveries;
  }
  std::ostringstream out;
  out << "# HELP heartbeat_checks Number of checks by state.\n"
      << "# TYPE heartbeat_checks gauge\n"
      << "heartbeat_checks{state=\"waiting\"} " << waiting << '\n'
      << "heartbeat_checks{state=\"up\"} " << up << '\n'
      << "heartbeat_checks{state=\"down\"} " << down << '\n'
      << "# HELP heartbeat_timeouts_total Total timeout transitions.\n"
      << "# TYPE heartbeat_timeouts_total counter\n"
      << "heartbeat_timeouts_total " << timeouts << '\n'
      << "# HELP heartbeat_recoveries_total Total timeout recoveries.\n"
      << "# TYPE heartbeat_recoveries_total counter\n"
      << "heartbeat_recoveries_total " << recoveries << '\n';
  return out.str();
}

}  // namespace

http::Response Api::handle(const http::Request& request) {
  const std::string& method = request.method;
  const std::string& path = request.path;
  const auto query = http::parse_query(request.query);

  if (path == "/healthz") {
    if (method != "GET") return error_response(405, "method not allowed");
    return json_response(200, "{\"status\":\"ok\"}");
  }

  if (path == "/metrics") {
    if (method != "GET") return error_response(405, "method not allowed");
    monitor_.tick_once();
    http::Response response;
    response.status = 200;
    response.content_type = "text/plain; version=0.0.4; charset=utf-8";
    response.body = metrics_text(monitor_.snapshots());
    return response;
  }

  if (path == "/") {
    if (method != "GET") return error_response(405, "method not allowed");
    return json_response(200,
        "{\"name\":\"cpp-heartbeat-monitor\",\"endpoints\":["
        "\"GET /healthz\","
        "\"POST /api/checks?id=NAME&period_sec=60&grace_sec=10\","
        "\"GET /api/checks\",\"GET /api/checks/NAME\",\"GET|POST /ping/NAME\","
        "\"GET /metrics\"]}");
  }

  if (path == "/api/checks") {
    if (method == "GET") {
      monitor_.tick_once();
      return json_response(200, checks_json(monitor_.snapshots(), monitor_.now()));
    }
    if (method == "POST") {
      auto id_it = query.find("id");
      if (id_it == query.end() || id_it->second.empty()) {
        return error_response(400, "missing id");
      }
      std::int64_t period = 0;
      std::int64_t grace = 0;
      if (!parse_optional_integer(query, "period_sec", 60, period) ||
          !parse_optional_integer(query, "grace_sec", 10, grace)) {
        return error_response(400, "period_sec and grace_sec must be integers");
      }
      std::string error;
      const AddResult result = monitor_.add_check(id_it->second, period, grace, &error);
      if (result == AddResult::Invalid) return error_response(400, error);
      if (result == AddResult::Duplicate) return error_response(409, error);
      const auto created = monitor_.snapshot(id_it->second);
      return json_response(201, check_json(*created, monitor_.now()));
    }
    return error_response(405, "method not allowed");
  }

  const std::string checks_prefix = "/api/checks/";
  if (path.compare(0, checks_prefix.size(), checks_prefix) == 0) {
    if (method != "GET") return error_response(405, "method not allowed");
    const std::string id = path.substr(checks_prefix.size());
    if (id.empty()) return error_response(404, "not found");
    monitor_.tick_once();
    const auto check = monitor_.snapshot(id);
    if (!check) return error_response(404, "not found");
    return json_response(200, check_json(*check, monitor_.now()));
  }

  const std::string ping_prefix = "/ping/";
  if (path.compare(0, ping_prefix.size(), ping_prefix) == 0) {
    if (method != "GET" && method != "POST") return error_response(405, "method not allowed");
    const std::string id = path.substr(ping_prefix.size());
    if (id.empty() || !monitor_.ping(id)) return error_response(404, "not found");
    return json_response(200, "{\"status\":\"ok\"}");
  }

  return error_response(404, "not found");
}

}  // namespace heartbeat