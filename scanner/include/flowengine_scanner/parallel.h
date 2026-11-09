// Intra-frame data parallelism for the scanner's recognition functions.
//
// TaskPool runs `count` independent tasks on the calling thread plus any worker threads that
// entered worker_loop(). It never creates threads: inside a node the workers are Thread
// Service threads (LifecycleContext::start_thread(), design §6) whose body is worker_loop()
// and whose NodeThreadOptions::on_stop calls request_stop(). With no worker the caller runs
// every task itself, so the functions work unchanged in tests and tools.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>

namespace fe::scanner {

class TaskPool {
 public:
  TaskPool() = default;
  TaskPool(const TaskPool&) = delete;
  TaskPool& operator=(const TaskPool&) = delete;
  TaskPool(TaskPool&&) = delete;
  TaskPool& operator=(TaskPool&&) = delete;
  ~TaskPool() = default;

  // Runs task(0) .. task(count - 1), each exactly once, and returns when all have finished.
  // Tasks run concurrently and in no particular order. One run() at a time per pool.
  void run(std::size_t count, const std::function<void(std::size_t)>& task);

  // A worker thread's body: takes part in every run() until request_stop(); then returns.
  void worker_loop();
  // Makes worker_loop() return (after the task it is running, if any). Thread-safe.
  void request_stop();

  // Threads currently inside worker_loop().
  std::size_t workers() const noexcept { return workers_.load(std::memory_order_relaxed); }

 private:
  // Takes and runs tasks of the current job until none is left.
  void drain(const std::function<void(std::size_t)>& task, std::size_t count);

  std::mutex mutex_;
  std::condition_variable wake_;
  std::condition_variable idle_;
  const std::function<void(std::size_t)>* task_ = nullptr;
  std::size_t count_ = 0;
  std::uint64_t generation_ = 0;
  std::size_t active_ = 0;
  bool stop_ = false;
  std::atomic<std::size_t> next_{0};
  std::atomic<std::size_t> done_{0};
  std::atomic<std::size_t> workers_{0};
};

// Runs task(i) for i < count on `pool`, or serially when `pool` is null.
inline void run_tasks(TaskPool* pool, std::size_t count,
                      const std::function<void(std::size_t)>& task) {
  if (pool != nullptr && count > 1) {
    pool->run(count, task);
    return;
  }
  for (std::size_t i = 0; i < count; ++i) {
    task(i);
  }
}

}  // namespace fe::scanner
