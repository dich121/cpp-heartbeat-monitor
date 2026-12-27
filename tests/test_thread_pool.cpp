#include "heartbeat/thread_pool.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace heartbeat;

namespace {

TEST(ThreadPoolTest, RunsTasksAndReturnsFutures) {
  ThreadPool pool(4);
  EXPECT_EQ(pool.worker_count(), 4u);
  std::vector<std::future<int>> futures;
  for (int i = 0; i < 200; ++i) {
    futures.push_back(pool.submit([i] { return i * i; }));
  }
  for (int i = 0; i < 200; ++i) {
    ASSERT_EQ(futures[static_cast<std::size_t>(i)].get(), i * i);
  }
}

TEST(ThreadPoolTest, PropagatesTaskExceptions) {
  ThreadPool pool(2);
  auto future = pool.submit([]() -> int { throw std::runtime_error("boom"); });
  EXPECT_THROW(future.get(), std::runtime_error);
}

TEST(ThreadPoolTest, RejectsZeroWorkers) {
  EXPECT_THROW(ThreadPool pool(0), std::invalid_argument);
}

TEST(ThreadPoolTest, ShutdownDrainsQueuedTasksThenRejectsNewTasks) {
  ThreadPool pool(1);
  std::promise<void> gate;
  std::promise<void> entered;
  auto gate_future = gate.get_future();
  auto entered_future = entered.get_future();
  auto blocked = pool.submit([&entered, f = std::move(gate_future)]() mutable {
    entered.set_value();
    f.wait();
    return 1;
  });
  entered_future.wait();
  auto queued = pool.submit([] { return 2; });
  EXPECT_EQ(pool.pending_tasks(), 1u);
  gate.set_value();
  pool.shutdown();
  EXPECT_EQ(blocked.get(), 1);
  EXPECT_EQ(queued.get(), 2);
  EXPECT_THROW(pool.submit([] { return 3; }), std::runtime_error);
  pool.shutdown();  // idempotent
}

TEST(ThreadPoolTest, RunsManyConcurrentTasks) {
  ThreadPool pool(4);
  std::atomic<int> counter{0};
  std::vector<std::future<void>> futures;
  for (int i = 0; i < 1000; ++i) {
    futures.push_back(pool.submit([&counter] { counter.fetch_add(1, std::memory_order_relaxed); }));
  }
  for (auto& future : futures) future.get();
  EXPECT_EQ(counter.load(), 1000);
}

}  // namespace