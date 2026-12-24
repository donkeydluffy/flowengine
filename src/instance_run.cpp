// Runs of a graph instance: SingleShot, FiniteBatch and ContinuousStream (FR-MAIN-001),
// the run state machine (pause/resume/drain/stop, NFR-STAB-004), the control thread with
// its timers, stall detection, lifecycle timeouts (FR-NODE-018) and barriers.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/domain.h"
#include "internal/edge_queue.h"
#include "internal/event_bus.h"
#include "internal/graph_data.h"
#include "internal/graph_io_nodes.h"
#include "internal/input_group.h"
#include "internal/instance.h"
#include "internal/memory_transfer.h"
#include "internal/node_threads.h"
#include "internal/phase_services.h"

namespace fe::detail {

namespace {
std::atomic<std::uint64_t>& run_id_counter() noexcept {
  static std::atomic<std::uint64_t> counter{1};
  return counter;
}
}  // namespace

std::uint64_t next_run_id() noexcept {
  return run_id_counter().fetch_add(1, std::memory_order_relaxed);
}

void advance_run_ids(std::uint64_t next) noexcept {
  std::atomic<std::uint64_t>& counter = run_id_counter();
  std::uint64_t current = counter.load(std::memory_order_relaxed);
  while (current < next &&
         !counter.compare_exchange_weak(current, next, std::memory_order_relaxed)) {
  }
}

namespace {

std::string milliseconds(std::int64_t ns) {
  return std::to_string(ns / 1'000'000) + " ms";
}

std::chrono::steady_clock::time_point time_point(std::int64_t ns) {
  return std::chrono::steady_clock::time_point{std::chrono::nanoseconds(ns)};
}

// Absolute deadline of a wait with `timeout_ns` (kWaitForever or negative = none).
std::int64_t wait_deadline(std::int64_t timeout_ns) {
  if (timeout_ns < 0) {
    return kNever;
  }
  const std::int64_t now = monotonic_ns();
  return timeout_ns > kNever - now ? kNever : now + timeout_ns;
}

// Waits on `cv` until `done()` or `deadline`; false on timeout.
template <typename Done>
bool wait_until(std::condition_variable& cv, std::unique_lock<std::mutex>& lock,
                std::int64_t deadline, const Done& done) {
  if (deadline == kNever) {
    cv.wait(lock, done);
    return true;
  }
  return cv.wait_until(lock, time_point(deadline), done);
}

constexpr std::size_t kMaxBarrierRecords = 256;
// A pool wait at quiescence (a transfer node waiting for converted buffers, a spill restore
// waiting for a buffer): how often its pool is checked again, and how long before the run
// fails as a stall.
constexpr std::int64_t kPoolPollNs = 1'000'000;
constexpr std::int64_t kPoolGraceNs = 1'000'000'000;

}  // namespace

// ---- Lifecycle calls ----

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then run id.
LogContext InstanceCore::log_context(std::size_t node, std::uint64_t run_id) const noexcept {
  LogContext context;
  context.graph = graph_.name();
  context.run_id = run_id;
  if (services_ != nullptr) {
    context.plan_run_id = services_->run_id();
    context.phase = services_->phase();
  }
  if (node != kNoIndex) {
    context.node = nodes_[node]->id;
  }
  return context;
}

const NodeRuntime* InstanceCore::node_runtime(std::string_view id) const noexcept {
  for (const auto& node : nodes_) {
    if (node->id == id) {
      return node.get();
    }
  }
  return nullptr;
}

namespace {

// The WarmupProgress event of node `id`.
Event warmup_event(const std::string& id, const WarmupInfo& info, const Status& error) {
  Event event;
  event.kind = EventKind::WarmupProgress;
  event.severity = info.state == WarmupState::Failed ? LogLevel::Warn : LogLevel::Info;
  event.component = "warmup";
  event.node = id;
  std::string text = "warmup " + std::string(warmup_state_name(info.state));
  if (info.fraction() >= 0.0) {
    text += " " + std::to_string(static_cast<int>(info.fraction() * 100.0)) + "% (" +
            std::to_string(info.done) + "/" + std::to_string(info.total) + ")";
  }
  if (info.estimated_ns > 0) {
    text += ", estimated " + milliseconds(info.estimated_ns);
  }
  event.message = std::move(text);
  event.error = error;
  event.warmup = info;
  return event;
}

}  // namespace

Status InstanceCore::report_warmup(std::string_view id, std::int64_t estimated_ns,
                                   bool has_progress, std::uint64_t done,
                                   std::uint64_t total) const {
  std::size_t n = 0;
  while (n < nodes_.size() && nodes_[n]->id != id) {
    ++n;
  }
  if (n == nodes_.size()) {
    return failed_precondition_error("node '" + std::string(id) + "': no such node instance");
  }
  WarmupTracker& tracker = nodes_[n]->warmup;
  WarmupInfo info;
  bool publish_now = false;
  const std::int64_t now = monotonic_ns();
  const Status status = has_progress
                            ? tracker.report_progress(done, total, now, info, publish_now)
                            : tracker.report_estimate(estimated_ns, now, info, publish_now);
  if (status.ok() && publish_now) {
    publish(warmup_event(nodes_[n]->id, info, {}), log_context(n, 0));
  }
  return status;
}

void InstanceCore::finish_warmup(std::size_t n, const Status& status) const {
  WarmupInfo info;
  if (nodes_[n]->warmup.end(status.ok(), monotonic_ns(), info)) {
    publish(warmup_event(nodes_[n]->id, info, status), log_context(n, 0));
  }
}

NumaPlacement InstanceCore::numa_placement(std::string_view id) const {
  for (const auto& node : nodes_) {
    if (node->id == id) {
      return node->domain != nullptr ? node->domain->numa_placement() : NumaPlacement{};
    }
  }
  return {};
}

void InstanceCore::report(const LogRecord& record, const LogContext& context,
                          Event* typed) const noexcept {
  detail::report(environment_.hooks.log_sink_or_default(), environment_.events.get(), record,
                 context, typed);
}

void InstanceCore::publish(Event event, const LogContext& context) const {
  if (environment_.events != nullptr && environment_.events->wants(event.kind)) {
    apply_context(context, event);
    environment_.events->publish(std::move(event));
  }
}

void InstanceCore::log(LogLevel level, std::string_view component, std::string_view message,
                       const LogContext& context, Event* typed) const noexcept {
  LogRecord record;
  record.level = level;
  record.component = component;
  record.message = message;
  report(record, context, typed);
}

Status InstanceCore::call_node(std::size_t n, std::string_view step, std::int64_t timeout_ns,
                               const std::function<Status()>& call) {
  if (timeout_ns <= 0) {
    return call();
  }
  struct Watch {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
  } watch;
  Node* node = nodes_[n]->node.get();
  const std::int64_t started = monotonic_ns();
  // Cooperative timeout: node code is never preempted; at the deadline the node is asked
  // to give up (on_cancel) and the call is still waited for.
  std::thread watchdog([&watch, node, deadline = saturating_add(started, timeout_ns)] {
    std::unique_lock lock(watch.mutex);
    if (!watch.cv.wait_until(lock, time_point(deadline), [&watch] { return watch.done; })) {
      lock.unlock();
      node->on_cancel();
    }
  });
  Status status = call();
  {
    const std::scoped_lock lock(watch.mutex);
    watch.done = true;
  }
  watch.cv.notify_all();
  watchdog.join();
  const std::int64_t elapsed = monotonic_ns() - started;
  if (elapsed <= timeout_ns) {
    return status;
  }
  std::string message = std::string(step) + " took " + milliseconds(elapsed) +
                        ", exceeding its timeout of " + milliseconds(timeout_ns);
  if (nodes_[n]->options.lifecycle.action == TimeoutAction::Warn) {
    log(LogLevel::Warn, nodes_[n]->id, message, log_context(n, 0));
    return status;
  }
  if (!status.ok()) {
    message += " (and returned " + status.to_string() + ")";
  }
  return {StatusCode::DeadlineExceeded, std::move(message)};
}

void InstanceCore::destroy_nodes() noexcept {
  std::thread controller;
  {
    const std::scoped_lock lock(mutex_);
    if (busy_ && mode_ != RunMode::SingleShot && run_active_) {
      // Abort: destruction does not wait for asynchronous handles held elsewhere.
      if (!cancelled()) {
        cancel_requested_ = true;
        fail_locked(Status(StatusCode::Aborted,
                           "graph '" + graph_.name() + "': the graph instance was destroyed"));
      }
      stop_mode_ = cancel_requested_ ? StopMode::Abort : stop_mode_;
      abort_deferred_ = true;
      notify_controller_locked();
    }
    controller = std::move(controller_);
  }
  if (controller.joinable()) {
    controller.join();
  }
  join_operations();
  for (const auto& node : nodes_) {
    if (node->dedicated) {
      node->domain->stop();
    }
  }
  destroy_nodes_reverse();
  // Drop factories, validators and the GraphRevision before ~GraphInstance() returns: an
  // engine worker finishing execute_activation() may still briefly hold InstanceCore, and
  // must not keep loaded plugins or modules (and their host threads) alive past destruction.
  for (const auto& node : nodes_) {
    node->factory = {};
    node->descriptor.validate_params = {};
  }
#ifdef FE_HAVE_DEBUG
  std::shared_ptr<DebugCore> attached;
  {
    const std::scoped_lock lock(mutex_);
    attached = debug_;
  }
  if (attached != nullptr) {
    detach_debug(attached.get());
  }
#endif
  std::shared_ptr<const GraphData> dropped_graph;
  {
    const std::scoped_lock lock(mutex_);
    dropped_graph = GraphAccess::release(graph_);
  }
}

Status InstanceCore::start_nodes() {
  for (const auto& node : nodes_) {
    if (node->threads != nullptr) {
      node->threads->begin_run();
    }
  }
  for (const std::size_t n : order_) {
    NodeRuntime& node = *nodes_[n];
    Status returned;
    const Status status =
        call_node(n, "start", node.options.lifecycle.start_ns, [this, &node, &returned] {
          LifecycleContext ctx(node.id, environment_.hooks, services_.get());
          ContextAccess::attach(ctx, this);
          returned = node.node->start(ctx);
          return returned;
        });
    // A start() that succeeded but overran its timeout started the node: it is stopped.
    node.started = returned.ok();
    if (!status.ok()) {
      Status error = lifecycle_error(n, "start", status);
      (void)stop_nodes(StopMode::Abort);
      return error;
    }
  }
  return {};
}

Status InstanceCore::stop_nodes(StopMode mode) {
  Status first;
  if (mode != StopMode::Graceful) {
    // Before stop(): also when no cancel reached notify_cancel() (a start() or a freeze
    // failed, a cancel during the freeze).
    for (const auto& node : nodes_) {
      if (node->threads != nullptr) {
        node->threads->request_run_stop();
      }
    }
  }
  for (const std::size_t n : order_) {
    NodeRuntime& node = *nodes_[n];
    if (!node.started) {
      continue;
    }
    node.started = false;
    const Status status = call_node(n, "stop", node.options.lifecycle.stop_ns, [this, &node, mode] {
      LifecycleContext ctx(node.id, environment_.hooks, services_.get());
      ContextAccess::attach(ctx, this);
      return node.node->stop(ctx, mode);
    });
    if (!status.ok() && first.ok()) {
      first = lifecycle_error(n, "stop", status);
    }
  }
  // Every node: one whose start() failed may have started threads too.
  for (const auto& node : nodes_) {
    if (node->threads != nullptr) {
      node->threads->end_run();
    }
  }
  return first;
}

void InstanceCore::notify_cancel() noexcept {
  for (const auto& node : nodes_) {
    node->node->on_cancel();
    if (node->threads != nullptr) {
      node->threads->request_run_stop();
    }
  }
}

// ---- Run state ----

void InstanceCore::set_state_locked(RunState state, const Status& error) {
  if (state_ == state) {
    return;
  }
  state_ = state;
  state_cv_.notify_all();
  if (environment_.events == nullptr || !environment_.events->wants(EventKind::RunStateChanged)) {
    return;
  }
  Event event;
  event.kind = EventKind::RunStateChanged;
  event.severity =
      state == RunState::Failed || state == RunState::Aborted ? LogLevel::Warn : LogLevel::Info;
  event.component = "run";
  event.run_state = state;
  event.run_mode = mode_;
  event.error = error;
  event.message = "graph '" + graph_.name() + "' run " + std::to_string(run_id_) + " (" +
                  std::string(run_mode_name(mode_)) + ") " + std::string(run_state_name(state));
  if (!error.ok()) {
    event.message += ": " + error.to_string();
  }
  LogContext context = log_context(kNoIndex, run_id_);
  context.config_epoch = config_epoch_;
  publish(std::move(event), context);
}

void InstanceCore::notify_controller_locked() {
  ++events_;
  idle_.notify_all();
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
void InstanceCore::set_deadline_locked(std::size_t node, std::int64_t deadline) {
  nodes_[node]->deadline = deadline;
  if (deadline < wake_at_) {
    notify_controller_locked();
  }
}

std::int64_t InstanceCore::earliest_deadline_locked() const {
  std::int64_t earliest = kNever;
  for (const auto& node : nodes_) {
    earliest = std::min(earliest, node->deadline);
  }
  return earliest;
}

void InstanceCore::fire_timers_locked(std::int64_t now) {
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    if (nodes_[n]->deadline <= now) {
      nodes_[n]->deadline = kNever;
      mark_dirty_locked(n);
    }
  }
  drain_locked();
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): time, then two outputs.
void InstanceCore::fire_activation_timeouts_locked(std::int64_t now,
                                                   std::vector<std::size_t>& cancel,
                                                   std::vector<std::string>& warnings) {
  while (!timed_.empty() && timed_.begin()->first <= now) {
    ActivationState& state = *timed_.begin()->second;
    timed_.erase(timed_.begin());
    state.deadline = kNever;
    ++activation_timeouts_;
    const NodeRuntime& node = *nodes_[state.node];
    const bool flush = state.kind == ActivationKind::Flush;
    const bool fail_run =
        flush && node.options.lifecycle.flush_ns > 0
            ? node.options.lifecycle.action == TimeoutAction::Fail
            : node.options.activation_timeout_policy == ActivationTimeoutPolicy::FailRun;
    const std::int64_t timeout = flush && node.options.lifecycle.flush_ns > 0
                                     ? node.options.lifecycle.flush_ns
                                     : node.options.activation_timeout_ns;
    const std::string what = std::string(flush ? "flush" : "activation") +
                             " exceeded its timeout of " + milliseconds(timeout);
    cancel.push_back(state.node);
    if (state.deferred && state.process_returned && !state.completed) {
      // Exactly one outcome: the engine completes the activation; the handle's later
      // complete() returns false and its emits fail.
      state.completed = true;
      state.engine_finished.store(true, std::memory_order_release);
      if (fail_run) {
        finalize_locked(state, Status(StatusCode::DeadlineExceeded, what));
      } else {
        warnings.push_back(node.id + ": " + what + "; the activation was dropped");
        finalize_locked(state, {});
      }
    } else if (fail_run) {
      // process() still runs: the run fails now; a deferred part is completed by the
      // engine once process() returns.
      state.overdue = true;
      fail_locked(annotate(state.node, "timed out", Status(StatusCode::DeadlineExceeded, what)));
    } else {
      // process()/flush() is still running and cannot be dropped; a deferred part is
      // dropped as soon as process() returns (see execute()).
      --activation_timeouts_;
      state.overdue = true;
      state.overdue_counts = true;
      warnings.push_back(node.id + ": " + what + "; still running");
    }
  }
}

void InstanceCore::abort_deferred_locked() {
  const std::vector<ActivationState*> open(open_deferred_.begin(), open_deferred_.end());
  for (ActivationState* state : open) {
    if (!state->completed) {
      state->completed = true;
      state->engine_finished.store(true, std::memory_order_release);
      finalize_locked(*state, Status(StatusCode::Aborted, "run aborted"));
    }
  }
}

void InstanceCore::escalate_stop_locked() {
  stop_deadline_ = kNever;
  cancel_requested_ = true;
  stop_mode_ = escalate_to_;
  abort_deferred_ = escalate_to_ == StopMode::Abort;
  const std::string message = "graph '" + graph_.name() +
                              "': graceful stop did not finish within " +
                              milliseconds(stop_timeout_ns_) + "; escalated to " +
                              std::string(stop_mode_name(escalate_to_));
  fail_locked(Status(escalate_to_ == StopMode::Abort ? StatusCode::Aborted : StatusCode::Cancelled,
                     message));
}

std::size_t InstanceCore::clear_groups_locked() {
  std::size_t discarded = 0;
  for (const auto& node : nodes_) {
    for (const auto& group : node->groups) {
      discarded += group->clear();
    }
    if (node->parked != nullptr) {
      discarded += node->parked->consumed;
      node->parked.reset();
    }
    node->deadline = kNever;
  }
  return discarded;
}

// ---- Stalls and the end of input at quiescence ----

void InstanceCore::report_unresolved_stall_locked() {
  if (!cancelled()) {
    // Ending the consumer's input did not drain an edge that was already stalled before
    // (e.g. its consumer is itself backpressured): report the stall.
    for (const std::size_t e : exempt_edges_) {
      if (edges_[e]->staged() > 0) {
        fail_locked(Status(StatusCode::Aborted,
                           "run stalled: " + std::to_string(edges_[e]->staged()) +
                               " packet(s) held by backpressure on edge '" + edges_[e]->id() +
                               "' whose consumer '" + nodes_[edge_consumer_[e]]->id +
                               "' cannot form an activation"));
        break;
      }
    }
  }
  exempt_edges_.clear();
}

bool InstanceCore::resolves_at_end_locked(std::size_t edge) const {
  const std::size_t port = edge_consumer_port_[edge];
  for (const auto& group : nodes_[edge_consumer_[edge]]->groups) {
    for (std::size_t local = 0; local < group->port_count(); ++local) {
      if (group->node_port(local) == port) {
        return group->config().missing != MissingPolicy::Wait;
      }
    }
  }
  return false;
}

void InstanceCore::detect_stall_locked() {
  for (const auto& node : nodes_) {
    if (!node->is_source || node->source_done || stopping_ || node->phase != NodePhase::Active) {
      continue;
    }
    std::string reason = "run stalled: source node '" + node->id + "' cannot make progress";
    for (const auto& port : node->output_edges) {
      for (const std::size_t e : port) {
        if (!edges_[e]->accepts_activation()) {
          reason += ": edge '" + edges_[e]->id() + "' is full (" +
                    std::string(queue_full_policy_name(edges_[e]->options().policy)) +
                    ") and its consumer '" + nodes_[edge_consumer_[e]]->id +
                    "' cannot form an activation";
          fail_locked(Status(StatusCode::Aborted, reason));
          return;
        }
      }
    }
    fail_locked(Status(StatusCode::Aborted, reason));
    return;
  }
  for (std::size_t e = 0; e < edges_.size(); ++e) {
    // An edge into a group that resolves incomplete matches at the end of input (missing
    // policy other than Wait) is drained when the consumer's input is ended.
    if (edges_[e]->staged() > 0 && resolves_at_end_locked(e)) {
      exempt_edges_.push_back(e);  // re-checked once the run ended
      continue;
    }
    if (edges_[e]->staged() > 0) {
      fail_locked(Status(StatusCode::Aborted,
                         "run stalled: " + std::to_string(edges_[e]->staged()) +
                             " packet(s) held by backpressure on edge '" + edges_[e]->id() +
                             "' whose consumer '" + nodes_[edge_consumer_[e]]->id +
                             "' cannot form an activation"));
      return;
    }
  }
}

bool InstanceCore::poll_pool_waits_locked(std::int64_t now, PoolWaits& waits) {
  bool changed = false;
  for (const std::size_t n : transfer_nodes_) {
    const NodeRuntime& node = *nodes_[n];
    if (!node.pool_wait) {
      continue;
    }
    // A buffer may have been released outside an activation (a packet dropped by an edge
    // or Input Group, one a recorder or the output callback kept): then the node goes on.
    const Result<bool> room = transfer_room_locked(n);
    if (room.ok() && !*room) {
      waits.transfer = waits.transfer != nullptr ? waits.transfer : &node;
      continue;
    }
    mark_dirty_locked(n);
    changed = true;
  }
  waits.edge = retry_restores_locked(now, changed);
  if (changed) {
    drain_locked();
  }
  return changed;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): time, then outputs.
bool InstanceCore::pool_stall_locked(std::int64_t now, const PoolWaits& waits, std::int64_t& wake,
                                     LoopStep& step) {
  if (waits.transfer == nullptr && waits.edge == nullptr) {
    pool_stall_since_ = kNever;
    return false;
  }
  pool_stall_since_ = std::min(pool_stall_since_, now);
  if (now - pool_stall_since_ < kPoolGraceNs) {
    wake = std::min(wake, saturating_add(now, kPoolPollNs));
    step = LoopStep::Wait;
    return true;
  }
  if (draining_) {
    return false;  // Drained, like a node behind a full Block edge
  }
  fail_locked(pool_stall_error(waits.transfer, waits.edge));
  step = LoopStep::Again;
  return true;
}

const EdgeQueue* InstanceCore::retry_restores_locked(std::int64_t now, bool& changed) {
  const EdgeQueue* starved = nullptr;
  for (const std::size_t e : spill_edges_) {
    if (!edges_[e]->restore_waiting()) {
      continue;
    }
    if (retry_restore_locked(e, now)) {
      changed = true;
    } else {
      starved = starved != nullptr ? starved : edges_[e].get();
    }
  }
  return starved;
}

Status InstanceCore::pool_stall_error(const NodeRuntime* waiting, const EdgeQueue* starved) {
  const std::string held =
      " for " + milliseconds(kPoolGraceNs) + " while nothing else in the graph could run; ";
  if (waiting != nullptr) {
    return {StatusCode::Aborted, "run stalled: transfer node '" + waiting->id +
                                     "' waits for a converted buffer, but every buffer of its " +
                                     transfer_pool_text(waiting->node.get()) + " stayed in use" +
                                     held + "raise max_blocks or bound what the consumers keep"};
  }
  return {StatusCode::Aborted, "run stalled: edge '" + starved->id() +
                                   "' waits to restore a spilled packet, but its restore pool '" +
                                   starved->restore_pool_name() + "' had no free buffer for it" +
                                   held +
                                   "give EngineOptions::spill_pool more max_blocks or bound what "
                                   "the consumers keep"};
}

void InstanceCore::force_next_locked() {
  for (const std::size_t n : order_) {
    NodeRuntime& node = *nodes_[n];
    if (node.phase == NodePhase::Finished) {
      continue;
    }
    if (node.forced_end) {
      // Forced already and quiescent, yet unfinished: should not happen (a forced node
      // flushes even under backpressure); finish it rather than hang.
      finish_node_locked(n);
    } else {
      // End of input for this node: every node before it in lifecycle order finished. Its
      // remaining input is dropped, so no pending barrier can complete consistently.
      abort_barriers_locked("the input of node '" + node.id + "' was ended at quiescence");
      node.forced_end = true;
      for (const auto& group : node.groups) {
        group->close();
      }
      mark_dirty_locked(n);
    }
    drain_locked();
    return;
  }
}

// ---- The control loop ----

bool InstanceCore::apply_timeouts(std::unique_lock<std::mutex>& lock, std::int64_t now) {
  std::vector<std::size_t> cancel;
  std::vector<std::string> warnings;
  fire_activation_timeouts_locked(now, cancel, warnings);
  if (cancel.empty() && warnings.empty()) {
    return false;
  }
  const LogContext context = log_context(kNoIndex, run_id_);
  lock.unlock();
  for (const std::string& warning : warnings) {
    log(LogLevel::Warn, graph_.name(), warning, context);
  }
  for (const std::size_t n : cancel) {
    nodes_[n]->node->on_cancel();
  }
  lock.lock();
  return true;
}

InstanceCore::LoopStep InstanceCore::step_ending(std::unique_lock<std::mutex>& lock) {
  if (!cancel_notified_) {
    cancel_notified_ = true;
    lock.unlock();
    notify_cancel();
    lock.lock();
    return LoopStep::Again;
  }
  if (aborting_locked()) {
    abort_deferred_locked();
  }
  return in_flight_ == 0 ? LoopStep::Exit : LoopStep::Wait;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): lock, time, then output.
InstanceCore::LoopStep InstanceCore::step_running(std::unique_lock<std::mutex>& lock,
                                                  std::int64_t now, std::int64_t& wake) {
  if (stop_deadline_ <= now) {
    escalate_stop_locked();
    return LoopStep::Again;
  }
  if (on_progress_ && now >= next_progress_ns_) {
    next_progress_ns_ = saturating_add(now, progress_interval_ns_);
    const RunProgress progress = progress_locked(now);
    lock.unlock();
    on_progress_(progress);
    lock.lock();
    return LoopStep::Again;
  }
  const std::int64_t timers = earliest_deadline_locked();
  if (timers <= now) {
    fire_timers_locked(now);
    return LoopStep::Again;
  }
  wake = std::min({wake, timers, stop_deadline_, on_progress_ ? next_progress_ns_ : kNever});
  if (paused_ ||
#ifdef FE_HAVE_DEBUG
      debug_holds_ != 0 ||
#endif
      in_flight_ != 0 || timers != kNever) {
    pool_stall_since_ = kNever;
  }
  if (paused_) {
    if (in_flight_ == 0 && state_ == RunState::Pausing) {
      set_state_locked(RunState::Paused);
    }
    return LoopStep::Wait;
  }
#ifdef FE_HAVE_DEBUG
  if (debug_holds_ != 0) {
    return LoopStep::Wait;  // a debug stop holds a node: not quiescent, not stalled
  }
#endif
  // Pool waits are re-evaluated on every pass, not only at quiescence: a holder outside the
  // graph may release a buffer while an activation runs or an Input Group timer is pending,
  // and the waiting packet must not miss its match meanwhile.
  PoolWaits waits;
  if (poll_pool_waits_locked(now, waits)) {
    pool_stall_since_ = kNever;
    return LoopStep::Again;
  }
  if (in_flight_ != 0 || timers != kNever) {
    if (waits.transfer != nullptr || waits.edge != nullptr) {
      wake = std::min(wake, saturating_add(now, kPoolPollNs));
    }
    return LoopStep::Wait;
  }
  // Quiescent: nothing in flight and no Input Group timer pending.
  if (finished_nodes_ == nodes_.size()) {
    return LoopStep::Exit;
  }
  LoopStep step = LoopStep::Again;
  if (pool_stall_locked(now, waits, wake, step)) {
    return step;
  }
  if (draining_) {
    if (state_ == RunState::Draining) {
      set_state_locked(RunState::Drained);
    }
    return LoopStep::Wait;
  }
  if (!forcing_) {
    // Sources that cannot make progress are a stall; otherwise end the input of the nodes
    // still waiting for it, one at a time in lifecycle order.
    forcing_ = true;
    detect_stall_locked();
  } else {
    force_next_locked();
  }
  return LoopStep::Again;
}

void InstanceCore::control_loop(std::unique_lock<std::mutex>& lock) {
  for (;;) {
    const std::int64_t now = monotonic_ns();
    if (apply_timeouts(lock, now)) {
      continue;
    }
    std::int64_t wake = timed_.empty() ? kNever : timed_.begin()->first;
    const LoopStep step = cancelled() ? step_ending(lock) : step_running(lock, now, wake);
    if (step == LoopStep::Exit) {
      return;
    }
    if (step == LoopStep::Again) {
      continue;
    }
    const std::uint64_t events = events_;
    wake_at_ = wake;
    (void)wait_until(idle_, lock, wake, [this, events] { return events_ != events; });
    wake_at_ = kNever;
  }
}

// ---- Running ----

Status InstanceCore::begin_run_locked(RunMode mode,
                                      std::map<std::string, std::vector<Packet>>& inputs,
                                      std::size_t max_output_packets) {
  if (shutdown_) {
    return failed_precondition_error("graph '" + graph_.name() + "': the engine was destroyed");
  }
  if (busy_) {
    return failed_precondition_error("graph '" + graph_.name() + "': a run is already active");
  }
  if (reconfiguring_) {
    return failed_precondition_error("graph '" + graph_.name() +
                                     "': a Warm configuration update is being applied");
  }
  for (const auto& entry : inputs) {
    const auto& bindings = graph_.inputs();
    if (std::none_of(bindings.begin(), bindings.end(), [&](const GraphPortBinding& binding) {
          return binding.name == entry.first;
        })) {
      return invalid_argument_error("graph '" + graph_.name() + "' has no input named '" +
                                    entry.first + "'");
    }
  }
  // Reserve the instance. Nothing is dispatched until the nodes started, but stop and
  // cancel requests from now on are recorded.
  busy_ = true;
  run_active_ = true;
  dispatching_ = false;
  run_id_ = next_run_id();
  mode_ = mode;
  run_started_ns_ = monotonic_ns();
  run_status_ = Status();
  terminated_.store(false, std::memory_order_release);
  cancel_notified_ = false;
  cancel_requested_ = false;
  stop_mode_ = StopMode::Immediate;
  abort_deferred_ = false;
  paused_ = false;
  draining_ = false;
  stopping_ = false;
  stop_deadline_ = kNever;
  forcing_ = false;
  pool_stall_since_ = kNever;
  finished_nodes_ = 0;
  activations_ = 0;
  unconsumed_ = 0;
  activation_timeouts_ = 0;
  source_packets_ = 0;
  sink_packets_ = 0;
  first_output_ns_ = 0;
  last_output_ns_ = 0;
  next_barrier_ = 0;
  barriers_.clear();
  exempt_edges_.clear();
#ifdef FE_HAVE_DEBUG
  debug_tainted_ = false;
#endif
  result_ready_ = false;
  result_ = RunResult{};
  pending_inputs_ = std::move(inputs);
  for (const auto& node : nodes_) {
    node->source_done = false;
    node->phase = NodePhase::Active;
    node->forced_end = false;
    node->pool_wait = false;
    node->open_input_edges = node->input_edge_count;
    node->pending_watermark = kNoWatermark;
    node->forwarded_watermark = kNoWatermark;
    node->aligning_barrier = 0;
    node->checkpoint_hold = false;
    node->barrier_packet.reset();
    node->aligned_edges = 0;
    node->barrier_group = 0;
    node->pending_barriers.clear();
    node->emitted = 0;
    node->has_position = false;
    node->position = SourcePosition{};
#ifdef FE_HAVE_DEBUG
    node->debug_step = 0;
    node->debug_pass = false;
#endif
  }
  for (EdgeControl& control : edge_control_) {
    control = EdgeControl{};
  }
  for (const std::size_t n : output_nodes_) {
    auto& output = *nodes_[n]->graph_output;
    output.collected.clear();
    output.limit = max_output_packets;
    output.callback = &on_output_;
  }
  set_state_locked(RunState::Starting);
  if (services_ != nullptr && services_->cancel_requested()) {
    // The Run canceled this phase attempt before its graph run began.
    cancel_requested_ = true;
    stop_mode_ = StopMode::Immediate;
    fail_locked(Status(StatusCode::Cancelled, "graph '" + graph_.name() + "': run cancelled"));
  }
  return {};
}

RunResult InstanceCore::run_body() {
  const std::int64_t started_ns = monotonic_ns();
  const Status start_status = start_nodes();
  std::unique_lock lock(mutex_);
  if (!start_status.ok()) {
    run_active_ = false;
    for (const std::size_t n : output_nodes_) {
      nodes_[n]->graph_output->callback = nullptr;
    }
    on_output_ = nullptr;
    on_progress_ = nullptr;
    RunResult result;
    result.status = start_status;
    result.state = RunState::Failed;
    result.mode = mode_;
    result.stop_mode = StopMode::Abort;
    result.stats.run_id = run_id_;
    pending_inputs_.clear();
    abort_barriers_locked("the run failed to start");
    apply_all_config_locked();  // effect boundaries of the run that never ran
    set_state_locked(RunState::Failed, start_status);
    result.progress = progress_locked(monotonic_ns());
    return release_run_locked(std::move(result));
  }
  for (std::size_t i = 0; i < input_nodes_.size(); ++i) {
    auto& input = *nodes_[input_nodes_[i]]->graph_input;
    input.pending.clear();
    const auto it = pending_inputs_.find(graph_.inputs()[i].name);
    if (it != pending_inputs_.end()) {
      for (Packet& packet : it->second) {
        input.pending.push_back(std::move(packet));
      }
    }
    nodes_[input_nodes_[i]]->source_done = input.pending.empty();
  }
  pending_inputs_.clear();
  dispatching_ = true;
  if (state_ == RunState::Starting) {
    if (cancelled() || stopping_) {
      set_state_locked(RunState::Stopping);
    } else if (paused_) {
      set_state_locked(RunState::Pausing);
    } else if (draining_) {
      set_state_locked(RunState::Draining);
    } else {
      set_state_locked(RunState::Running);
    }
  }
  if (on_progress_) {
    next_progress_ns_ = saturating_add(monotonic_ns(), progress_interval_ns_);
  }
  mark_all_dirty_locked();
  drain_locked();
  control_loop(lock);
  if (forcing_) {
    report_unresolved_stall_locked();
  }
  return end_run(lock, started_ns);
}

RunResult InstanceCore::end_run(std::unique_lock<std::mutex>& lock, std::int64_t started_ns) {
  // Wind down: no admissions after this point, and nothing is in flight.
#ifdef FE_HAVE_DEBUG
  if (debug_ != nullptr) {
    debug_release_all_locked();
  }
#endif
  dispatching_ = false;
  run_active_ = false;
  const std::int64_t now = monotonic_ns();
  for (const auto& edge : edges_) {
    unconsumed_ += edge->clear(now);
  }
  unconsumed_ += clear_groups_locked();
  RunResult result;
  for (std::size_t i = 0; i < output_nodes_.size(); ++i) {
    auto& output = *nodes_[output_nodes_[i]]->graph_output;
    if (!on_output_) {
      result.outputs[graph_.outputs()[i].name] = std::move(output.collected);
    }
    output.collected.clear();
    output.callback = nullptr;
  }
  for (const std::size_t n : input_nodes_) {
    auto& input = *nodes_[n]->graph_input;
    unconsumed_ += input.pending.size();
    input.pending.clear();
  }
  timed_.clear();
  open_deferred_.clear();
  abort_barriers_locked(run_status_.ok() ? std::string("the run ended")
                                         : "the run ended: " + run_status_.to_string());
  // Nodes that have not reached their effect boundary switch now (flowengine/config.h).
  apply_all_config_locked();
  Status status = run_status_;
  // The stop mode follows why the run ended, not the status code: a node may fail with
  // a Cancelled-coded status without anyone stopping the run.
  StopMode mode = StopMode::Graceful;
  RunState final_state = RunState::Completed;
  if (cancel_requested_) {
    mode = stop_mode_;
    final_state = stop_mode_ == StopMode::Abort ? RunState::Aborted : RunState::Cancelled;
  } else if (!status.ok()) {
    mode = StopMode::Abort;
    final_state = RunState::Failed;
  }
  set_state_locked(RunState::Stopping);
  // A Warm config update applying now runs node code: stop the nodes after it.
  state_cv_.wait(lock, [this] { return !warm_applying_; });
  lock.unlock();
  if (status.ok() && freeze_requested()) {
    // The run drained: freeze the stateful nodes for Finalize before they are stopped.
    status = freeze();
    if (!status.ok()) {
      // As above: why the freeze ended, not the status code (a node may return Cancelled).
      const bool cancelled = services_->cancel_requested();
      mode = cancelled ? StopMode::Immediate : StopMode::Abort;
      final_state = cancelled ? RunState::Cancelled : RunState::Failed;
    }
  }
  const Status stop_status = stop_nodes(mode);
  lock.lock();
  if (status.ok() && !stop_status.ok()) {
    status = stop_status;
    final_state = RunState::Failed;
  }
  result.status = status;
  result.mode = mode_;
  result.stop_mode = mode;
  result.stats.run_id = run_id_;
  result.stats.activations = activations_;
  result.stats.unconsumed_packets = unconsumed_;
  result.stats.activation_timeouts = activation_timeouts_;
  result.stats.duration_ns = monotonic_ns() - started_ns;
#ifdef FE_HAVE_DEBUG
  result.stats.debug_tainted = debug_tainted_;
#endif
  set_state_locked(final_state, status);
  result.state = final_state;
  result.progress = progress_locked(monotonic_ns());
  on_output_ = nullptr;
  on_progress_ = nullptr;
  // Release the reservation only now: Stop must not overlap the next run's Start.
  return release_run_locked(std::move(result));
}

RunResult InstanceCore::release_run_locked(RunResult result) {
  busy_ = false;
  state_cv_.notify_all();
  if (mode_ == RunMode::SingleShot) {
    return result;  // returned by run_single_shot
  }
  // Published with the release, so wait() never sees a released run without its result.
  result_ = std::move(result);
  result_ready_ = true;
  return {};
}

Result<SingleShotResult> InstanceCore::run_single_shot(SingleShotRequest request) {
  {
    const std::scoped_lock lock(mutex_);
    // Only once reserved: a refused call must not touch an active run's callbacks.
    FE_RETURN_IF_ERROR(
        begin_run_locked(RunMode::SingleShot, request.inputs, request.max_output_packets));
    on_output_ = nullptr;
    on_progress_ = nullptr;
  }
  RunResult run = run_body();
  if (!run.status.ok()) {
    return run.status;  // outputs are released here
  }
  SingleShotResult result;
  result.outputs = std::move(run.outputs);
  result.stats = run.stats;
  return result;
}

void InstanceCore::run_controller() {
  (void)run_body();  // the result is published for wait()
}

Status InstanceCore::start(RunOptions options) {
  if (options.mode == RunMode::SingleShot) {
    return invalid_argument_error("graph '" + graph_.name() +
                                  "': start() runs FiniteBatch or ContinuousStream; use "
                                  "run_single_shot() for SingleShot");
  }
  if (options.on_progress && options.progress_interval_ns <= 0) {
    return invalid_argument_error("graph '" + graph_.name() +
                                  "': progress_interval_ns must be positive");
  }
  if (options.max_pending_barriers == 0) {
    return invalid_argument_error("graph '" + graph_.name() +
                                  "': max_pending_barriers must be at least 1");
  }
  std::unique_lock lock(mutex_);
  // Join the previous run's control thread (its run is over). Another start() may win the
  // race meanwhile, so re-check after every join.
  while (!busy_ && controller_.joinable()) {
    std::thread previous = std::move(controller_);
    lock.unlock();
    previous.join();
    lock.lock();
  }
  OutputCallback on_output = std::move(options.on_output);
  ProgressCallback on_progress = std::move(options.on_progress);
  FE_RETURN_IF_ERROR(begin_run_locked(options.mode, options.inputs, options.max_output_packets));
  on_output_ = std::move(on_output);
  on_progress_ = std::move(on_progress);
  progress_interval_ns_ = options.progress_interval_ns;
  max_pending_barriers_ = options.max_pending_barriers;
  controller_ = std::thread([this] { run_controller(); });
  return {};
}

// ---- Run control API ----

bool InstanceCore::control_api_ready_locked(Status& error, std::string_view what) const {
  if (!busy_ || !run_active_) {
    error = failed_precondition_error("graph '" + graph_.name() + "': " + std::string(what) +
                                      ": no run is active");
    return false;
  }
  if (mode_ == RunMode::SingleShot) {
    error = failed_precondition_error("graph '" + graph_.name() + "': " + std::string(what) +
                                      " does not apply to a SingleShot run");
    return false;
  }
  if (cancelled()) {
    error = failed_precondition_error("graph '" + graph_.name() + "': " + std::string(what) +
                                      ": the run is ending");
    return false;
  }
  return true;
}

Status InstanceCore::pause() {
  const std::scoped_lock lock(mutex_);
  Status error;
  if (!control_api_ready_locked(error, "pause")) {
    return error;
  }
  if (reconfiguring_) {
    return failed_precondition_error("graph '" + graph_.name() +
                                     "': pause: a Warm configuration "
                                     "update is pausing the run");
  }
  if (stopping_) {
    return failed_precondition_error("graph '" + graph_.name() + "': pause: the run is stopping");
  }
  if (paused_) {
    return {};
  }
  paused_ = true;
  draining_ = false;
  if (state_ != RunState::Starting) {
    set_state_locked(RunState::Pausing);
  }
  notify_controller_locked();
  return {};
}

Status InstanceCore::resume() {
  const std::scoped_lock lock(mutex_);
  Status error;
  if (!control_api_ready_locked(error, "resume")) {
    return error;
  }
  if (reconfiguring_) {
    return failed_precondition_error("graph '" + graph_.name() +
                                     "': resume: a Warm configuration "
                                     "update is pausing the run");
  }
  if (stopping_) {
    return failed_precondition_error("graph '" + graph_.name() + "': resume: the run is stopping");
  }
  paused_ = false;
  draining_ = false;
  if (state_ != RunState::Starting) {
    set_state_locked(RunState::Running);
  }
  mark_all_dirty_locked();
  drain_locked();
  notify_controller_locked();
  return {};
}

Status InstanceCore::drain() {
  const std::scoped_lock lock(mutex_);
  Status error;
  if (!control_api_ready_locked(error, "drain")) {
    return error;
  }
  if (reconfiguring_) {
    return failed_precondition_error("graph '" + graph_.name() +
                                     "': drain: a Warm configuration "
                                     "update is pausing the run");
  }
  if (stopping_) {
    return failed_precondition_error("graph '" + graph_.name() + "': drain: the run is stopping");
  }
  paused_ = false;
  draining_ = true;
  if (state_ != RunState::Starting && state_ != RunState::Drained) {
    set_state_locked(RunState::Draining);
  }
  mark_all_dirty_locked();
  drain_locked();
  notify_controller_locked();
  return {};
}

Status InstanceCore::stop(const StopRequest& request) {
  const std::scoped_lock lock(mutex_);
  if (!busy_ || !run_active_) {
    return failed_precondition_error("graph '" + graph_.name() + "': stop: no run is active");
  }
  if (mode_ == RunMode::SingleShot) {
    return failed_precondition_error("graph '" + graph_.name() +
                                     "': stop does not apply to a SingleShot run (use cancel)");
  }
  if (request.timeout_ns < 0 ||
      (request.mode == StopMode::Graceful && request.escalate_to == StopMode::Graceful)) {
    return invalid_argument_error("graph '" + graph_.name() +
                                  "': stop: the timeout must not be negative and a graceful "
                                  "stop escalates to Immediate or Abort");
  }
  if (cancelled()) {
    // Already ending; an Abort may still replace an Immediate stop (a failed run already
    // ends with Abort).
    if (request.mode == StopMode::Abort && !abort_deferred_) {
      abort_deferred_ = true;
      if (cancel_requested_) {
        stop_mode_ = StopMode::Abort;
        run_status_ = Status(StatusCode::Aborted, "graph '" + graph_.name() + "': run aborted");
      }
      notify_controller_locked();
    }
    return {};
  }
  if (request.mode == StopMode::Graceful) {
    const std::int64_t now = monotonic_ns();
    if (!stopping_) {
      stopping_ = true;
#ifdef FE_HAVE_DEBUG
      debug_stop_hook_locked();  // the graceful stop must be able to drain
#endif
      paused_ = paused_ && reconfiguring_;  // a Warm update unpauses once nodes applied
      draining_ = false;
      escalate_to_ = request.escalate_to;
      if (state_ != RunState::Starting) {
        set_state_locked(RunState::Stopping);
      }
    }
    if (request.timeout_ns > 0 && saturating_add(now, request.timeout_ns) < stop_deadline_) {
      stop_deadline_ = saturating_add(now, request.timeout_ns);
      stop_timeout_ns_ = request.timeout_ns;
      escalate_to_ = request.escalate_to;
    }
    mark_all_dirty_locked();
    drain_locked();
    notify_controller_locked();
    return {};
  }
  cancel_requested_ = true;
  stop_mode_ = request.mode;
  abort_deferred_ = request.mode == StopMode::Abort;
  fail_locked(request.mode == StopMode::Abort
                  ? Status(StatusCode::Aborted, "graph '" + graph_.name() + "': run aborted")
                  : Status(StatusCode::Cancelled, "graph '" + graph_.name() + "': run stopped"));
  return {};
}

void InstanceCore::cancel() noexcept {
  const std::scoped_lock lock(mutex_);
  if (run_active_ && !cancelled()) {
    cancel_requested_ = true;
    stop_mode_ = StopMode::Immediate;
    fail_locked(Status(StatusCode::Cancelled, "graph '" + graph_.name() + "': run cancelled"));
  }
  if (freezing_) {
    // A Finalize freeze call (the run already drained): its watcher calls on_cancel().
    freeze_cancel_ = true;
    state_cv_.notify_all();
  }
}

void InstanceCore::shutdown_for_engine() noexcept {
  std::unique_lock lock(mutex_);
  shutdown_ = true;
  if (run_active_ && !cancelled()) {
    cancel_requested_ = true;
    stop_mode_ = StopMode::Immediate;
    fail_locked(
        Status(StatusCode::Cancelled, "graph '" + graph_name_ + "': the engine is shutting down"));
  }
  idle_.wait(lock, [this] { return in_flight_ == 0; });
}

RunState InstanceCore::state() const {
  const std::scoped_lock lock(mutex_);
  return state_;
}

Result<RunState> InstanceCore::wait_for_state(RunState target, std::int64_t timeout_ns) {
  std::unique_lock lock(mutex_);
  const std::int64_t deadline = wait_deadline(timeout_ns);
  // A terminal state other than the target only counts once its run released the
  // instance (a new run may be starting).
  const auto settled = [this, target] {
    return state_ == target || (is_terminal(state_) && !busy_);
  };
  if (!wait_until(state_cv_, lock, deadline, settled)) {
    return Status(StatusCode::DeadlineExceeded,
                  "graph '" + graph_.name() + "': state " + std::string(run_state_name(state_)) +
                      " after waiting for " + std::string(run_state_name(target)));
  }
  if (state_ != target) {
    return failed_precondition_error("graph '" + graph_.name() + "': the run ended in state " +
                                     std::string(run_state_name(state_)) + ", not " +
                                     std::string(run_state_name(target)));
  }
  return target;
}

Result<RunResult> InstanceCore::wait(std::int64_t timeout_ns) {
  std::thread finished;
  RunResult result;
  {
    std::unique_lock lock(mutex_);
    const bool running = busy_ && mode_ != RunMode::SingleShot;
    if (!result_ready_ && !running) {
      return failed_precondition_error("graph '" + graph_.name() + "': no run result to wait for");
    }
    // The run this call waits for: another waiter may collect its result first, or a new
    // run may replace it; neither may leave this call waiting forever.
    const std::uint64_t target = run_id_;
    const std::int64_t deadline = wait_deadline(timeout_ns);
    const auto settled = [this, target] { return run_id_ != target || result_ready_ || !busy_; };
    if (!wait_until(state_cv_, lock, deadline, settled)) {
      return Status(
          StatusCode::DeadlineExceeded,
          "graph '" + graph_.name() + "': the run is still " + std::string(run_state_name(state_)));
    }
    if (!result_ready_ || result_.stats.run_id != target) {
      return failed_precondition_error("graph '" + graph_.name() +
                                       "': the run's result was collected by another wait() or "
                                       "discarded by a new run");
    }
    result_ready_ = false;
    result = std::move(result_);
    result_ = RunResult{};
    if (!busy_) {
      finished = std::move(controller_);
    }
  }
  if (finished.joinable()) {
    finished.join();  // its run is over: it only returns
  }
  return result;
}

RunProgress InstanceCore::progress_locked(std::int64_t now) const {
  RunProgress progress;
  progress.run_id = run_id_;
  progress.mode = mode_;
  progress.state = state_;
  progress.elapsed_ns = run_started_ns_ == 0 ? 0 : now - run_started_ns_;
  progress.activations = activations_;
  progress.source_packets = source_packets_;
  progress.sink_packets = sink_packets_;
  progress.first_output_ns = first_output_ns_;
  progress.last_output_ns = last_output_ns_;
  progress.finished_nodes = finished_nodes_;
  progress.nodes = nodes_.size();
  progress.config_epoch = config_epoch_;
  progress.membership_epoch = membership_epoch_;
#ifdef FE_HAVE_DEBUG
  progress.debug_tainted = debug_tainted_;
  progress.debug_stops = debug_holds_;
#endif
  double done = 0.0;
  double total = 0.0;
  for (const std::size_t n : sources_) {
    const NodeRuntime& node = *nodes_[n];
    SourceProgress source;
    source.node = node.id;
    source.recovery = node.descriptor.source_recovery;
    source.done = node.phase != NodePhase::Active || node.source_done;
    source.emitted = node.emitted;
    source.has_position = node.has_position;
    source.position = node.position;
    if (node.has_position && node.position.total > 0) {
      const std::uint64_t consumed =
          node.descriptor.source_recovery == SourceRecovery::FrameRange
              ? node.position.range_end -
                    std::min(node.position.range_begin, node.position.range_end)
              : node.position.offset;
      const auto size = static_cast<double>(node.position.total);
      total += size;
      // Only a source that ended by itself consumed its whole dataset; one ended by a
      // stop counts what it reported.
      done += node.source_done ? size : std::min(size, static_cast<double>(consumed));
    }
    progress.sources.push_back(std::move(source));
  }
  if (total > 0.0) {
    progress.fraction = done / total;
  }
  return progress;
}

RunProgress InstanceCore::progress() const {
  const std::scoped_lock lock(mutex_);
  return progress_locked(monotonic_ns());
}

// ---- Barriers ----

Result<std::uint64_t> InstanceCore::inject_barrier(const std::string& name) {
  const std::scoped_lock lock(mutex_);
  FE_ASSIGN_OR_RETURN(const std::uint64_t id, inject_barrier_locked(name));
  drain_locked();
  return id;
}

Result<std::uint64_t> InstanceCore::inject_barrier_locked(const std::string& name) {
  Status error;
  if (!control_api_ready_locked(error, "inject_barrier")) {
    return error;
  }
  std::size_t pending = 0;
  for (const auto& entry : barriers_) {
    pending += entry.second.info.state == BarrierState::Pending ? 1 : 0;
  }
  if (pending >= max_pending_barriers_) {
    return resource_exhausted_error("graph '" + graph_.name() + "': " + std::to_string(pending) +
                                    " barriers are pending (max_pending_barriers)");
  }
  // Keep the history bounded: forget the oldest resolved barriers.
  for (auto it = barriers_.begin();
       barriers_.size() >= kMaxBarrierRecords && it != barriers_.end();) {
    it = it->second.info.state == BarrierState::Pending ? std::next(it) : barriers_.erase(it);
  }
  const std::uint64_t id = ++next_barrier_;
  BarrierRecord& record = barriers_[id];
  record.info.id = id;
  record.info.name = name;
  record.info.run_id = run_id_;
  record.info.injected_ns = monotonic_ns();
  record.info.sinks_total = sinks_;
  record.packet = std::make_shared<const Packet>(make_barrier(id, name));
  record.reached.assign(nodes_.size(), false);
  // Config transactions waiting for a barrier of this name switch at this one.
  for (const auto& runtime : nodes_) {
    for (PendingConfig& config : runtime->pending_config) {
      if (config.boundary == EffectBoundary::NamedBarrier && config.barrier == 0 &&
          config.barrier_name == name) {
        config.barrier = id;
      }
    }
  }
  for (const std::size_t n : sources_) {
    NodeRuntime& node = *nodes_[n];
    SourceCheckpoint checkpoint;
    checkpoint.node = node.id;
    checkpoint.recovery = node.descriptor.source_recovery;
    if (node.phase == NodePhase::Finished) {
      checkpoint.has_position = node.has_position;  // nothing follows its End-of-Stream
      checkpoint.position = node.position;
    } else {
      node.pending_barriers.push_back(id);
      mark_dirty_locked(n);
    }
    record.info.sources.push_back(std::move(checkpoint));
  }
  if (sinks_ == 0) {
    record.info.state = BarrierState::Completed;
    record.info.completed_ns = record.info.injected_ns;
  }
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    if (nodes_[n]->is_sink && nodes_[n]->phase == NodePhase::Finished) {
      barrier_reached_locked(id, n);
    }
  }
  // The caller drains the worklist once it registered what depends on the barrier.
  notify_controller_locked();
  return id;
}

const BarrierInfo& InstanceCore::record_drained_barrier_locked(const std::string& name) {
  for (auto it = barriers_.begin();
       barriers_.size() >= kMaxBarrierRecords && it != barriers_.end();) {
    it = it->second.info.state == BarrierState::Pending ? std::next(it) : barriers_.erase(it);
  }
  const std::uint64_t id = ++next_barrier_;
  BarrierRecord& record = barriers_[id];
  record.info.id = id;
  record.info.name = name;
  record.info.state = BarrierState::Completed;
  record.info.run_id = run_id_;
  record.info.injected_ns = monotonic_ns();
  record.info.completed_ns = record.info.injected_ns;
  // Nothing is in flight: the barrier is aligned everywhere as soon as it exists.
  record.info.sinks_total = sinks_;
  record.info.sinks_reached = sinks_;
  record.reached.assign(nodes_.size(), true);
  for (const std::size_t n : sources_) {
    const NodeRuntime& node = *nodes_[n];
    SourceCheckpoint checkpoint;
    checkpoint.node = node.id;
    checkpoint.recovery = node.descriptor.source_recovery;
    checkpoint.has_position = node.has_position;
    checkpoint.position = node.position;
    record.info.sources.push_back(std::move(checkpoint));
  }
  state_cv_.notify_all();
  return record.info;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): id, then timeout.
Result<BarrierInfo> InstanceCore::wait_barrier(std::uint64_t id, std::int64_t timeout_ns) {
  std::unique_lock lock(mutex_);
  const auto pending = [this, id] {
    const auto it = barriers_.find(id);
    return it != barriers_.end() && it->second.info.state == BarrierState::Pending;
  };
  if (barriers_.find(id) == barriers_.end()) {
    return not_found_error("graph '" + graph_.name() + "': no barrier " + std::to_string(id));
  }
  const std::int64_t deadline = wait_deadline(timeout_ns);
  if (!wait_until(state_cv_, lock, deadline, [&pending] { return !pending(); })) {
    return Status(StatusCode::DeadlineExceeded, "graph '" + graph_.name() + "': barrier " +
                                                    std::to_string(id) + " is still pending");
  }
  const auto it = barriers_.find(id);
  if (it == barriers_.end()) {
    return not_found_error("graph '" + graph_.name() + "': barrier " + std::to_string(id) +
                           " was forgotten (a new run started)");
  }
  return it->second.info;
}

}  // namespace fe::detail
