#include "flowengine_scanner/parallel.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <functional>
#include <mutex>

namespace fe::scanner {

void TaskPool::drain(Job& job, const std::function<bool()>* stop) {
  for (;;) {
    if (stop_.load(std::memory_order_relaxed) || (stop != nullptr && (*stop)())) {
      return;
    }
    const std::size_t i = job.next.fetch_add(1, std::memory_order_relaxed);
    if (i >= job.count) {
      return;
    }
    (*job.task)(i);
    if (job.done.fetch_add(1, std::memory_order_acq_rel) + 1 == job.count) {
      const std::scoped_lock lock(mutex_);
      idle_.notify_all();
    }
  }
}

TaskPool::Job* TaskPool::pick() const {
  for (Job* job : jobs_) {
    if (job->next.load(std::memory_order_relaxed) < job->count) {
      return job;
    }
  }
  return nullptr;
}

void TaskPool::run(std::size_t count, const std::function<void(std::size_t)>& task) {
  if (count == 0) {
    return;
  }
  Job job;
  job.task = &task;
  job.count = count;
  {
    const std::scoped_lock lock(mutex_);
    jobs_.push_back(&job);
  }
  wake_.notify_all();
  // The caller takes no stop request: it alone guarantees that the call finishes.
  for (;;) {
    const std::size_t i = job.next.fetch_add(1, std::memory_order_relaxed);
    if (i >= count) {
      break;
    }
    task(i);
    job.done.fetch_add(1, std::memory_order_acq_rel);
  }
  std::unique_lock lock(mutex_);
  // A worker that joined this job holds `job` and `task` until it leaves (helpers back to 0).
  idle_.wait(lock,
             [&] { return job.done.load(std::memory_order_acquire) == count && job.helpers == 0; });
  jobs_.erase(std::find(jobs_.begin(), jobs_.end(), &job));
}

void TaskPool::worker_loop() {
  worker_loop(nullptr);
}

void TaskPool::worker_loop(const std::function<bool()>& stop_requested) {
  const std::function<bool()>* stop = stop_requested ? &stop_requested : nullptr;
  const auto stopping = [&] {
    return stop_.load(std::memory_order_relaxed) || (stop != nullptr && (*stop)());
  };
  workers_.fetch_add(1, std::memory_order_relaxed);
  std::unique_lock lock(mutex_);
  for (;;) {
    Job* job = nullptr;
    wake_.wait(lock, [&] {
      if (stopping()) {
        return true;
      }
      job = pick();
      return job != nullptr;
    });
    if (job == nullptr) {
      break;  // stopping
    }
    ++job->helpers;
    lock.unlock();
    drain(*job, stop);
    lock.lock();
    if (--job->helpers == 0) {
      idle_.notify_all();
    }
  }
  workers_.fetch_sub(1, std::memory_order_relaxed);
}

void TaskPool::request_stop() {
  stop_.store(true, std::memory_order_relaxed);
  wake();
}

void TaskPool::wake() {
  // Taking the mutex orders the waker's stop flag before a worker's next predicate check.
  const std::scoped_lock lock(mutex_);
  wake_.notify_all();
}

}  // namespace fe::scanner
