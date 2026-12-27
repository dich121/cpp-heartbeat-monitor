#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace heartbeat {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

enum class CheckState { Waiting, Up, Down };

const char* to_string(CheckState state);

struct CheckSnapshot {
  std::string id;
  std::int64_t period_sec = 0;
  std::int64_t grace_sec = 0;
  CheckState state = CheckState::Waiting;
  std::optional<TimePoint> last_ping;
  std::optional<TimePoint> deadline;
  std::optional<TimePoint> down_since;
  std::uint64_t timeouts = 0;
  std::uint64_t recoveries = 0;
};

enum class AddResult { Ok, Duplicate, Invalid };

// Thread-safe heartbeat registry with a background timeout worker.
class Monitor {
 public:
  using ClockFn = std::function<TimePoint()>;
  using TimeoutHandler = std::function<void(const std::string&)>;

  explicit Monitor(ClockFn clock = [] { return Clock::now(); });
  ~Monitor();

  Monitor(const Monitor&) = delete;
  Monitor& operator=(const Monitor&) = delete;

  // Start/stop the background timeout worker. Safe to call again after stop.
  void start();
  void stop();

  // A check starts in Waiting until its first ping. On success it becomes Up and
  // its deadline is last_ping + period + grace. A missed deadline becomes Down
  // exactly once; the next ping becomes an Up recovery.
  AddResult add_check(const std::string& id, std::int64_t period_sec,
                      std::int64_t grace_sec, std::string* error = nullptr);
  bool ping(const std::string& id);

  // Synchronously evaluate all deadlines at the current clock (mainly tests).
  int tick_once();

  // Optional hook, invoked synchronously AFTER the monitor lock is released for
  // each check that transitions Up -> Down. A slow or throwing handler never
  // blocks state changes.
  void set_timeout_handler(TimeoutHandler handler);

  std::optional<CheckSnapshot> snapshot(const std::string& id);
  std::vector<CheckSnapshot> snapshots();
  std::size_t size() const;
  TimePoint now() const { return clock_(); }

 private:
  struct Check {
    std::string id;
    std::int64_t period_sec = 0;
    std::int64_t grace_sec = 0;
    CheckState state = CheckState::Waiting;
    std::optional<TimePoint> last_ping;
    std::optional<TimePoint> deadline;
    std::optional<TimePoint> down_since;
    std::uint64_t timeouts = 0;
    std::uint64_t recoveries = 0;
  };

  std::vector<std::string> collect_due_locked(TimePoint now);
  void run();

  ClockFn clock_;
  mutable std::mutex mutex_;
  std::condition_variable wakeup_;
  std::map<std::string, Check> checks_;
  std::thread worker_;
  bool started_ = false;
  bool stopping_ = false;
  std::uint64_t version_ = 0;
  TimeoutHandler timeout_handler_;
};

}  // namespace heartbeat
