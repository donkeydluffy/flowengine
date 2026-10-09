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
    : options_(std::move(options)),
      dedicated_(dedicated),
      created_ns_(monotonic_ns()),
      plan_(std::move(plan)),
      support_(platform::cpu_support()),
      log_(log),
      events_(std::move(events)),
      effective_qos_(plan_.qos),
      reasons_(plan_.reasons),
      degradations_(plan_.degradations) {}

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

void Domain::apply_failure_policy(std::uint32_t index, std::string reason,
                                  WorkerSetup& setup) const {
  ++setup.affinity_failures;
  Status unbound;
  switch (plan_.policy) {
    case CpuFailurePolicy::Fail:
      setup.fatal = Status(StatusCode::FailedPrecondition,
                           placement_subject(options_) + " cannot be honoured: " + reason);
      break;
    case CpuFailurePolicy::DegradeToPrefer: {
      unbound = platform::unbind_current_thread(plan_.allowed);
      const std::string hint = platform::hint_current_thread(plan_.resolved, index);
      setup.mode = PlacementMode::Prefer;
      reason += "; degraded to Prefer (DegradeToPrefer)";
      if (!hint.empty()) {
        reason += "; " + hint;
      }
      ++setup.degradations;
      break;
    }
    case CpuFailurePolicy::IgnoreWithWarning:
      unbound = platform::unbind_current_thread(plan_.allowed);
      setup.mode = PlacementMode::Automatic;
      reason += "; ignored, running Automatic (IgnoreWithWarning)";
      ++setup.degradations;
      break;
  }
  if (!unbound.ok()) {
    reason += "; restoring the allowed CPUs failed: " + unbound.message();
  }
  setup.reasons.push_back(std::move(reason));
}

Domain::WorkerSetup Domain::setup_worker(std::uint32_t index) const {
  WorkerSetup setup;
  setup.mode = plan_.mode;
  const std::string worker = "worker " + std::to_string(index) + ": ";
  if (plan_.mode == PlacementMode::Restrict) {
    const Status bound = platform::bind_current_thread(plan_.resolved, index);
    const std::vector<std::uint32_t> effective =
        bound.ok() ? platform::current_thread_affinity() : std::vector<std::uint32_t>{};
    if (!bound.ok() || effective.empty() || !subset_of(effective, plan_.resolved)) {
      apply_failure_policy(
          index,
          worker + "binding to CPUs " + format_cpu_list(plan_.resolved) + " failed: " +
              (!bound.ok() ? bound.message() : "the OS reports CPUs " + format_cpu_list(effective)),
          setup);
    }
  } else if (plan_.mode == PlacementMode::Prefer) {
    const std::string hint = platform::hint_current_thread(plan_.resolved, index);
    if (!hint.empty()) {
      setup.reasons.push_back(worker + "Prefer hint not applied: " + hint);
      ++setup.degradations;
    }
  }
  if (plan_.qos != ThreadQos::Default) {
    std::string note;
    setup.qos = platform::apply_current_thread_qos(plan_.qos, note);
    if (!note.empty()) {
      setup.reasons.push_back(worker + note);
      ++setup.degradations;
    }
  }
  if (setup.mode != PlacementMode::Automatic) {
    setup.effective = platform::current_thread_affinity();
  }
  return setup;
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
  event.domain = options_.name;
  report(log_ != nullptr ? *log_ : default_log_sink(), events_.get(), record, LogContext{}, &event);
}

void Domain::handle_revocation(std::uint32_t index, std::int32_t cpu) {
  const std::vector<std::uint32_t> revoked = platform::current_thread_affinity();
  const Status rebound = platform::bind_current_thread(plan_.resolved, index);
  const std::vector<std::uint32_t> effective = platform::current_thread_affinity();
  const bool restored = rebound.ok() && !effective.empty() && subset_of(effective, plan_.resolved);
  const std::string reason =
      "execution domain '" + options_.name + "': worker " + std::to_string(index) + " ran on CPU " +
      std::to_string(cpu) + ", outside its Restrict set " + format_cpu_list(plan_.resolved) +
      " (affinity " + format_cpu_list(revoked) + "): the binding was revoked at run time; " +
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

std::uint32_t Domain::max_inflight_per_node() const noexcept {
  return options_.max_inflight_per_node != 0 ? options_.max_inflight_per_node : options_.workers;
}

bool Domain::enqueue(ReadyItem& item) {
  {
    const std::scoped_lock lock(mutex_);
    if (stopping_) {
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

void Domain::run_worker(std::uint32_t index) {
  WorkerSetup setup = setup_worker(index);
  for (const std::string& reason : setup.reasons) {
    warn("execution domain '" + options_.name + "': " + reason);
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
  // Revocation is watched while this worker's binding holds (Restrict).
  bool bound = setup.mode == PlacementMode::Restrict;
  std::int32_t last_cpu = -1;
  for (;;) {
    ReadyItem item;
    std::int64_t started = 0;
    bool revoked = false;
    std::int32_t cpu = -1;
    {
      std::unique_lock lock(mutex_);
      ready_.wait(lock, [this] { return stopping_ || queued_ > 0; });
      if (!pop_locked(item)) {
        return;  // stopping and drained
      }
      if (support_.current_cpu) {
        cpu = platform::current_cpu();
        if (cpu >= 0) {
          migrations_ += last_cpu >= 0 && cpu != last_cpu ? 1 : 0;
          last_cpu = cpu;
          current_cpu_ = cpu;
          revoked = bound && !std::binary_search(plan_.resolved.begin(), plan_.resolved.end(),
                                                 static_cast<std::uint32_t>(cpu));
        }
      }
      ++running_;
      // Counted at dispatch: a run may observe its own completion (and read these metrics)
      // before this worker returns from execute_activation().
      ++activations_;
      started = monotonic_ns();
      const auto waited =
          static_cast<std::uint64_t>(std::max<std::int64_t>(0, started - item.enqueued_ns));
      total_queue_latency_ns_ += waited;
      max_queue_latency_ns_ = std::max(max_queue_latency_ns_, waited);
    }
    if (revoked) {
      handle_revocation(index, cpu);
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
  m.name = options_.name;
  m.placement = options_.placement;
  m.qos = options_.qos;
  m.workers = options_.workers;
  m.low_latency = options_.low_latency;
  m.dedicated = dedicated_;
  const std::int64_t now = monotonic_ns();
  const std::scoped_lock lock(mutex_);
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
  return m;
}

}  // namespace fe::detail
