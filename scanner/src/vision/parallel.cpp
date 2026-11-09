#include "flowengine_scanner/parallel.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>

namespace fe::scanner {

void TaskPool::drain(const std::function<void(std::size_t)>& task, std::size_t count) {
  for (;;) {
    const std::size_t i = next_.fetch_add(1, std::memory_order_relaxed);
    if (i >= count) {
      return;
    }
    task(i);
    if (done_.fetch_add(1, std::memory_order_acq_rel) + 1 == count) {
      const std::scoped_lock lock(mutex_);
      idle_.notify_all();
    }
  }
}

void TaskPool::run(std::size_t count, const std::function<void(std::size_t)>& task) {
  if (count == 0) {
    return;
  }
  {
    const std::scoped_lock lock(mutex_);
    task_ = &task;
    count_ = count;
    next_.store(0, std::memory_order_relaxed);
    done_.store(0, std::memory_order_relaxed);
    ++generation_;
  }
  wake_.notify_all();
  drain(task, count);
  std::unique_lock lock(mutex_);
  // A worker that joined this job holds `task` until it leaves (active_ back to 0).
  idle_.wait(lock, [&] { return done_.load(std::memory_order_acquire) == count && active_ == 0; });
  task_ = nullptr;
  count_ = 0;
}

void TaskPool::worker_loop() {
  workers_.fetch_add(1, std::memory_order_relaxed);
  std::unique_lock lock(mutex_);
  std::uint64_t seen = generation_;
  for (;;) {
    wake_.wait(lock, [&] { return stop_ || generation_ != seen; });
    if (stop_) {
      break;
    }
    seen = generation_;
    if (task_ == nullptr) {
      continue;
    }
    const std::function<void(std::size_t)>* task = task_;
    const std::size_t count = count_;
    ++active_;
    lock.unlock();
    drain(*task, count);
    lock.lock();
    --active_;
    if (active_ == 0) {
      idle_.notify_all();
    }
  }
  workers_.fetch_sub(1, std::memory_order_relaxed);
}

void TaskPool::request_stop() {
  {
    const std::scoped_lock lock(mutex_);
    stop_ = true;
  }
  wake_.notify_all();
}

}  // namespace fe::scanner
