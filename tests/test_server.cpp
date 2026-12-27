#include "heartbeat/api.hpp"
#include "heartbeat/http.hpp"
#include "heartbeat/monitor.hpp"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <memory>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace heartbeat;
using namespace std::chrono_literals;

namespace {

int connect_local(std::uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
  for (int attempt = 0; attempt < 50; ++attempt) {
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) return fd;
    std::this_thread::sleep_for(10ms);
  }
  ::close(fd);
  return -1;
}

std::string exchange(std::uint16_t port, const std::string& request) {
  const int fd = connect_local(port);
  if (fd < 0) return {};
  std::size_t sent = 0;
  while (sent < request.size()) {
    const ssize_t n = ::send(fd, request.data() + sent, request.size() - sent, 0);
    if (n <= 0) { ::close(fd); return {}; }
    sent += static_cast<std::size_t>(n);
  }
  ::shutdown(fd, SHUT_WR);
  std::string response;
  char buffer[8192];
  while (true) {
    const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
    if (n > 0) response.append(buffer, static_cast<std::size_t>(n));
    else break;
  }
  ::close(fd);
  return response;
}

std::size_t count_occurrences(const std::string& text, const std::string& needle) {
  std::size_t count = 0;
  for (std::size_t pos = text.find(needle); pos != std::string::npos;
       pos = text.find(needle, pos + needle.size())) {
    ++count;
  }
  return count;
}

class ServerIntegrationTest : public ::testing::Test {
 protected:
  void SetUp() override {
    monitor_ = std::make_unique<Monitor>([this] { return now_; });
    api_ = std::make_unique<Api>(*monitor_);
    server_ = std::make_unique<http::Server>("127.0.0.1", 0,
        [this](const http::Request& request) { return api_->handle(request); }, 5);
    server_->start();
    ASSERT_GT(server_->port(), 0);
  }

  void TearDown() override { server_->stop(); }

  TimePoint now_ = TimePoint{} + std::chrono::seconds(1000);
  std::unique_ptr<Monitor> monitor_;
  std::unique_ptr<Api> api_;
  std::unique_ptr<http::Server> server_;
};

TEST_F(ServerIntegrationTest, HealthzOverRealSocket) {
  const auto response = exchange(server_->port(),
      "GET /healthz HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
  ASSERT_FALSE(response.empty());
  EXPECT_NE(response.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
  EXPECT_NE(response.find("\r\nConnection: close\r\n"), std::string::npos);
  EXPECT_NE(response.find("\"status\":\"ok\""), std::string::npos);
}

TEST_F(ServerIntegrationTest, CheckLifecycleOverHttp) {
  const auto created = exchange(server_->port(),
      "POST /api/checks?id=e2e&period_sec=60&grace_sec=10 HTTP/1.1\r\nHost: test\r\n"
      "Connection: close\r\n\r\n");
  ASSERT_NE(created.find("HTTP/1.1 201 Created\r\n"), std::string::npos);
  ASSERT_NE(created.find("\"state\":\"waiting\""), std::string::npos);

  const auto ping = exchange(server_->port(),
      "POST /ping/e2e HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
  ASSERT_NE(ping.find("HTTP/1.1 200 OK\r\n"), std::string::npos);

  const auto fetched = exchange(server_->port(),
      "GET /api/checks/e2e HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
  EXPECT_NE(fetched.find("\"state\":\"up\""), std::string::npos);
  EXPECT_NE(fetched.find("\"deadline_in_sec\":70"), std::string::npos);
}

TEST_F(ServerIntegrationTest, PipelinedRequestsUseKeepAliveThenClose) {
  const std::string requests =
      "GET /healthz HTTP/1.1\r\nHost: test\r\n\r\n"
      "GET /healthz HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
  const auto response = exchange(server_->port(), requests);
  EXPECT_EQ(count_occurrences(response, "HTTP/1.1 200 OK\r\n"), 2u);
  EXPECT_NE(response.find("Connection: keep-alive\r\n"), std::string::npos);
  EXPECT_NE(response.find("Connection: close\r\n"), std::string::npos);
}

TEST_F(ServerIntegrationTest, MalformedRequestGetsBadRequest) {
  const auto response = exchange(server_->port(), "BROKEN\r\n\r\n");
  EXPECT_NE(response.find("HTTP/1.1 400 Bad Request\r\n"), std::string::npos);
  EXPECT_NE(response.find("\"error\":\"bad request\""), std::string::npos);
}

TEST_F(ServerIntegrationTest, HandlesMultipleConcurrentClients) {
  std::vector<std::thread> clients;
  for (int i = 0; i < 4; ++i) {
    clients.emplace_back([this] {
      for (int j = 0; j < 5; ++j) {
        const auto response = exchange(server_->port(),
            "GET /healthz HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
        EXPECT_NE(response.find("HTTP/1.1 200 OK"), std::string::npos);
      }
    });
  }
  for (auto& client : clients) client.join();
}

}  // namespace
