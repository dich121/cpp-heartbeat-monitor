#include "heartbeat/http.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>

namespace heartbeat::http {

namespace {

std::string_view trim(std::string_view value) {
  std::size_t begin = 0;
  while (begin < value.size() && (value[begin] == ' ' || value[begin] == '\t')) ++begin;
  std::size_t end = value.size();
  while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t')) --end;
  return value.substr(begin, end - begin);
}

std::string lower(std::string_view value) {
  std::string result(value);
  std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return result;
}

int hex_value(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool valid_method(std::string_view method) {
  if (method.empty()) return false;
  for (unsigned char c : method) {
    if (!std::isalpha(c)) return false;
  }
  return true;
}

const char* reason_phrase(int status) {
  switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    default: return "Unknown";
  }
}

bool should_keep_alive(const Request& request) {
  auto it = request.headers.find("connection");
  const std::string connection = it == request.headers.end() ? "" : lower(it->second);
  if (request.version == "HTTP/1.0") return connection.find("keep-alive") != std::string::npos;
  return connection.find("close") == std::string::npos;
}

}  // namespace

ParseResult parse_request(std::string_view data, std::size_t max_header_bytes) {
  ParseResult result;
  const std::size_t header_end = data.find("\r\n\r\n");
  if (header_end == std::string_view::npos) {
    if (data.size() > max_header_bytes) result.status = ParseStatus::Error;
    return result;
  }
  if (header_end + 4 > max_header_bytes) {
    result.status = ParseStatus::Error;
    return result;
  }

  const std::string_view head = data.substr(0, header_end);
  const std::size_t line_end = head.find("\r\n");
  const std::string_view request_line =
      line_end == std::string_view::npos ? head : head.substr(0, line_end);

  const std::size_t first_space = request_line.find(' ');
  const std::size_t second_space =
      first_space == std::string_view::npos ? std::string_view::npos : request_line.find(' ', first_space + 1);
  if (first_space == std::string_view::npos || second_space == std::string_view::npos ||
      request_line.find(' ', second_space + 1) != std::string_view::npos) {
    result.status = ParseStatus::Error;
    return result;
  }

  Request request;
  request.method = std::string(request_line.substr(0, first_space));
  request.target = std::string(request_line.substr(first_space + 1, second_space - first_space - 1));
  request.version = std::string(request_line.substr(second_space + 1));
  if (!valid_method(request.method) || request.target.empty() || request.target[0] != '/' ||
      (request.version != "HTTP/1.1" && request.version != "HTTP/1.0")) {
    result.status = ParseStatus::Error;
    return result;
  }

  const std::size_t question = request.target.find('?');
  if (question == std::string::npos) {
    request.path = request.target;
  } else {
    request.path = request.target.substr(0, question);
    request.query = request.target.substr(question + 1);
  }

  if (line_end != std::string_view::npos) {
    std::size_t cursor = line_end + 2;
    while (cursor < head.size()) {
      const std::size_t end = head.find("\r\n", cursor);
      const std::string_view line = end == std::string_view::npos
                                            ? head.substr(cursor)
                                            : head.substr(cursor, end - cursor);
      const std::size_t colon = line.find(':');
      if (colon == std::string_view::npos) {
        result.status = ParseStatus::Error;
        return result;
      }
      std::string name = lower(trim(line.substr(0, colon)));
      if (name.empty()) {
        result.status = ParseStatus::Error;
        return result;
      }
      request.headers[name] = std::string(trim(line.substr(colon + 1)));
      if (end == std::string_view::npos) break;
      cursor = end + 2;
    }
  }

  if (request.headers.find("transfer-encoding") != request.headers.end()) {
    result.status = ParseStatus::Error;
    return result;
  }

  std::size_t content_length = 0;
  auto content_length_it = request.headers.find("content-length");
  if (content_length_it != request.headers.end()) {
    const std::string& value = content_length_it->second;
    if (value.empty() || !std::all_of(value.begin(), value.end(), [](unsigned char c) {
          return std::isdigit(c) != 0;
        })) {
      result.status = ParseStatus::Error;
      return result;
    }
    try {
      content_length = static_cast<std::size_t>(std::stoull(value));
    } catch (...) {
      result.status = ParseStatus::Error;
      return result;
    }
    if (content_length > (4U << 20)) {
      result.status = ParseStatus::Error;
      return result;
    }
  }

  const std::size_t total = header_end + 4 + content_length;
  if (data.size() < total) return result;

  request.body = std::string(data.substr(header_end + 4, content_length));
  result.status = ParseStatus::Complete;
  result.request = std::move(request);
  result.consumed = total;
  return result;
}

std::string url_decode(std::string_view input) {
  std::string result;
  result.reserve(input.size());
  for (std::size_t i = 0; i < input.size(); ++i) {
    if (input[i] == '+') {
      result.push_back(' ');
    } else if (input[i] == '%' && i + 2 < input.size()) {
      const int hi = hex_value(input[i + 1]);
      const int lo = hex_value(input[i + 2]);
      if (hi >= 0 && lo >= 0) {
        result.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
      } else {
        result.push_back(input[i]);
      }
    } else {
      result.push_back(input[i]);
    }
  }
  return result;
}

std::map<std::string, std::string> parse_query(std::string_view query) {
  if (!query.empty() && query.front() == '?') query.remove_prefix(1);
  std::map<std::string, std::string> result;
  std::size_t cursor = 0;
  while (cursor <= query.size()) {
    const std::size_t amp = query.find('&', cursor);
    const std::string_view pair = amp == std::string_view::npos
                                      ? query.substr(cursor)
                                      : query.substr(cursor, amp - cursor);
    if (!pair.empty()) {
      const std::size_t equal = pair.find('=');
      if (equal == std::string_view::npos) {
        result[url_decode(pair)] = "";
      } else {
        result[url_decode(pair.substr(0, equal))] = url_decode(pair.substr(equal + 1));
      }
    }
    if (amp == std::string_view::npos) break;
    cursor = amp + 1;
  }
  return result;
}

std::string make_response(const Response& response, bool keep_alive) {
  std::ostringstream stream;
  stream << "HTTP/1.1 " << response.status << ' ' << reason_phrase(response.status) << "\r\n";
  stream << "Content-Type: " << response.content_type << "\r\n";
  stream << "Content-Length: " << response.body.size() << "\r\n";
  stream << "Connection: " << (keep_alive ? "keep-alive" : "close") << "\r\n";
  stream << "Cache-Control: no-store\r\n\r\n";
  stream << response.body;
  return stream.str();
}

Server::Server(std::string bind_address, std::uint16_t port, Handler handler,
               int idle_timeout_seconds)
    : bind_address_(std::move(bind_address)),
      port_(port),
      handler_(std::move(handler)),
      idle_timeout_seconds_(idle_timeout_seconds) {}

Server::~Server() { stop(); }

void Server::start() {
  if (started_) return;
  listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (listen_fd_ < 0) throw std::runtime_error(std::string("socket: ") + std::strerror(errno));

  int reuse = 1;
  ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port_);
  if (::inet_pton(AF_INET, bind_address_.c_str(), &address.sin_addr) != 1) {
    ::close(listen_fd_);
    listen_fd_ = -1;
    throw std::runtime_error("invalid bind address: " + bind_address_);
  }
  if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0 ||
      ::listen(listen_fd_, 128) < 0) {
    const std::string error = std::strerror(errno);
    ::close(listen_fd_);
    listen_fd_ = -1;
    throw std::runtime_error("bind/listen: " + error);
  }

  socklen_t length = sizeof(address);
  if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&address), &length) == 0) {
    port_ = ntohs(address.sin_port);
  }

  epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
  if (epoll_fd_ < 0) throw std::runtime_error(std::string("epoll_create1: ") + std::strerror(errno));
  epoll_event event{};
  event.events = EPOLLIN;
  event.data.fd = listen_fd_;
  if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, listen_fd_, &event) < 0) {
    throw std::runtime_error(std::string("epoll_ctl: ") + std::strerror(errno));
  }

  stopping_.store(false);
  started_ = true;
  thread_ = std::thread([this] { run(); });
}

void Server::stop() {
  if (!started_) return;
  stopping_.store(true);
  if (thread_.joinable()) thread_.join();
  for (auto& entry : connections_) ::close(entry.first);
  connections_.clear();
  if (listen_fd_ >= 0) { ::close(listen_fd_); listen_fd_ = -1; }
  if (epoll_fd_ >= 0) { ::close(epoll_fd_); epoll_fd_ = -1; }
  started_ = false;
}

void Server::run() {
  std::vector<epoll_event> events(256);
  auto last_sweep = std::chrono::steady_clock::now();
  while (!stopping_.load()) {
    const int ready = ::epoll_wait(epoll_fd_, events.data(), static_cast<int>(events.size()), 200);
    if (ready < 0) {
      if (errno == EINTR) continue;
      break;
    }
    for (int i = 0; i < ready; ++i) {
      const int fd = events[i].data.fd;
      if (fd == listen_fd_) {
        accept_connections();
      } else {
        handle_connection(fd, events[i].events);
      }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - last_sweep >= std::chrono::seconds(1)) {
      cleanup_idle(now);
      last_sweep = now;
    }
  }
}

void Server::accept_connections() {
  while (true) {
    const int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR) continue;
      break;
    }
    epoll_event event{};
    event.events = EPOLLIN | EPOLLRDHUP;
    event.data.fd = fd;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &event) < 0) {
      ::close(fd);
      continue;
    }
    Connection connection;
    connection.fd = fd;
    connection.last_active = std::chrono::steady_clock::now();
    connections_.emplace(fd, std::move(connection));
  }
}

void Server::handle_connection(int fd, std::uint32_t events) {
  auto it = connections_.find(fd);
  if (it == connections_.end()) return;
  if (events & EPOLLERR) {
    close_connection(fd);
    return;
  }

  bool peer_closed = false;
  bool too_large = false;
  char buffer[8192];
  while (true) {
    const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
    if (n > 0) {
      it->second.input.append(buffer, static_cast<std::size_t>(n));
      it->second.last_active = std::chrono::steady_clock::now();
      if (it->second.input.size() > kMaxInputBytes) {
        too_large = true;
        break;
      }
    } else if (n == 0) {
      peer_closed = true;
      break;
    } else if (errno == EINTR) {
      continue;
    } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
      break;
    } else {
      close_connection(fd);
      return;
    }
  }

  if (too_large) {
    Response response;
    response.status = 413;
    response.body = "{\"error\":\"request too large\"}";
    it->second.output += make_response(response, false);
    it->second.close_after_write = true;
  } else if (!process_requests(it->second)) {
    close_connection(fd);
    return;
  }

  if (!flush_output(it->second)) {
    close_connection(fd);
    return;
  }
  if (it->second.close_after_write || peer_closed) {
    close_connection(fd);
  }
}

bool Server::process_requests(Connection& connection) {
  while (true) {
    ParseResult parsed = parse_request(connection.input);
    if (parsed.status == ParseStatus::Incomplete) return true;
    if (parsed.status == ParseStatus::Error) {
      Response response;
      response.status = 400;
      response.body = "{\"error\":\"bad request\"}";
      connection.output += make_response(response, false);
      connection.close_after_write = true;
      return true;
    }

    Response response;
    try {
      response = handler_(parsed.request);
    } catch (const std::exception&) {
      response.status = 500;
      response.body = "{\"error\":\"internal server error\"}";
    } catch (...) {
      response.status = 500;
      response.body = "{\"error\":\"internal server error\"}";
    }

    const bool keep_alive = should_keep_alive(parsed.request);
    connection.output += make_response(response, keep_alive);
    connection.input.erase(0, parsed.consumed);
    if (!keep_alive) {
      connection.close_after_write = true;
      return true;
    }
    if (connection.input.empty()) return true;
  }
}

bool Server::flush_output(Connection& connection) {
  std::size_t offset = 0;
  while (offset < connection.output.size()) {
    const ssize_t n = ::send(connection.fd, connection.output.data() + offset,
                             connection.output.size() - offset, MSG_NOSIGNAL);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      pollfd descriptor{connection.fd, POLLOUT, 0};
      const int ready = ::poll(&descriptor, 1, 5000);
      if (ready < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      if (ready == 0) return false;
    } else {
      return false;
    }
  }
  connection.output.clear();
  return true;
}

void Server::close_connection(int fd) {
  if (epoll_fd_ >= 0) ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
  ::close(fd);
  connections_.erase(fd);
}

void Server::cleanup_idle(std::chrono::steady_clock::time_point now) {
  if (idle_timeout_seconds_ <= 0) return;
  for (auto it = connections_.begin(); it != connections_.end();) {
    if (now - it->second.last_active >= std::chrono::seconds(idle_timeout_seconds_)) {
      const int fd = it->first;
      if (epoll_fd_ >= 0) ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
      ::close(fd);
      it = connections_.erase(it);
    } else {
      ++it;
    }
  }
}

}  // namespace heartbeat::http
