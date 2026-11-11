// Intra-frame data parallelism for the scanner's recognition functions.
//
// TaskPool runs `count` independent tasks on the calling thread plus any worker threads that
// entered worker_loop(). It never creates threads: inside a node the workers are Thread
// Service threads (LifecycleContext::start_thread(), design §6) whose body is worker_loop()
// with the thread's own stop request, and whose NodeThreadOptions::on_stop calls wake(). With
// no worker the caller runs every task itself, so the functions work unchanged in tests and
// tools. Several nodes may share one pool (the recognition nodes' "pool" parameter): their
// run() calls may overlap, and each worker helps whichever call has tasks left.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <vector>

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
  // Tasks run concurrently and in no particular order. Thread-safe: run() calls from several
  // threads proceed at the same time, the caller of each taking part in its own tasks, so a
  // call finishes even when no worker is left.
  void run(std::size_t count, const std::function<void(std::size_t)>& task);

  // A worker thread's body: takes part in run() calls until request_stop(); then returns.
  void worker_loop();
  // The same, but also returns once `stop_requested()` is true, checked when the worker is
  // idle and after each task (call wake() after it becomes true). Lets the workers of
  // several owners share a pool and stop one owner's workers only.
  void worker_loop(const std::function<bool()>& stop_requested);
  // Makes every worker_loop() return (after the task it is running, if any). Thread-safe.
  void request_stop();
  // Wakes idle workers to check their stop_requested(). Thread-safe, does not block.
  void wake();

  // Threads currently inside worker_loop().
  std::size_t workers() const noexcept { return workers_.load(std::memory_order_relaxed); }

 private:
  // One run() call, on its caller's stack while it is in jobs_.
  struct Job {
    const std::function<void(std::size_t)>* task = nullptr;
    std::size_t count = 0;
    std::atomic<std::size_t> next{0};
    std::atomic<std::size_t> done{0};
    std::size_t helpers = 0;  // workers inside drain() of this job; guarded by mutex_
  };

  // Takes and runs tasks of `job` until none is left, or until `stop` returns true.
  void drain(Job& job, const std::function<bool()>* stop);
  // The oldest job with tasks nobody has taken yet, or null. Called with mutex_ held.
  Job* pick() const;

  std::mutex mutex_;
  std::condition_variable wake_;
  std::condition_variable idle_;
  std::vector<Job*> jobs_;
  std::atomic<bool> stop_{false};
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
