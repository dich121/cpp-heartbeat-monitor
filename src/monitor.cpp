#include "heartbeat/monitor.hpp"

#include <cctype>
#include <string_view>
#include <utility>

namespace heartbeat {

namespace {

constexpr std::int64_t kMaxDurationSec = 366LL * 24 * 3600;

bool valid_id(std::string_view id) {
  if (id.empty() || id.size() > 64) return false;
  for (unsigned char c : id) {
    if (!(std::isalnum(c) || c == '_' || c == '-')) return false;
  }
  return true;
}

std::string message_for(AddResult result) {
  switch (result) {
    case AddResult::Duplicate: return "check already exists";
    case AddResult::Invalid: return "invalid id or period/grace";
    case AddResult::Ok: break;
  }
  return {};
}

}  // namespace

const char* to_string(CheckState state) {
  switch (state) {
    case CheckState::Waiting: return "waiting";
    case CheckState::Up: return "up";
    case CheckState::Down: return "down";
  }
  return "unknown";
}

Monitor::Monitor(ClockFn clock) : clock_(std::move(clock)) {}

Monitor::~Monitor() { stop(); }

void Monitor::start() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (started_) return;
  started_ = true;
  stopping_ = false;
  worker_ = std::thread([this] { run(); });
}

void Monitor::stop() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_) return;
    stopping_ = true;
    ++version_;
  }
  wakeup_.notify_all();
  if (worker_.joinable()) worker_.join();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    started_ = false;
    stopping_ = false;
  }
}

AddResult Monitor::add_check(const std::string& id, std::int64_t period_sec,
                             std::int64_t grace_sec, std::string* error) {
  if (!valid_id(id) || period_sec <= 0 || period_sec > kMaxDurationSec ||
      grace_sec < 0 || grace_sec > kMaxDurationSec) {
    if (error) *error = message_for(AddResult::Invalid);
    return AddResult::Invalid;
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (checks_.find(id) != checks_.end()) {
      if (error) *error = message_for(AddResult::Duplicate);
      return AddResult::Duplicate;
    }
    Check check;
    check.id = id;
    check.period_sec = period_sec;
    check.grace_sec = grace_sec;
    checks_.emplace(id, std::move(check));
    ++version_;
  }
  wakeup_.notify_all();
  return AddResult::Ok;
}

std::vector<std::string> Monitor::collect_due_locked(TimePoint now) {
  std::vector<std::string> timed_out;
  for (auto& entry : checks_) {
    Check& check = entry.second;
    if (check.state == CheckState::Up && check.deadline && now >= *check.deadline) {
      check.state = CheckState::Down;
      check.down_since = *check.deadline;
      check.deadline.reset();
      ++check.timeouts;
      timed_out.push_back(check.id);
    }
  }
  if (!timed_out.empty()) ++version_;
  return timed_out;
}

bool Monitor::ping(const std::string& id) {
  std::unique_lock<std::mutex> lock(mutex_);
  auto it = checks_.find(id);
  if (it == checks_.end()) return false;

  const TimePoint now = clock_();
  auto timed_out = collect_due_locked(now);
  TimeoutHandler handler;
  if (!timed_out.empty()) handler = timeout_handler_;
  Check& check = it->second;
  if (check.state == CheckState::Down) ++check.recoveries;
  check.state = CheckState::Up;
  check.last_ping = now;
  check.down_since.reset();
  check.deadline = now + std::chrono::seconds(check.period_sec + check.grace_sec);
  ++version_;
  lock.unlock();
  wakeup_.notify_all();
  if (handler) {
    for (const auto& timed_out_id : timed_out) {
      try { handler(timed_out_id); } catch (...) {}
    }
  }
  return true;
}

int Monitor::tick_once() {
  std::vector<std::string> timed_out;
  TimeoutHandler handler;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    timed_out = collect_due_locked(clock_());
    if (!timed_out.empty()) handler = timeout_handler_;
  }
  if (!timed_out.empty()) wakeup_.notify_all();
  if (handler) {
    for (const auto& timed_out_id : timed_out) {
      try { handler(timed_out_id); } catch (...) {}
    }
  }
  return static_cast<int>(timed_out.size());
}

void Monitor::set_timeout_handler(TimeoutHandler handler) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    timeout_handler_ = std::move(handler);
    ++version_;
  }
  wakeup_.notify_all();
}

std::optional<CheckSnapshot> Monitor::snapshot(const std::string& id) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = checks_.find(id);
  if (it == checks_.end()) return std::nullopt;
  const Check& check = it->second;
  return CheckSnapshot{check.id, check.period_sec, check.grace_sec, check.state,
                       check.last_ping, check.deadline, check.down_since,
                       check.timeouts, check.recoveries};
}

std::vector<CheckSnapshot> Monitor::snapshots() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<CheckSnapshot> result;
  result.reserve(checks_.size());
  for (const auto& entry : checks_) {
    const Check& check = entry.second;
    result.push_back(CheckSnapshot{check.id, check.period_sec, check.grace_sec, check.state,
                                   check.last_ping, check.deadline, check.down_since,
                                   check.timeouts, check.recoveries});
  }
  return result;
}

std::size_t Monitor::size() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return checks_.size();
}

void Monitor::run() {
  std::unique_lock<std::mutex> lock(mutex_);
  while (!stopping_) {
    const TimePoint now = clock_();
    auto timed_out = collect_due_locked(now);
    if (!timed_out.empty()) {
      TimeoutHandler handler = timeout_handler_;
      lock.unlock();
      if (handler) {
        for (const auto& timed_out_id : timed_out) {
          try { handler(timed_out_id); } catch (...) {}
        }
      }
      lock.lock();
      if (stopping_) break;
    }

    std::optional<TimePoint> next_deadline;
    for (const auto& entry : checks_) {
      const Check& check = entry.second;
      if (check.state == CheckState::Up && check.deadline &&
          (!next_deadline || *check.deadline < *next_deadline)) {
        next_deadline = check.deadline;
      }
    }

    const std::uint64_t seen_version = version_;
    if (next_deadline) {
      wakeup_.wait_until(lock, *next_deadline, [this, seen_version] {
        return stopping_ || version_ != seen_version;
      });
    } else {
      wakeup_.wait(lock, [this, seen_version] {
        return stopping_ || version_ != seen_version;
      });
    }
  }
}

}  // namespace heartbeat
