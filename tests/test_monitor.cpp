#include "heartbeat/monitor.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <string>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace heartbeat;
using namespace std::chrono_literals;

namespace {

TimePoint at(long long seconds) { return TimePoint{} + std::chrono::seconds(seconds); }

class MonitorTest : public ::testing::Test {
 protected:
  TimePoint now = at(1000);
  Monitor monitor{[this] { return now; }};
};

TEST_F(MonitorTest, AddCheckRejectsInvalidValues) {
  std::string error;
  EXPECT_EQ(monitor.add_check("backup", 60, 10, &error), AddResult::Ok);
  EXPECT_EQ(monitor.add_check("backup", 60, 10, &error), AddResult::Duplicate);
  EXPECT_FALSE(error.empty());
  EXPECT_EQ(monitor.add_check("bad id", 60, 0), AddResult::Invalid);
  EXPECT_EQ(monitor.add_check("", 60, 0), AddResult::Invalid);
  EXPECT_EQ(monitor.add_check("zero", 0, 0), AddResult::Invalid);
  EXPECT_EQ(monitor.add_check("negative", 60, -1), AddResult::Invalid);
  EXPECT_EQ(monitor.add_check(std::string(65, 'a'), 60, 0), AddResult::Invalid);
  EXPECT_EQ(monitor.size(), 1u);
}

TEST_F(MonitorTest, WaitingUntilFirstPing) {
  ASSERT_EQ(monitor.add_check("backup", 60, 10), AddResult::Ok);
  auto snapshot = monitor.snapshot("backup");
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->state, CheckState::Waiting);
  EXPECT_FALSE(snapshot->last_ping.has_value());
  EXPECT_FALSE(snapshot->deadline.has_value());
  now += 1000s;
  EXPECT_EQ(monitor.tick_once(), 0);
  EXPECT_EQ(monitor.snapshot("backup")->state, CheckState::Waiting);
}

TEST_F(MonitorTest, PingArmsDeadline) {
  ASSERT_EQ(monitor.add_check("backup", 5, 3), AddResult::Ok);
  ASSERT_TRUE(monitor.ping("backup"));
  auto snapshot = monitor.snapshot("backup");
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->state, CheckState::Up);
  ASSERT_TRUE(snapshot->last_ping.has_value());
  ASSERT_TRUE(snapshot->deadline.has_value());
  EXPECT_EQ(*snapshot->last_ping, now);
  EXPECT_EQ(*snapshot->deadline, now + 8s);
  EXPECT_EQ(snapshot->timeouts, 0u);
  EXPECT_EQ(snapshot->recoveries, 0u);
}

TEST_F(MonitorTest, DoesNotTimeoutBeforeDeadline) {
  ASSERT_EQ(monitor.add_check("backup", 5, 3), AddResult::Ok);
  monitor.ping("backup");
  now += 7s;
  EXPECT_EQ(monitor.tick_once(), 0);
  EXPECT_EQ(monitor.snapshot("backup")->state, CheckState::Up);
}

TEST_F(MonitorTest, TimesOutExactlyAtDeadline) {
  ASSERT_EQ(monitor.add_check("backup", 5, 3), AddResult::Ok);
  monitor.ping("backup");
  now += 8s;
  EXPECT_EQ(monitor.tick_once(), 1);
  auto snapshot = monitor.snapshot("backup");
  EXPECT_EQ(snapshot->state, CheckState::Down);
  ASSERT_TRUE(snapshot->down_since.has_value());
  EXPECT_EQ(*snapshot->down_since, now);
  EXPECT_FALSE(snapshot->deadline.has_value());
  EXPECT_EQ(snapshot->timeouts, 1u);
}

TEST_F(MonitorTest, RepeatedTickDoesNotDuplicateTimeout) {
  ASSERT_EQ(monitor.add_check("backup", 5, 3), AddResult::Ok);
  monitor.ping("backup");
  now += 8s;
  EXPECT_EQ(monitor.tick_once(), 1);
  now += 3600s;
  EXPECT_EQ(monitor.tick_once(), 0);
  EXPECT_EQ(monitor.snapshot("backup")->timeouts, 1u);
}

TEST_F(MonitorTest, RecoveryAfterTimeout) {
  ASSERT_EQ(monitor.add_check("backup", 5, 3), AddResult::Ok);
  monitor.ping("backup");
  now += 8s;
  ASSERT_EQ(monitor.tick_once(), 1);
  now += 2s;
  ASSERT_TRUE(monitor.ping("backup"));
  auto snapshot = monitor.snapshot("backup");
  EXPECT_EQ(snapshot->state, CheckState::Up);
  EXPECT_EQ(snapshot->recoveries, 1u);
  EXPECT_EQ(*snapshot->last_ping, now);
  EXPECT_EQ(*snapshot->deadline, now + 8s);
  EXPECT_FALSE(snapshot->down_since.has_value());
}

TEST_F(MonitorTest, LatePingCountsTimeoutAndRecovery) {
  ASSERT_EQ(monitor.add_check("backup", 5, 3), AddResult::Ok);
  monitor.ping("backup");
  now += 20s;
  ASSERT_TRUE(monitor.ping("backup"));
  auto snapshot = monitor.snapshot("backup");
  EXPECT_EQ(snapshot->timeouts, 1u);
  EXPECT_EQ(snapshot->recoveries, 1u);
  EXPECT_EQ(snapshot->state, CheckState::Up);
  EXPECT_EQ(*snapshot->deadline, now + 8s);
}

TEST_F(MonitorTest, PingResetsDeadline) {
  ASSERT_EQ(monitor.add_check("backup", 5, 3), AddResult::Ok);
  monitor.ping("backup");
  now += 4s;
  monitor.ping("backup");
  now = at(1000) + 8s;
  EXPECT_EQ(monitor.tick_once(), 0);
  now = at(1000) + 12s;
  EXPECT_EQ(monitor.tick_once(), 1);
}

TEST_F(MonitorTest, ChecksAreIndependent) {
  ASSERT_EQ(monitor.add_check("a", 5, 0), AddResult::Ok);
  ASSERT_EQ(monitor.add_check("b", 10, 0), AddResult::Ok);
  monitor.ping("a");
  monitor.ping("b");
  now += 5s;
  EXPECT_EQ(monitor.tick_once(), 1);
  EXPECT_EQ(monitor.snapshot("a")->state, CheckState::Down);
  EXPECT_EQ(monitor.snapshot("b")->state, CheckState::Up);
  now += 5s;
  EXPECT_EQ(monitor.tick_once(), 1);
  EXPECT_EQ(monitor.snapshot("a")->timeouts, 1u);
  EXPECT_EQ(monitor.snapshot("b")->timeouts, 1u);
}

TEST_F(MonitorTest, UnknownCheckOperationsAreRejected) {
  EXPECT_FALSE(monitor.ping("missing"));
  EXPECT_FALSE(monitor.snapshot("missing").has_value());
  EXPECT_TRUE(monitor.snapshots().empty());
}

TEST_F(MonitorTest, SnapshotsAreSortedById) {
  monitor.add_check("zeta", 60, 0);
  monitor.add_check("alpha", 60, 0);
  monitor.add_check("mid", 60, 0);
  const auto list = monitor.snapshots();
  ASSERT_EQ(list.size(), 3u);
  EXPECT_EQ(list[0].id, "alpha");
  EXPECT_EQ(list[1].id, "mid");
  EXPECT_EQ(list[2].id, "zeta");
}

TEST(MonitorThreadTest, BackgroundWorkerTimesOut) {
  Monitor monitor;
  monitor.start();
  ASSERT_EQ(monitor.add_check("short", 1, 0), AddResult::Ok);
  ASSERT_TRUE(monitor.ping("short"));

  CheckState state = CheckState::Up;
  for (int i = 0; i < 100 && state != CheckState::Down; ++i) {
    std::this_thread::sleep_for(50ms);
    state = monitor.snapshot("short")->state;
  }
  EXPECT_EQ(state, CheckState::Down);
  monitor.stop();
}

TEST(MonitorThreadTest, ConcurrentPingsAreThreadSafe) {
  Monitor monitor;
  ASSERT_EQ(monitor.add_check("busy", 3600, 0), AddResult::Ok);
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&monitor] {
      for (int i = 0; i < 2000; ++i) ASSERT_TRUE(monitor.ping("busy"));
    });
  }
  for (auto& thread : threads) thread.join();
  EXPECT_EQ(monitor.snapshot("busy")->state, CheckState::Up);
  EXPECT_EQ(monitor.snapshot("busy")->timeouts, 0u);
}

TEST(MonitorThreadTest, StopIsIdempotent) {
  Monitor monitor;
  monitor.start();
  monitor.stop();
  monitor.stop();
  SUCCEED();
}


TEST_F(MonitorTest, TimeoutHandlerReceivesIdAfterLockIsReleased) {
  ASSERT_EQ(monitor.add_check("backup", 5, 2), AddResult::Ok);
  ASSERT_TRUE(monitor.ping("backup"));
  std::vector<std::string> seen;
  monitor.set_timeout_handler([&](const std::string& id) {
    seen.push_back(id);
    auto snapshot = monitor.snapshot(id);  // would deadlock if callback held the monitor lock
    EXPECT_TRUE(snapshot.has_value());
    if (snapshot) {
      EXPECT_EQ(snapshot->state, CheckState::Down);
    }
  });
  now += 7s;
  EXPECT_EQ(monitor.tick_once(), 1);
  ASSERT_EQ(seen.size(), 1u);
  EXPECT_EQ(seen[0], "backup");
  EXPECT_EQ(monitor.tick_once(), 0);
  EXPECT_EQ(seen.size(), 1u);
}

TEST_F(MonitorTest, LatePingNotifiesTimeoutBeforeRecovery) {
  ASSERT_EQ(monitor.add_check("backup", 5, 2), AddResult::Ok);
  ASSERT_TRUE(monitor.ping("backup"));
  std::vector<std::string> seen;
  monitor.set_timeout_handler([&](const std::string& id) { seen.push_back(id); });
  now += 7s;
  ASSERT_TRUE(monitor.ping("backup"));
  ASSERT_EQ(seen.size(), 1u);
  EXPECT_EQ(seen[0], "backup");
  const auto snapshot = monitor.snapshot("backup");
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->state, CheckState::Up);
  EXPECT_EQ(snapshot->timeouts, 1u);
  EXPECT_EQ(snapshot->recoveries, 1u);
}

TEST_F(MonitorTest, ThrowingTimeoutHandlerDoesNotBlockStateChanges) {
  ASSERT_EQ(monitor.add_check("backup", 5, 0), AddResult::Ok);
  monitor.ping("backup");
  monitor.set_timeout_handler([](const std::string&) { throw std::runtime_error("log failed"); });
  now += 5s;
  EXPECT_EQ(monitor.tick_once(), 1);
  EXPECT_EQ(monitor.snapshot("backup")->state, CheckState::Down);
}

TEST_F(MonitorTest, TickWithoutHandlerStillTimesOut) {
  ASSERT_EQ(monitor.add_check("backup", 1, 0), AddResult::Ok);
  monitor.ping("backup");
  now += 1s;
  EXPECT_EQ(monitor.tick_once(), 1);
  EXPECT_EQ(monitor.snapshot("backup")->state, CheckState::Down);
}

}  // namespace