#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace heartbeat::http {

struct Request {
  std::string method;
  std::string target;
  std::string path;
  std::string query;
  std::string version;
  std::map<std::string, std::string> headers;  // header names are lower-case
  std::string body;
};

struct Response {
  int status = 200;
  std::string content_type = "application/json; charset=utf-8";
  std::string body;
};

enum class ParseStatus { Incomplete, Complete, Error };

struct ParseResult {
  ParseStatus status = ParseStatus::Incomplete;
  Request request;
  std::size_t consumed = 0;
};

// Parse one HTTP/1.0 or HTTP/1.1 request from the start of data.
ParseResult parse_request(std::string_view data, std::size_t max_header_bytes = 16384);
std::string make_response(const Response& response, bool keep_alive);
std::map<std::string, std::string> parse_query(std::string_view query);
std::string url_decode(std::string_view input);

using Handler = std::function<Response(const Request&)>;

// Single-threaded Linux epoll HTTP/1.1 server with keep-alive and graceful stop.
class Server {
 public:
  Server(std::string bind_address, std::uint16_t port, Handler handler,
         int idle_timeout_seconds = 60);
  ~Server();

  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  void start();
  void stop();
  std::uint16_t port() const { return port_; }

 private:
  struct Connection {
    int fd = -1;
    std::string input;
    std::string output;
    bool close_after_write = false;
    std::chrono::steady_clock::time_point last_active{};
  };

  void run();
  void accept_connections();
  void handle_connection(int fd, std::uint32_t events);
  bool process_requests(Connection& connection);
  bool flush_output(Connection& connection);
  void close_connection(int fd);
  void cleanup_idle(std::chrono::steady_clock::time_point now);

  static constexpr std::size_t kMaxInputBytes = 1U << 20;

  std::string bind_address_;
  std::uint16_t port_;
  Handler handler_;
  int idle_timeout_seconds_;
  int listen_fd_ = -1;
  int epoll_fd_ = -1;
  bool started_ = false;
  std::atomic<bool> stopping_{false};
  std::thread thread_;
  std::unordered_map<int, Connection> connections_;
};

}  // namespace heartbeat::http
