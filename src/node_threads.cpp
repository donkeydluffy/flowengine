#include "internal/node_threads.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/status.h"

#include "internal/cpu_placement.h"
#include "internal/domain.h"
#include "internal/instance.h"
#include "platform/cpu.h"

namespace fe {

std::string_view ThreadContext::name() const noexcept {
  return thread_->name();
}

std::string_view ThreadContext::instance_id() const noexcept {
  return thread_->instance_id();
}

bool ThreadContext::stop_requested() const noexcept {
  return thread_->stop_requested();
}

bool ThreadContext::wait_for_stop(std::int64_t timeout_ns) const noexcept {
  return thread_->wait_for_stop(timeout_ns);
}

namespace detail {
namespace {

constexpr std::size_t kMaxThreadName = 32;

bool valid_thread_name(const std::string& name) {
  if (name.empty() || name.size() > kMaxThreadName) {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '-' || c == '.';
  });
}

}  // namespace

ServiceThread::ServiceThread(std::string name, std::string instance_id,
                             std::shared_ptr<Domain> domain, std::uint32_t index, bool run_scoped,
                             std::function<void()> on_stop)
    : name_(std::move(name)),
      instance_id_(std::move(instance_id)),
      domain_(std::move(domain)),
      index_(index),
      run_scoped_(run_scoped),
      on_stop_(std::move(on_stop)) {}

void ServiceThread::run(const std::function<void(ThreadContext&)>& body) {
  (void)platform::set_current_thread_name(name_);
  PlacementPlan plan;
  ExecutionDomainOptions options;
  std::uint64_t generation = 0;
  domain_->placement(plan, options, generation);
  WorkerPlacement setup = apply_worker_placement(plan, options, index_, "thread '" + name_ + "'");
  const bool refused = !setup.fatal.ok();
  {
    const std::scoped_lock lock(mutex_);
    cpu_.effective_placement = setup.mode;
    cpu_.requested = std::move(plan.requested);
    cpu_.resolved = std::move(plan.resolved);
    cpu_.effective = std::move(setup.effective);
    cpu_.effective_qos = setup.qos;
    cpu_.reasons = std::move(setup.reasons);
    cpu_.degradations = setup.degradations;
    cpu_.affinity_failures = setup.affinity_failures;
    generation_ = generation;
    fatal_ = std::move(setup.fatal);
    placed_ = true;
    if (refused) {
      // Before wait_placed() wakes: a refused thread is never asked to stop (no on_stop).
      finished_.store(true, std::memory_order_release);
    }
  }
  cv_.notify_all();
  if (!refused) {
    ThreadContext context(this);
    body(context);
  }
  finished_.store(true, std::memory_order_release);
}

Status ServiceThread::wait_placed(std::vector<std::string>& reasons) {
  std::unique_lock lock(mutex_);
  cv_.wait(lock, [this] { return placed_; });
  reasons = cpu_.reasons;
  return fatal_;
}

void ServiceThread::request_stop() {
  if (stop_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  {
    // Taken so that a waiter between its predicate check and its wait gets the notification.
    const std::scoped_lock lock(mutex_);
  }
  cv_.notify_all();
  if (on_stop_) {
    on_stop_();
  }
}

// NOLINTNEXTLINE(bugprone-exception-escape): lock failures terminate (no exceptions).
bool ServiceThread::wait_for_stop(std::int64_t timeout_ns) const noexcept {
  std::unique_lock lock(mutex_);
  const auto stopped = [this] { return stop_requested(); };
  if (timeout_ns < 0) {
    cv_.wait(lock, stopped);
  } else if (timeout_ns > 0) {
    // Bounded so that now() + timeout cannot overflow (libstdc++ does not saturate).
    constexpr std::int64_t kMaxWaitNs = std::int64_t{365} * 24 * 3600 * 1'000'000'000;
    cv_.wait_for(lock, std::chrono::nanoseconds(std::min(timeout_ns, kMaxWaitNs)), stopped);
  }
  return stop_requested();
}

bool ServiceThread::running() const {
  const std::scoped_lock lock(mutex_);
  return placed_ && fatal_.ok() && !finished();
}

NodeThreadMetrics ServiceThread::metrics() const {
  NodeThreadMetrics m;
  m.name = name_;
  m.run_scoped = run_scoped_;
  const std::uint64_t current = domain_->placement_generation();
  const std::scoped_lock lock(mutex_);
  m.cpu = cpu_;
  m.predates_update = generation_ != current;
  if (m.predates_update) {
    m.cpu.reasons.push_back("execution domain '" + domain_->name() +
                            "' was updated after the thread started: it keeps the placement it "
                            "applied then");
  }
  return m;
}

NodeThreads::NodeThreads(const InstanceCore* instance, std::string instance_id,
                         std::shared_ptr<Domain> domain) noexcept
    : instance_(instance), instance_id_(std::move(instance_id)), domain_(std::move(domain)) {}

NodeThreads::~NodeThreads() {
  stop_all();
}

std::vector<NodeThreads::Entry> NodeThreads::take_locked(
    const std::function<bool(const ServiceThread&)>& pred) {
  std::vector<Entry> taken;
  for (auto it = threads_.begin(); it != threads_.end();) {
    if (pred(*it->state)) {
      taken.push_back(std::move(*it));
      it = threads_.erase(it);
    } else {
      ++it;
    }
  }
  return taken;
}

void NodeThreads::stop_and_join(std::vector<Entry>& entries) {
  for (const Entry& entry : entries) {
    if (!entry.state->finished()) {  // on_stop is for threads still running
      entry.state->request_stop();
    }
  }
  const std::thread::id self = std::this_thread::get_id();
  for (Entry& entry : entries) {
    if (entry.thread.get_id() == self) {
      entry.thread.detach();  // never join from the thread itself
    } else if (entry.thread.joinable()) {
      entry.thread.join();
    }
  }
}

Status NodeThreads::start(NodeThreadOptions options, std::function<void(ThreadContext&)> body) {
  const std::string subject = "node '" + instance_id_ + "': ";
  if (!valid_thread_name(options.name)) {
    return invalid_argument_error(subject + "invalid thread name '" + options.name + "' (1.." +
                                  std::to_string(kMaxThreadName) +
                                  " letters, digits, '_', '-', '.')");
  }
  if (!body) {
    return invalid_argument_error(subject + "thread '" + options.name + "' has no body");
  }
  std::shared_ptr<ServiceThread> state;
  std::vector<Entry> finished;
  bool stop_now = false;
  {
    const std::scoped_lock lock(mutex_);
    if (closed_) {
      return failed_precondition_error(subject + "the node is being destroyed: thread '" +
                                       options.name + "' was not started");
    }
    // Threads whose body returned are joined here, so a node that starts many short-lived
    // threads does not accumulate them until its run ends.
    finished = take_locked([](const ServiceThread& thread) { return thread.finished(); });
    stop_now = run_open_ && run_stopping_;
    state = std::make_shared<ServiceThread>(options.name, instance_id_, domain_, next_index_++,
                                            run_open_, std::move(options.on_stop));
    threads_.push_back({state, std::thread([state, body = std::move(body)] { state->run(body); })});
  }
  stop_and_join(finished);
  std::vector<std::string> reasons;
  const Status placed = state->wait_placed(reasons);
  if (!placed.ok()) {
    std::vector<Entry> refused;
    {
      const std::scoped_lock lock(mutex_);
      refused =
          take_locked([&state](const ServiceThread& thread) { return &thread == state.get(); });
    }
    stop_and_join(refused);  // its body never ran
    return {placed.code(), subject + "thread '" + state->name() + "': " + placed.message()};
  }
  {
    const std::scoped_lock lock(mutex_);
    ++started_;
  }
  if (stop_now) {
    state->request_stop();  // its run is already being cancelled or stopped
  }
  // Degradations are reported as a domain worker's are (Domain::warn()).
  for (const std::string& reason : reasons) {
    const std::string message =
        "execution domain '" + domain_->name() + "': node '" + instance_id_ + "': " + reason;
    LogRecord record;
    record.level = LogLevel::Warn;
    record.component = "cpu";
    record.message = message;
    Event event;
    event.kind = EventKind::CpuDegraded;
    event.domain = domain_->name();
    LogContext context = instance_->log_context(kNoIndex, 0);
    context.node = instance_id_;
    instance_->report(record, context, &event);
  }
  return {};
}

void NodeThreads::begin_run() {
  const std::scoped_lock lock(mutex_);
  run_open_ = true;
  run_stopping_ = false;
}

void NodeThreads::request_run_stop() {
  std::vector<std::shared_ptr<ServiceThread>> run;
  {
    const std::scoped_lock lock(mutex_);
    run_stopping_ = run_open_;
    for (const Entry& entry : threads_) {
      if (entry.state->run_scoped()) {
        run.push_back(entry.state);
      }
    }
  }
  for (const auto& state : run) {
    state->request_stop();
  }
}

void NodeThreads::end_run() {
  std::vector<Entry> run;
  {
    const std::scoped_lock lock(mutex_);
    run_open_ = false;
    run_stopping_ = false;
    run = take_locked([](const ServiceThread& thread) { return thread.run_scoped(); });
  }
  stop_and_join(run);
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation or join failures terminate.
void NodeThreads::stop_all() noexcept {
  std::vector<Entry> all;
  {
    const std::scoped_lock lock(mutex_);
    closed_ = true;
    run_open_ = false;
    all.swap(threads_);
  }
  stop_and_join(all);
}

void NodeThreads::metrics(NodeMetrics& out) const {
  const std::scoped_lock lock(mutex_);
  out.threads_started = started_;
  for (const Entry& entry : threads_) {
    if (entry.state->running()) {
      out.threads.push_back(entry.state->metrics());
    }
  }
}

}  // namespace detail

}  // namespace fe
