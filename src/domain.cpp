#include "internal/domain.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/log.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/cpu_placement.h"
#include "internal/event_bus.h"
#include "internal/instance.h"
#include "platform/cpu.h"

namespace fe::detail {
namespace {

// Bound on the reasons a domain keeps (runtime revocations could repeat).
constexpr std::size_t kMaxReasons = 32;

bool subset_of(const std::vector<std::uint32_t>& part, const std::vector<std::uint32_t>& whole) {
  return std::includes(whole.begin(), whole.end(), part.begin(), part.end());
}

std::vector<std::uint32_t> union_of(const std::vector<std::vector<std::uint32_t>>& sets) {
  std::vector<std::uint32_t> out;
  for (const auto& set : sets) {
    out.insert(out.end(), set.begin(), set.end());
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

}  // namespace

Domain::Domain(ExecutionDomainOptions options, bool dedicated, PlacementPlan plan, LogSink* log,
               std::shared_ptr<EventBus> events)
    : name_(options.name),
      options_(std::move(options)),
      dedicated_(dedicated),
      created_ns_(monotonic_ns()),
      plan_(std::move(plan)),
      support_(platform::cpu_support()),
      log_(log),
      events_(std::move(events)),
      effective_qos_(plan_.qos),
      reasons_(plan_.reasons),
      degradations_(plan_.degradations),
      active_(options_.active_phases.empty()),
      bind_target_(plan_.resolved) {
  note_unbound_borrower_locked();  // no worker exists yet
}

void Domain::note_unbound_borrower_locked() {
  if (options_.use_released_cpus && plan_.mode != PlacementMode::Restrict) {
    add_reason_locked(
        "use_released_cpus is not applied: the workers are not bound (effective placement " +
        std::string(placement_mode_name(plan_.mode)) +
        "), so released CPUs are left to the OS scheduler (best effort)");
  }
}

Domain::~Domain() {
  stop();
}

Status Domain::start() {
  std::unique_lock lock(mutex_);
  workers_.reserve(options_.workers);
  worker_modes_.assign(options_.workers, plan_.mode);
  worker_effective_.assign(options_.workers, {});
  for (std::uint32_t i = 0; i < options_.workers; ++i) {
    workers_.emplace_back([this, i] { run_worker(i); });
  }
  started_cv_.wait(lock, [this] { return started_ == workers_.size(); });
  return start_status_;
}

void Domain::add_reason_locked(std::string reason) {
  if (reasons_.size() < kMaxReasons &&
      std::find(reasons_.begin(), reasons_.end(), reason) == reasons_.end()) {
    reasons_.push_back(std::move(reason));
  }
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void Domain::warn(const std::string& message) const noexcept {
  LogRecord record;
  record.level = LogLevel::Warn;
  record.component = "cpu";
  record.message = message;
  Event event;
  event.kind = EventKind::CpuDegraded;
  event.domain = name_;
  report(log_ != nullptr ? *log_ : default_log_sink(), events_.get(), record, LogContext{}, &event);
}

void Domain::handle_revocation(std::uint32_t index, std::int32_t cpu,
                               const std::vector<std::uint32_t>& cpus) {
  const std::vector<std::uint32_t> revoked = platform::current_thread_affinity();
  const Status rebound = platform::bind_current_thread(cpus, index);
  const std::vector<std::uint32_t> effective = platform::current_thread_affinity();
  const bool restored = rebound.ok() && !effective.empty() && subset_of(effective, cpus);
  const std::string reason =
      "execution domain '" + name_ + "': worker " + std::to_string(index) + " ran on CPU " +
      std::to_string(cpu) + ", outside its Restrict set " + format_cpu_list(cpus) + " (affinity " +
      format_cpu_list(revoked) + "): the binding was revoked at run time; " +
      (restored ? std::string("rebound")
                : "rebinding failed (" +
                      (rebound.ok() ? "the OS reports CPUs " + format_cpu_list(effective)
                                    : rebound.message()) +
                      "), the worker continues unbound");
  {
    const std::scoped_lock lock(mutex_);
    ++degradations_;
    ++affinity_failures_;
    worker_effective_[index] = effective;
    if (!restored) {
      worker_modes_[index] = PlacementMode::Automatic;
    }
    add_reason_locked(reason);
  }
  warn(reason);
}

bool Domain::retarget_worker(std::uint32_t index, const std::vector<std::uint32_t>& target,
                             std::vector<std::uint32_t>& cpus) {
  const Status bound = platform::bind_current_thread(target, index);
  std::vector<std::uint32_t> effective = platform::current_thread_affinity();
  if (bound.ok() && !effective.empty() && subset_of(effective, target)) {
    cpus = target;
    const std::scoped_lock lock(mutex_);
    worker_effective_[index] = std::move(effective);
    return true;
  }
  // Back to the previous binding, else the worker continues unbound (as after a revocation).
  const Status restored = platform::bind_current_thread(cpus, index);
  const std::vector<std::uint32_t> now = platform::current_thread_affinity();
  const bool kept = restored.ok() && !now.empty() && subset_of(now, cpus);
  const std::string reason =
      "execution domain '" + name_ + "': worker " + std::to_string(index) + ": binding to CPUs " +
      format_cpu_list(target) + " (with released CPUs) failed: " +
      (bound.ok() ? "the OS reports CPUs " + format_cpu_list(effective) : bound.message()) +
      (kept ? "; it stays on " + format_cpu_list(cpus) : "; the worker continues unbound");
  {
    const std::scoped_lock lock(mutex_);
    ++degradations_;
    ++affinity_failures_;
    worker_effective_[index] = now;
    if (!kept) {
      worker_modes_[index] = PlacementMode::Automatic;
    }
    add_reason_locked(reason);
  }
  warn(reason);
  return kept;
}

void Domain::set_phase_state(bool active, std::vector<std::uint32_t> borrowed,
                             std::vector<DomainPhasePlacement> phases) {
  bool wake = false;
  {
    const std::scoped_lock lock(mutex_);
    if (active_ != active) {
      deactivations_ += active ? 0 : 1;
      active_ = active;
      wake = active;
    }
    if (borrowed != borrowed_) {
      borrowed_ = std::move(borrowed);
      if (plan_.mode == PlacementMode::Restrict) {
        bind_target_ = plan_.resolved;
        bind_target_.insert(bind_target_.end(), borrowed_.begin(), borrowed_.end());
        std::sort(bind_target_.begin(), bind_target_.end());
        ++bind_epoch_;
        // Thread Service threads keep the binding they started with (predates_update).
        generation_.fetch_add(1, std::memory_order_acq_rel);
        wake = true;
      }
    }
    phase_table_ = std::move(phases);
  }
  if (wake) {
    ready_.notify_all();
  }
}

bool Domain::active() const {
  const std::scoped_lock lock(mutex_);
  return active_;
}

void Domain::stop() noexcept {
  std::vector<std::thread> workers;
  {
    const std::scoped_lock lock(mutex_);
    stopping_ = true;
    workers.swap(workers_);
  }
  ready_.notify_all();
  const std::thread::id self = std::this_thread::get_id();
  for (std::thread& worker : workers) {
    if (worker.get_id() == self) {
      worker.detach();  // never join from a worker of this domain
    } else if (worker.joinable()) {
      worker.join();
    }
  }
}

Status Domain::rebind(ExecutionDomainOptions options, PlacementPlan plan) {
  std::vector<std::thread> workers;
  {
    const std::scoped_lock lock(mutex_);
    if (stopping_) {
      return failed_precondition_error("execution domain '" + name_ + "' is stopping");
    }
    restarting_ = true;
    workers.swap(workers_);
  }
  ready_.notify_all();
  for (std::thread& worker : workers) {
    if (worker.joinable()) {
      worker.join();
    }
  }
  {
    const std::scoped_lock lock(mutex_);
    restarting_ = false;
    options_ = std::move(options);
    plan_ = std::move(plan);
    generation_.fetch_add(1, std::memory_order_acq_rel);
    effective_qos_ = plan_.qos;
    reasons_ = plan_.reasons;
    note_unbound_borrower_locked();
    degradations_ += plan_.degradations;
    // DomainPhases::refresh() recomputes the released CPUs for the new resolved set.
    bind_target_ = plan_.resolved;
    borrowed_.clear();
    ++bind_epoch_;
    current_cpu_ = -1;
    started_ = 0;
    start_status_ = {};
  }
  return start();
}

ExecutionDomainOptions Domain::options() const {
  const std::scoped_lock lock(mutex_);
  return options_;
}

PlacementPlan Domain::plan() const {
  const std::scoped_lock lock(mutex_);
  return plan_;
}

void Domain::placement(PlacementPlan& plan, ExecutionDomainOptions& options,
                       std::uint64_t& generation) const {
  const std::scoped_lock lock(mutex_);
  plan = plan_;
  plan.resolved = bind_target_;  // with the released CPUs a bound domain uses now
  options = options_;
  generation = generation_.load(std::memory_order_relaxed);
}

std::uint32_t Domain::max_inflight_per_node() const {
  const std::scoped_lock lock(mutex_);
  return options_.max_inflight_per_node != 0 ? options_.max_inflight_per_node : options_.workers;
}

bool Domain::enqueue(ReadyItem& item) {
  {
    const std::scoped_lock lock(mutex_);
    if (stopping_ || !active_) {
      return false;
    }
    auto it = std::find_if(queues_.begin(), queues_.end(), [&](const NodeQueue& queue) {
      return queue.owner == item.owner && queue.node == item.node;
    });
    if (it == queues_.end()) {
      it = queues_.insert(queues_.end(), NodeQueue{item.owner, item.node, item.priority, {}});
    }
    it->items.push_back(std::move(item));
    ++queued_;
  }
  ready_.notify_one();
  return true;
}

std::vector<ReadyItem> Domain::purge(const void* owner) {
  std::vector<ReadyItem> removed;
  const std::scoped_lock lock(mutex_);
  for (auto it = queues_.begin(); it != queues_.end();) {
    if (it->owner != owner) {
      ++it;
      continue;
    }
    for (ReadyItem& item : it->items) {
      removed.push_back(std::move(item));
    }
    queued_ -= it->items.size();
    it = queues_.erase(it);
  }
  return removed;
}

bool Domain::pop_locked(ReadyItem& out) {
  if (queues_.empty()) {
    return false;
  }
  std::int32_t best_priority = queues_.front().priority;
  for (const NodeQueue& queue : queues_) {
    best_priority = std::max(best_priority, queue.priority);
  }
  // Node queues form a rotating FIFO: serve the first one with the best priority, then
  // move it behind all others (or drop it once empty), so every node instance gets a turn
  // before any gets a second one, whatever the others enqueue meanwhile.
  const auto it = std::find_if(
      queues_.begin(), queues_.end(),
      [best_priority](const NodeQueue& queue) { return queue.priority == best_priority; });
  out = std::move(it->items.front());
  it->items.pop_front();
  --queued_;
  if (it->items.empty()) {
    queues_.erase(it);
  } else {
    queues_.splice(queues_.end(), queues_, it);  // relinks, never allocates or throws
  }
  return true;
}

Domain::Dispatch Domain::dispatch_locked(const ReadyItem& item, bool bound,
                                         const std::vector<std::uint32_t>& cpus,
                                         std::int32_t& last_cpu) {
  Dispatch dispatch;
  if (support_.current_cpu) {
    dispatch.cpu = platform::current_cpu();
    if (dispatch.cpu >= 0) {
      migrations_ += last_cpu >= 0 && dispatch.cpu != last_cpu ? 1 : 0;
      last_cpu = dispatch.cpu;
      current_cpu_ = dispatch.cpu;
      dispatch.revoked = bound && !std::binary_search(cpus.begin(), cpus.end(),
                                                      static_cast<std::uint32_t>(dispatch.cpu));
    }
  }
  ++running_;
  // Counted at dispatch: a run may observe its own completion (and read these metrics)
  // before this worker returns from execute_activation().
  ++activations_;
  dispatch.started = monotonic_ns();
  const auto waited =
      static_cast<std::uint64_t>(std::max<std::int64_t>(0, dispatch.started - item.enqueued_ns));
  total_queue_latency_ns_ += waited;
  max_queue_latency_ns_ = std::max(max_queue_latency_ns_, waited);
  return dispatch;
}

void Domain::run_worker(std::uint32_t index) {
  WorkerPlacement setup = apply_worker_placement(plan_, options_, index);
  for (const std::string& reason : setup.reasons) {
    warn("execution domain '" + name_ + "': " + reason);
  }
  {
    const std::scoped_lock lock(mutex_);
    worker_modes_[index] = setup.mode;
    worker_effective_[index] = std::move(setup.effective);
    if (setup.qos != plan_.qos) {  // a worker that could not apply the QoS
      effective_qos_ = setup.qos;
    }
    for (std::string& reason : setup.reasons) {
      add_reason_locked(std::move(reason));
    }
    degradations_ += setup.degradations;
    affinity_failures_ += setup.affinity_failures;
    if (!setup.fatal.ok() && start_status_.ok()) {
      start_status_ = std::move(setup.fatal);
    }
    ++started_;
  }
  started_cv_.notify_all();
  // Revocation is watched while this worker's binding holds (Restrict), on `cpus`.
  bool bound = setup.mode == PlacementMode::Restrict;
  std::vector<std::uint32_t> cpus = plan_.resolved;
  // The bind_epoch_ `cpus` follows; none yet, so the first pass compares with bind_target_.
  std::uint64_t epoch = ~std::uint64_t{0};
  std::int32_t last_cpu = -1;
  for (;;) {
    ReadyItem item;
    Dispatch dispatch;
    std::vector<std::uint32_t> target;
    bool retarget = false;
    {
      std::unique_lock lock(mutex_);
      // Parked (phase activation): queued activations wait for the domain to be active again,
      // except while stopping, which drains them.
      ready_.wait(lock, [this, epoch] {
        return stopping_ || restarting_ || epoch != bind_epoch_ || (active_ && queued_ > 0);
      });
      if (restarting_) {
        return;  // rebinding
      }
      if (epoch != bind_epoch_) {
        // The bind target changed (released CPUs): rebind before the next activation.
        epoch = bind_epoch_;
        target = bind_target_;
        retarget = true;
      } else if (!pop_locked(item)) {
        return;  // stopping and drained
      } else {
        dispatch = dispatch_locked(item, bound, cpus, last_cpu);
      }
    }
    if (retarget) {
      if (bound && target != cpus) {
        bound = retarget_worker(index, target, cpus);
      }
      continue;
    }
    const std::int64_t started = dispatch.started;
    if (dispatch.revoked) {
      handle_revocation(index, dispatch.cpu, cpus);
      const std::scoped_lock lock(mutex_);
      bound = worker_modes_[index] == PlacementMode::Restrict;
    }
    execute_activation(item.state, started);
    item.state.reset();
    const auto elapsed =
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, monotonic_ns() - started));
    const std::scoped_lock lock(mutex_);
    --running_;
    busy_ns_ += elapsed;
    total_exec_latency_ns_ += elapsed;
    max_exec_latency_ns_ = std::max(max_exec_latency_ns_, elapsed);
  }
}

DomainMetrics Domain::metrics() const {
  DomainMetrics m;
  m.name = name_;
  m.dedicated = dedicated_;
  const std::int64_t now = monotonic_ns();
  const std::scoped_lock lock(mutex_);
  m.placement = options_.placement;
  m.on_placement_failure = options_.on_placement_failure;
  m.qos = options_.qos;
  m.workers = options_.workers;
  m.low_latency = options_.low_latency;
  m.activations = activations_;
  m.queued = queued_;
  m.running = running_;
  m.busy_ns = busy_ns_;
  const double capacity_ns =
      static_cast<double>(std::max<std::int64_t>(1, now - created_ns_)) * options_.workers;
  m.utilization = std::min(1.0, static_cast<double>(busy_ns_) / capacity_ns);
  m.total_queue_latency_ns = total_queue_latency_ns_;
  m.max_queue_latency_ns = max_queue_latency_ns_;
  m.total_exec_latency_ns = total_exec_latency_ns_;
  m.max_exec_latency_ns = max_exec_latency_ns_;
  CpuMetrics& cpu = m.cpu;
  cpu.supported = support_.current_cpu;
  cpu.current_cpu = current_cpu_;
  cpu.migrations = migrations_;
  cpu.degradations = degradations_;
  cpu.affinity_failures = affinity_failures_;
  cpu.effective_placement = worker_modes_.empty()
                                ? plan_.mode
                                : *std::min_element(worker_modes_.begin(), worker_modes_.end());
  cpu.requested = plan_.requested;
  cpu.resolved = plan_.resolved;
  cpu.effective = union_of(worker_effective_);
  cpu.effective_qos = effective_qos_;
  cpu.reasons = reasons_;
  m.memory = plan_.memory.metrics;
  m.active_phases = options_.active_phases;
  m.active = active_;
  m.deactivations = deactivations_;
  m.use_released_cpus = options_.use_released_cpus;
  m.borrowed_cpus = borrowed_;
  m.phases = phase_table_;
  return m;
}

NumaPlacement Domain::numa_placement() const {
  const std::scoped_lock lock(mutex_);
  return plan_.memory.pools;
}

}  // namespace fe::detail
