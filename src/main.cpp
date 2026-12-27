#include "heartbeat/api.hpp"
#include "heartbeat/http.hpp"
#include "heartbeat/monitor.hpp"
#include "heartbeat/thread_pool.hpp"

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

volatile std::sig_atomic_t stop_requested = 0;

void request_stop(int) { stop_requested = 1; }

void usage(const char* program) {
  std::cout << "Usage: " << program
            << " [--bind 127.0.0.1] [--port 8080] [--idle-timeout 60]\n"
               "\n"
               "Examples:\n"
               "  curl -X POST 'http://127.0.0.1:8080/api/checks?id=backup&period_sec=60&grace_sec=10'\n"
               "  curl -X POST http://127.0.0.1:8080/ping/backup\n"
               "  curl http://127.0.0.1:8080/api/checks/backup\n";
}

}  // namespace

int main(int argc, char** argv) {
  std::string bind_address = "127.0.0.1";
  std::uint16_t port = 8080;
  int idle_timeout = 60;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") { usage(argv[0]); return 0; }
    const bool has_next = i + 1 < argc;
    if (arg == "--bind" && has_next) {
      bind_address = argv[++i];
    } else if (arg == "--port" && has_next) {
      port = static_cast<std::uint16_t>(std::stoi(argv[++i]));
    } else if (arg == "--idle-timeout" && has_next) {
      idle_timeout = std::stoi(argv[++i]);
    } else {
      std::cerr << "unknown or incomplete argument: " << arg << '\n';
      usage(argv[0]);
      return 2;
    }
  }

  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);
  std::signal(SIGPIPE, SIG_IGN);

  try {
    heartbeat::ThreadPool timeout_pool(4);
    heartbeat::Monitor monitor;
    monitor.set_timeout_handler([&timeout_pool](const std::string& id) {
      try {
        timeout_pool.submit([id] { std::cout << "[timeout] " << id << std::endl; });
      } catch (const std::exception&) {
        // The pool is shutting down; state changes have already been committed.
      }
    });
    monitor.start();

    heartbeat::Api api(monitor);
    heartbeat::http::Server server(
        bind_address, port,
        [&api](const heartbeat::http::Request& request) { return api.handle(request); },
        idle_timeout);
    server.start();

    std::cout << "cpp-heartbeat-monitor listening on http://" << bind_address << ':'
              << server.port() << " (Ctrl+C to stop)" << std::endl;

    while (!stop_requested) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    server.stop();
    monitor.stop();
    timeout_pool.shutdown();
    std::cout << "stopped" << std::endl;
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "fatal: " << error.what() << '\n';
    return 1;
  }
}
