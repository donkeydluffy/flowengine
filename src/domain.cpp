#include "internal/domain.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/engine.h"

#include "internal/clock.h"
#include "internal/instance.h"

namespace fe::detail {

Domain::Domain(ExecutionDomainOptions options, bool dedicated)
    : options_(std::move(options)), dedicated_(dedicated), created_ns_(monotonic_ns()) {}

Domain::~Domain() {
  stop();
}

void Domain::start() {
  const std::scoped_lock lock(mutex_);
  workers_.reserve(options_.workers);
  for (std::uint32_t i = 0; i < options_.workers; ++i) {
    workers_.emplace_back([this] { run_worker(); });
  }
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

void Domain::run_worker() noexcept {
  for (;;) {
    ReadyItem item;
    std::int64_t started = 0;
    {
      std::unique_lock lock(mutex_);
      ready_.wait(lock, [this] { return stopping_ || queued_ > 0; });
      if (!pop_locked(item)) {
        return;  // stopping and drained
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
    execute_activation(item.state);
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
  return m;
}

}  // namespace fe::detail
