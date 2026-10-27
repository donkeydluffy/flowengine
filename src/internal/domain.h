// Execution domain: persistent workers with their own ready queue (FR-EXEC-001..003), placed
// on CPUs and given a QoS class when they start (FR-EXEC-002, flowengine/cpu.h); rebind()
// replaces them with workers of another count and placement (Engine::update_domain()).
// Phase activation (FR-EXEC-004, internal/domain_phases.h) parks the workers while no Run is
// in one of the domain's active phases, and widens a Restrict domain's binding to released
// CPUs (use_released_cpus); the workers rebind themselves, between two activations.
#pragma once

#include <atomic>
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
  // Joins the workers once each finished its current activation (queued activations stay
  // queued and enqueue() keeps accepting), then starts `options.workers` workers that apply
  // `plan` (start()'s status). The name and low_latency must not change. Never called from a
  // worker of this domain.
  Status rebind(ExecutionDomainOptions options, PlacementPlan plan);

  // False once the domain is stopping or while it is parked (phase activation); the caller
  // keeps ownership of the activation.
  bool enqueue(ReadyItem& item);
  // Removes and returns the queued activations of `owner`.
  std::vector<ReadyItem> purge(const void* owner);

  // The options and placement plan in effect (rebind() replaces them).
  ExecutionDomainOptions options() const;
  PlacementPlan plan() const;
  // Incremented by every rebind(): a Thread Service thread whose placement is of an older
  // generation predates an update (internal/node_threads.h). placement() reads the three
  // together.
  std::uint64_t placement_generation() const noexcept {
    return generation_.load(std::memory_order_acquire);
  }
  void placement(PlacementPlan& plan, ExecutionDomainOptions& options,
                 std::uint64_t& generation) const;
  const std::string& name() const noexcept { return name_; }
  // The memory hint for the pools of the domain's nodes (PlacementPlan::memory).
  NumaPlacement numa_placement() const;
  // Per-node cap for Reentrant/KeySerial nodes.
  std::uint32_t max_inflight_per_node() const;
  DomainMetrics metrics() const;

  // Phase activation (DomainPhases): parks the workers (`active` false: they finish the
  // activation they run and take no other, queued ones stay queued, enqueue() fails) or
  // wakes them, and sets the released CPUs a bound domain's workers also use (`borrowed`,
  // disjoint from the resolved set) and the per-phase table of metrics(). Never blocks.
  void set_phase_state(bool active, std::vector<std::uint32_t> borrowed,
                       std::vector<DomainPhasePlacement> phases);
  bool active() const;

 private:
  struct NodeQueue {
    const void* owner = nullptr;
    std::size_t node = 0;
    std::int32_t priority = 0;
    std::deque<ReadyItem> items;
  };

  // What a worker noted when it started an activation.
  struct Dispatch {
    std::int64_t started = 0;
    // The CPU it runs on (-1 = unknown), and whether that lies outside its binding.
    std::int32_t cpu = -1;
    bool revoked = false;
  };

  // Not noexcept: an exception (allocation failure) ends the process either way, as it
  // escapes a std::thread.
  void run_worker(std::uint32_t index);
  // A worker bound to `cpus` (when `bound`) starts `item`: the CPU, migrations and counters.
  Dispatch dispatch_locked(const ReadyItem& item, bool bound,
                           const std::vector<std::uint32_t>& cpus, std::int32_t& last_cpu);
  bool pop_locked(ReadyItem& out);
  // A worker of a Restrict domain found itself on `cpu`, outside `cpus` (its binding).
  void handle_revocation(std::uint32_t index, std::int32_t cpu,
                         const std::vector<std::uint32_t>& cpus);
  // Rebinds Restrict worker `index` from `cpus` to `target` (bind_target_); false when the
  // worker ended up unbound. `cpus` becomes the set it is bound to.
  bool retarget_worker(std::uint32_t index, const std::vector<std::uint32_t>& target,
                       std::vector<std::uint32_t>& cpus);
  // A note for use_released_cpus on workers that are not bound (none otherwise).
  void note_unbound_borrower_locked();
  void add_reason_locked(std::string reason);
  void warn(const std::string& message) const noexcept;

  const std::string name_;
  // Changed only by rebind(), under mutex_ while no worker exists: workers read them (and
  // plan_) without the lock.
  ExecutionDomainOptions options_;
  bool dedicated_;
  std::int64_t created_ns_;
  PlacementPlan plan_;
  // Written under mutex_ (rebind()); read without it by placement_generation().
  std::atomic<std::uint64_t> generation_{0};
  platform::CpuSupport support_;
  LogSink* log_;
  std::shared_ptr<EventBus> events_;

  mutable std::mutex mutex_;
  std::condition_variable ready_;
  // Rotating FIFO of node queues (round-robin, see pop_locked()).
  std::list<NodeQueue> queues_;
  std::size_t queued_ = 0;
  bool stopping_ = false;
  // rebind(): the workers return at their next wait, leaving the queue as it is.
  bool restarting_ = false;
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

  // Phase activation (set_phase_state()), guarded by mutex_. bind_target_ is plan_.resolved
  // plus borrowed_ (what Restrict workers bind to); bind_epoch_ counts its changes.
  bool active_;
  std::uint64_t deactivations_ = 0;
  std::vector<std::uint32_t> borrowed_;
  std::vector<std::uint32_t> bind_target_;
  std::uint64_t bind_epoch_ = 0;
  std::vector<DomainPhasePlacement> phase_table_;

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
