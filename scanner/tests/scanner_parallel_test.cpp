// TaskPool (flowengine_scanner/parallel.h): run() from several threads at once on one pool,
// workers that stop on their own request while others go on, and a stop during run().
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include "doctest/doctest.h"
#include "flowengine_scanner/parallel.h"

namespace {

using fe::scanner::TaskPool;

// A worker thread with a stop request of its own, as a Thread Service thread has.
class Worker {
 public:
  explicit Worker(TaskPool& pool)
      : pool_(&pool), thread_([this] { pool_->worker_loop([this] { return stop_.load(); }); }) {}
  Worker(const Worker&) = delete;
  Worker& operator=(const Worker&) = delete;
  Worker(Worker&&) = delete;
  Worker& operator=(Worker&&) = delete;
  ~Worker() { stop(); }

  // Asks this worker only to stop, as the engine does before it calls on_stop.
  void request_stop() {
    stop_.store(true);
    pool_->wake();
  }
  void join() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }
  void stop() {
    request_stop();
    join();
  }

 private:
  TaskPool* pool_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

// Runs `jobs` calls of `count` tasks on `pool` and checks that each task ran exactly once.
void run_jobs(TaskPool& pool, int jobs, std::size_t count) {
  for (int j = 0; j < jobs; ++j) {
    std::vector<std::atomic<int>> hits(count);
    pool.run(count, [&](std::size_t i) { hits[i].fetch_add(1, std::memory_order_relaxed); });
    for (std::size_t i = 0; i < count; ++i) {
      REQUIRE(hits[i].load(std::memory_order_relaxed) == 1);
    }
  }
}

}  // namespace

TEST_CASE("run() from two threads on one pool runs every task of each call exactly once") {
  constexpr int kJobs = 2000;
  TaskPool pool;
  std::vector<std::unique_ptr<Worker>> workers;
  for (int i = 0; i < 3; ++i) {
    workers.push_back(std::make_unique<Worker>(pool));
  }
  // Different task counts so that the two callers' calls overlap in every combination.
  std::thread a([&pool] { run_jobs(pool, kJobs, 7); });
  std::thread b([&pool] { run_jobs(pool, kJobs, 64); });
  run_jobs(pool, kJobs / 4, 3);
  a.join();
  b.join();
  workers.clear();
  CHECK(pool.workers() == 0);
}

TEST_CASE("a call's results are complete when run() returns, whoever ran the tasks") {
  TaskPool pool;
  const Worker w1(pool);
  const Worker w2(pool);
  for (int j = 0; j < 500; ++j) {
    std::vector<std::uint64_t> out(256, 0);  // plain writes, published by run()'s return
    std::thread other([&pool] { run_jobs(pool, 1, 32); });
    pool.run(out.size(), [&out](std::size_t i) { out[i] = (i * 2654435761U) ^ 0x5bd1e995U; });
    other.join();
    for (std::size_t i = 0; i < out.size(); ++i) {
      REQUIRE(out[i] == ((i * 2654435761U) ^ 0x5bd1e995U));
    }
  }
}

TEST_CASE("a worker stopping on its own request leaves the pool to the others") {
  TaskPool pool;
  auto first = std::make_unique<Worker>(pool);
  const Worker second(pool);
  std::atomic<bool> done{false};
  std::thread caller([&] {
    run_jobs(pool, 3000, 16);
    done.store(true);
  });
  // Stop one worker in the middle of the calls; the caller and the other worker go on.
  while (pool.workers() < 2) {
    std::this_thread::yield();
  }
  first->stop();
  CHECK(pool.workers() == 1);
  caller.join();
  CHECK(done.load());
  first.reset();
}

TEST_CASE("run() finishes when every worker stops in the middle of it") {
  TaskPool pool;
  auto w1 = std::make_unique<Worker>(pool);
  auto w2 = std::make_unique<Worker>(pool);
  while (pool.workers() < 2) {
    std::this_thread::yield();
  }
  // Every task blocks until released, so the caller and both workers each hold one.
  std::atomic<int> started{0};
  std::atomic<bool> release{false};
  std::vector<std::atomic<int>> hits(64);
  std::thread caller([&] {
    pool.run(hits.size(), [&](std::size_t i) {
      started.fetch_add(1);
      while (!release.load()) {
        std::this_thread::yield();
      }
      hits[i].fetch_add(1);
    });
  });
  while (started.load() < 3) {
    std::this_thread::yield();
  }
  // Both workers are asked to stop in the middle of their task; they leave after it, and the
  // caller runs the remaining tasks alone.
  w1->request_stop();
  w2->request_stop();
  CHECK(pool.workers() == 2);
  release.store(true);
  w1->join();
  w2->join();
  caller.join();
  CHECK(pool.workers() == 0);
  for (const std::atomic<int>& h : hits) {
    CHECK(h.load() == 1);
  }
  // With no worker left, the caller runs every task itself.
  run_jobs(pool, 10, 8);
}

TEST_CASE("request_stop() ends every worker; run() still works afterwards") {
  TaskPool pool;
  std::vector<std::thread> threads;
  for (int i = 0; i < 3; ++i) {
    threads.emplace_back([&pool] { pool.worker_loop(); });
  }
  std::thread caller([&pool] { run_jobs(pool, 500, 9); });
  run_jobs(pool, 500, 5);
  caller.join();
  pool.request_stop();
  for (std::thread& t : threads) {
    t.join();
  }
  CHECK(pool.workers() == 0);
  run_jobs(pool, 10, 4);
}
