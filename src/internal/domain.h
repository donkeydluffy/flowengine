// Execution domain: persistent workers with their own ready queue (FR-EXEC-001..003), placed
// on CPUs and given a QoS class once, when they start (FR-EXEC-002, flowengine/cpu.h).
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/log.h"
#include "flowengine/status.h"

#include "internal/cpu_placement.h"
#include "platform/cpu.h"

namespace fe::detail {

class ActivationState;
class EventBus;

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
// Workers own their threads: a domain's workers never run another domain's activations, so
// a Restrict domain's CPUs serve only its own nodes (NFR-PERF-005).
class Domain {
 public:
  // `plan` is the domain's placement (plan_placement()); `log` receives degradations (null =
  // the default sink), which are also published as CpuDegraded on `events` (may be null).
  Domain(ExecutionDomainOptions options, bool dedicated, PlacementPlan plan = {},
         LogSink* log = nullptr, std::shared_ptr<EventBus> events = nullptr);
  Domain(const Domain&) = delete;
  Domain& operator=(const Domain&) = delete;
  Domain(Domain&&) = delete;
  Domain& operator=(Domain&&) = delete;
  // Stops the workers (see stop()).
  ~Domain();

  // Starts the workers and waits until each applied its placement and QoS. Fails when a
  // Restrict binding fails under CpuFailurePolicy::Fail (the workers keep running until
  // stop()); other failures degrade per the policy and are reported in metrics().
  Status start();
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

  // What a worker got when it applied the placement.
  struct WorkerSetup {
    PlacementMode mode = PlacementMode::Automatic;
    ThreadQos qos = ThreadQos::Default;
    std::vector<std::uint32_t> effective;
    std::vector<std::string> reasons;
    std::uint64_t degradations = 0;
    std::uint64_t affinity_failures = 0;
    Status fatal;
  };

  // Not noexcept: an exception (allocation failure) ends the process either way, as it
  // escapes a std::thread.
  void run_worker(std::uint32_t index);
  bool pop_locked(ReadyItem& out);
  WorkerSetup setup_worker(std::uint32_t index) const;
  // A Restrict binding of worker `index` failed with `reason`: applies the domain's policy.
  void apply_failure_policy(std::uint32_t index, std::string reason, WorkerSetup& setup) const;
  // A worker of a Restrict domain found itself on `cpu`, outside the resolved set.
  void handle_revocation(std::uint32_t index, std::int32_t cpu);
  void add_reason_locked(std::string reason);
  void warn(const std::string& message) const noexcept;

  ExecutionDomainOptions options_;
  bool dedicated_;
  std::int64_t created_ns_;
  PlacementPlan plan_;
  platform::CpuSupport support_;
  LogSink* log_;
  std::shared_ptr<EventBus> events_;

  mutable std::mutex mutex_;
  std::condition_variable ready_;
  // Rotating FIFO of node queues (round-robin, see pop_locked()).
  std::list<NodeQueue> queues_;
  std::size_t queued_ = 0;
  bool stopping_ = false;
  std::vector<std::thread> workers_;
  // Startup: workers that applied their placement, and the first fatal binding failure.
  std::condition_variable started_cv_;
  std::size_t started_ = 0;
  Status start_status_;

  // Placement in effect, per worker and for the domain (CpuMetrics).
  std::vector<PlacementMode> worker_modes_;
  std::vector<std::vector<std::uint32_t>> worker_effective_;
  ThreadQos effective_qos_ = ThreadQos::Default;
  std::vector<std::string> reasons_;
  std::uint64_t degradations_ = 0;
  std::uint64_t affinity_failures_ = 0;
  std::int32_t current_cpu_ = -1;
  std::uint64_t migrations_ = 0;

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
