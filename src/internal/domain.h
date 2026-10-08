// Execution domain: persistent workers with their own ready queue (FR-EXEC-001..003).
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "flowengine/engine.h"

namespace fe::detail {

class ActivationState;

// One queued activation.
struct ReadyItem {
  std::shared_ptr<ActivationState> state;
  // Fairness key: (owner, node) identifies a node instance across graph instances.
  const void* owner = nullptr;
  std::size_t node = 0;
  std::int32_t priority = 0;
  std::int64_t enqueued_ns = 0;
};

// Workers pick the highest pending priority and serve node instances round-robin within
// it (FR-SCHED-004). Lock order: a graph instance's scheduling lock may be held while
// calling enqueue()/purge(); the domain lock is never held while calling into an instance.
class Domain {
 public:
  Domain(ExecutionDomainOptions options, bool dedicated);
  Domain(const Domain&) = delete;
  Domain& operator=(const Domain&) = delete;
  Domain(Domain&&) = delete;
  Domain& operator=(Domain&&) = delete;
  // Stops the workers (see stop()).
  ~Domain();

  void start();
  // Lets the workers drain the ready queue, then joins them. Further enqueue() calls fail.
  void stop() noexcept;

  // False once the domain is stopping; the caller keeps ownership of the activation.
  bool enqueue(ReadyItem& item);
  // Removes and returns the queued activations of `owner`.
  std::vector<ReadyItem> purge(const void* owner);

  const ExecutionDomainOptions& options() const noexcept { return options_; }
  // Per-node cap for Reentrant/KeySerial nodes.
  std::uint32_t max_inflight_per_node() const noexcept;
  DomainMetrics metrics() const;

 private:
  struct NodeQueue {
    const void* owner = nullptr;
    std::size_t node = 0;
    std::int32_t priority = 0;
    std::deque<ReadyItem> items;
  };

  void run_worker() noexcept;
  bool pop_locked(ReadyItem& out);

  ExecutionDomainOptions options_;
  bool dedicated_;
  std::int64_t created_ns_;

  mutable std::mutex mutex_;
  std::condition_variable ready_;
  // Rotating FIFO of node queues (round-robin, see pop_locked()).
  std::list<NodeQueue> queues_;
  std::size_t queued_ = 0;
  bool stopping_ = false;
  std::vector<std::thread> workers_;

  // Metrics, guarded by mutex_.
  std::uint32_t running_ = 0;
  std::uint64_t activations_ = 0;
  std::uint64_t busy_ns_ = 0;
  std::uint64_t total_queue_latency_ns_ = 0;
  std::uint64_t max_queue_latency_ns_ = 0;
  std::uint64_t total_exec_latency_ns_ = 0;
  std::uint64_t max_exec_latency_ns_ = 0;
};

}  // namespace fe::detail
