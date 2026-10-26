// Thread Service of one node instance (FR-NODE-023, see flowengine/node.h): starts the threads
// a node asks for, places them like its execution domain's workers, and stops and joins them
// at the end of their run or when the node is destroyed.
//
// Concurrency: NodeThreads::mutex_ guards the list of threads and the run state, and each
// ServiceThread has its own lock. Neither is held while joining, while calling on_stop or a
// thread body, or while calling into the graph instance; a graph instance may call metrics()
// with its own lock held (instance lock -> NodeThreads lock -> ServiceThread lock).
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/node.h"
#include "flowengine/status.h"

namespace fe::detail {

class Domain;
class InstanceCore;

// The state one Thread Service thread shares with its NodeThreads; ThreadContext calls it.
class ServiceThread {
 public:
  ServiceThread(std::string name, std::string instance_id, std::shared_ptr<Domain> domain,
                std::uint32_t index, bool run_scoped, std::function<void()> on_stop);

  // On the new thread: names it, applies the domain's placement, reports it to wait_placed(),
  // then runs `body` unless the placement failed under CpuFailurePolicy::Fail.
  void run(const std::function<void(ThreadContext&)>& body);
  // The placement outcome (the Fail policy's status), once run() applied it; the reasons of a
  // degraded placement in `reasons`.
  Status wait_placed(std::vector<std::string>& reasons);

  // Sets stop_requested(), wakes wait_for_stop() and calls on_stop, the first time only.
  void request_stop();
  bool stop_requested() const noexcept { return stop_.load(std::memory_order_acquire); }
  bool wait_for_stop(std::int64_t timeout_ns) const noexcept;
  // The body returned (or never ran): joining does not wait for node code.
  bool finished() const noexcept { return finished_.load(std::memory_order_acquire); }
  // Placed, not refused, body not returned: listed in NodeMetrics::threads.
  bool running() const;

  const std::string& name() const noexcept { return name_; }
  const std::string& instance_id() const noexcept { return instance_id_; }
  bool run_scoped() const noexcept { return run_scoped_; }
  NodeThreadMetrics metrics() const;

 private:
  const std::string name_;
  const std::string instance_id_;
  const std::shared_ptr<Domain> domain_;
  const std::uint32_t index_;
  const bool run_scoped_;
  const std::function<void()> on_stop_;

  std::atomic<bool> stop_{false};
  std::atomic<bool> finished_{false};
  mutable std::mutex mutex_;
  mutable std::condition_variable cv_;
  // Set by run() once the placement is applied, guarded by mutex_.
  bool placed_ = false;
  Status fatal_;
  CpuMetrics cpu_;
  // The domain's placement generation the thread applied (Domain::placement_generation()).
  std::uint64_t generation_ = 0;
};

class NodeThreads {
 public:
  // `instance` reports degraded placements (it outlives this object); `domain` is the node's
  // execution domain (its private one for a DedicatedThread node).
  NodeThreads(const InstanceCore* instance, std::string instance_id,
              std::shared_ptr<Domain> domain) noexcept;
  NodeThreads(const NodeThreads&) = delete;
  NodeThreads& operator=(const NodeThreads&) = delete;
  NodeThreads(NodeThreads&&) = delete;
  NodeThreads& operator=(NodeThreads&&) = delete;
  // Stops and joins what is left (stop_all()).
  ~NodeThreads();

  // LifecycleContext::start_thread().
  Status start(NodeThreadOptions options, std::function<void(ThreadContext&)> body);

  // Threads started between begin_run() and end_run() belong to the run.
  void begin_run();
  // The run is cancelled, failed or stopping without draining: asks its threads to stop,
  // without joining them; threads it starts from now on are asked at once.
  void request_run_stop();
  // After the nodes' stop(): asks the run's threads to stop and joins them.
  void end_run();
  // Before the node is destroyed: refuses new threads, asks every thread to stop and joins it.
  void stop_all() noexcept;

  // Fills NodeMetrics::threads and threads_started.
  void metrics(NodeMetrics& out) const;

 private:
  struct Entry {
    std::shared_ptr<ServiceThread> state;
    std::thread thread;
  };

  // Asks `entries` to stop and joins them (no lock held).
  static void stop_and_join(std::vector<Entry>& entries);
  // Moves the entries matching `pred` out of threads_.
  std::vector<Entry> take_locked(const std::function<bool(const ServiceThread&)>& pred);

  const InstanceCore* instance_;
  const std::string instance_id_;
  const std::shared_ptr<Domain> domain_;

  mutable std::mutex mutex_;
  std::vector<Entry> threads_;
  bool run_open_ = false;
  // request_run_stop() was called for the open run.
  bool run_stopping_ = false;
  bool closed_ = false;
  std::uint32_t next_index_ = 0;
  std::uint64_t started_ = 0;
};

}  // namespace fe::detail
