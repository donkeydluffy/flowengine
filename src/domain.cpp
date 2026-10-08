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
      queues_.push_back(NodeQueue{item.owner, item.node, item.priority, {}});
      it = queues_.end() - 1;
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
  for (std::size_t i = 0; i < queues_.size();) {
    NodeQueue& queue = queues_[i];
    if (queue.owner != owner) {
      ++i;
      continue;
    }
    for (ReadyItem& item : queue.items) {
      removed.push_back(std::move(item));
    }
    queued_ -= queue.items.size();
    queues_.erase(queues_.begin() + static_cast<std::ptrdiff_t>(i));
    if (cursor_ > i) {
      --cursor_;
    }
  }
  if (cursor_ >= queues_.size()) {
    cursor_ = 0;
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
  // First queue with the best priority at or after the cursor (wrapping around).
  std::size_t index = cursor_;
  for (std::size_t step = 0; step < queues_.size(); ++step) {
    index = (cursor_ + step) % queues_.size();
    if (queues_[index].priority == best_priority) {
      break;
    }
  }
  NodeQueue& queue = queues_[index];
  out = std::move(queue.items.front());
  queue.items.pop_front();
  --queued_;
  if (queue.items.empty()) {
    queues_.erase(queues_.begin() + static_cast<std::ptrdiff_t>(index));
    cursor_ = index;  // the next queue moved into this slot
  } else {
    cursor_ = index + 1;
  }
  if (cursor_ >= queues_.size()) {
    cursor_ = 0;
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
