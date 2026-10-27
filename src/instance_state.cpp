// Consistent checkpoints and restore of a graph instance (FR-STATE-003, 010..013,
// FR-MATCH-025). See GraphInstance::checkpoint() and InstanceOptions::restore_from.
//
// Protocol: checkpoint() injects a barrier (Flink-style aligned barrier, A4). Where it is
// inserted after a source, and where it aligned at any other node (after the node
// processed everything formed from data before it), the node is captured before the
// barrier moves on: its Input Group buffers are snapshotted under the instance lock and,
// for stateful nodes, a Snapshot activation runs Node::snapshot(), which writes the node's
// records to the store. A node that finishes before the barrier reaches it is captured as
// it finishes (it has then processed all its input). The checkpoint commits once the
// barrier reached every sink and every snapshot activation finished: the Input Group
// records and finally the manifest (the commit point) are written. A failure removes the
// records written so far.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/node.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/event_bus.h"
#include "internal/identifiers.h"
#include "internal/input_group.h"
#include "internal/instance.h"
#include "internal/phase_services.h"
#include "internal/state_services.h"

namespace fe::detail {
namespace {

std::int64_t wall_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// Whether a node's Input Group state needs a record: buffered packets or matcher state.
bool has_group_state(const std::vector<GroupSnapshot>& groups) {
  return std::any_of(groups.begin(), groups.end(), [](const GroupSnapshot& group) {
    return !group.matcher_state.empty() ||
           std::any_of(group.ports.begin(), group.ports.end(),
                       [](const GroupSnapshot::Port& port) { return !port.packets.empty(); });
  });
}

// The first group whose matcher could not save its state (OK if none).
Status group_error(const std::vector<GroupSnapshot>& groups) {
  for (const GroupSnapshot& group : groups) {
    if (!group.error.ok()) {
      return group.error;
    }
  }
  return {};
}

std::size_t buffered(const std::vector<GroupSnapshot>& groups) {
  std::size_t count = 0;
  for (const GroupSnapshot& group : groups) {
    for (const GroupSnapshot::Port& port : group.ports) {
      count += port.packets.size();
    }
  }
  return count;
}

void remove_records(StateStore& store, CheckpointBuild& build,
                    const std::vector<std::string>& extra) {
  std::vector<std::string> keys = extra;
  {
    const std::scoped_lock lock(build.mutex);
    build.abandoned = true;
    for (const auto& node : build.records) {
      for (const RecordKey& record : node) {
        keys.push_back(record.key);
      }
    }
  }
  for (const std::string& key : keys) {
    (void)store.remove(key);
  }
}

}  // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then run id.
StateNamespace InstanceCore::state_namespace(std::size_t n, std::uint64_t run_id) const {
  const NodeRuntime& node = *nodes_[n];
  StateNamespace ns;
  ns.project = options_.project;
  ns.graph = graph_.name();
  ns.graph_revision = graph_.revision();
  ns.deployment = options_.deployment.name;
  ns.run_id = run_id;
  if (services_ != nullptr) {
    ns.run_plan_revision = services_->plan_revision();
    ns.run_id = services_->run_id();
    ns.phase = phase_dir_name(services_->phase());
  }
  ns.node = node.id;
  ns.schema_version = node.descriptor.state_schema_version;
  return ns;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then barrier id.
bool InstanceCore::capture_checkpoint_locked(std::size_t n, std::uint64_t barrier) {
  const auto it = checkpoints_.find(barrier);
  if (it == checkpoints_.end()) {
    return false;
  }
  CheckpointBuild& build = *it->second;
  NodeRuntime& node = *nodes_[n];
  if (build.captured[n] || node.role != NodeRole::User) {
    return false;
  }
  build.captured[n] = true;
  // Until the barrier moves on, the node forms no bundle: everything after the capture
  // belongs to the next checkpoint interval (no timeout bundle from captured buffers).
  node.checkpoint_hold = node.aligning_barrier == barrier;
  build.node_epoch[n] = node.config->epoch;
  const std::int64_t now = monotonic_ns();
  for (const auto& group : node.groups) {
    build.groups[n].push_back(group->snapshot(now));
  }
  const Status saved = group_error(build.groups[n]);
  if (!saved.ok()) {
    const std::scoped_lock lock(build.mutex);
    if (build.error.ok()) {
      build.error = {saved.code(), "node '" + node.id + "': " + saved.message()};
    }
  }
  if (!snapshots_state(node.descriptor.state)) {
    return false;
  }
  ++build.outstanding;
  if (!dispatch_locked(n, Readiness::Snapshot, now, it->second)) {
    --build.outstanding;
    const std::scoped_lock lock(build.mutex);
    if (build.error.ok()) {
      build.error = failed_precondition_error("node '" + node.id + "': snapshot not dispatched");
    }
    return false;
  }
  return true;
}

void InstanceCore::capture_finished_locked(std::size_t n) {
  for (const auto& entry : checkpoints_) {
    (void)capture_checkpoint_locked(n, entry.first);
  }
}

Result<std::shared_ptr<CheckpointBuild>> InstanceCore::begin_checkpoint_locked(
    const std::string& name, bool cutover) {
  if (store_ == nullptr) {
    return failed_precondition_error("graph '" + graph_.name() + "': no state store");
  }
  Status error;
  if (!control_api_ready_locked(error, "checkpoint")) {
    return error;
  }
  auto build = std::make_shared<CheckpointBuild>();
  build->id = next_checkpoint_ + 1;
  build->name = name;
  build->run_id = run_id_;
  build->config_epoch = config_epoch_;
  build->captured.assign(nodes_.size(), false);
  build->node_epoch.assign(nodes_.size(), 0);
  build->groups.resize(nodes_.size());
  build->records.resize(nodes_.size());
  build->token = std::to_string(build->id) + "-" + std::to_string(wall_ns());
  FE_ASSIGN_OR_RETURN(build->location, checkpoint_location(build->token));
  FE_ASSIGN_OR_RETURN(build->barrier, inject_barrier_locked(name));
  ++next_checkpoint_;
  checkpoints_[build->barrier] = build;
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    build->runtime.push_back(nodes_[n]->layers.runtime);
    build->runtime_epochs.emplace_back(nodes_[n]->runtime_epochs.begin(),
                                       nodes_[n]->runtime_epochs.end());
    if (nodes_[n]->phase == NodePhase::Finished) {
      (void)capture_checkpoint_locked(n, build->barrier);
    }
  }
  if (cutover) {
    cutover_barrier_ = build->barrier;
  }
  drain_locked();  // only now may the sources insert the barrier
  return build;
}

Result<std::string> InstanceCore::checkpoint_location(const std::string& token) const {
  StateNamespace location = state_namespace(0, run_id_);
  location.node = "fe.checkpoints";
  location.schema_version = 1;
  FE_ASSIGN_OR_RETURN(std::string prefix, location.path());
  // ".../<phase>/fe.checkpoints/v1/key-0" -> ".../<phase>/fe.checkpoints/<token>"
  prefix.resize(prefix.rfind("/v1/key-0"));
  return prefix + "/" + token;
}

Status InstanceCore::await_checkpoint(std::unique_lock<std::mutex>& lock, CheckpointBuild& build,
                                      std::int64_t timeout_ns, BarrierInfo& barrier) {
  const std::string what = "graph '" + graph_.name() + "': checkpoint '" + build.name + "'";
  bool found = false;
  const auto settled = [&] {
    const auto it = barriers_.find(build.barrier);
    found = it != barriers_.end() && it->second.info.run_id == build.run_id;
    if (found) {
      barrier = it->second.info;
    }
    return (!found || barrier.state != BarrierState::Pending) && build.outstanding == 0;
  };
  bool done = true;
  if (timeout_ns < 0) {
    state_cv_.wait(lock, settled);
  } else {
    const std::int64_t deadline = saturating_add(monotonic_ns(), timeout_ns);
    done = state_cv_.wait_until(
        lock, std::chrono::steady_clock::time_point(std::chrono::nanoseconds(deadline)), settled);
  }
  const auto own = checkpoints_.find(build.barrier);
  if (own != checkpoints_.end() && own->second.get() == &build) {
    checkpoints_.erase(own);
  }
  if (!done) {
    return {StatusCode::DeadlineExceeded, what + " timed out"};
  }
  if (!found) {
    return {StatusCode::Aborted, what + ": its barrier record was discarded"};
  }
  if (barrier.state != BarrierState::Completed) {
    return {StatusCode::Aborted, what + " aborted: " + barrier.abort_reason};
  }
  const std::scoped_lock build_lock(build.mutex);
  return build.error;
}

Status InstanceCore::write_checkpoint(CheckpointBuild& build, const BarrierInfo& barrier,
                                      CheckpointInfo& info, std::vector<std::string>& written) {
  Manifest manifest;
  info.id = build.id;
  info.name = build.name;
  info.location = build.location;
  info.graph = graph_.name();
  info.graph_revision = graph_.revision();
  info.run_id = services_ != nullptr ? services_->run_id() : build.run_id;
  info.config_epoch = build.config_epoch;
  info.membership_epoch = membership_epoch_;
  info.barrier_id = build.barrier;
  info.barrier_name = build.name;
  info.sources = barrier.sources;
  info.guarantee = RecoveryCapability::TransactionalIdempotent;
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    const NodeRuntime& node = *nodes_[n];
    if (node.role != NodeRole::User) {
      continue;
    }
    if (!build.captured[n]) {
      return {StatusCode::Aborted, "node '" + node.id + "' was not reached by the checkpoint"};
    }
    ManifestNode entry;
    entry.info = node_checkpoint(n, build);
    {
      const std::scoped_lock build_lock(build.mutex);
      entry.records = build.records[n];
    }
    entry.info.records = entry.records.size();
    info.guarantee = std::min(info.guarantee, node.descriptor.recovery);
    if (has_group_state(build.groups[n])) {
      FE_ASSIGN_OR_RETURN(const std::string ns, state_namespace(n, build.run_id).path());
      entry.groups_key = ns + "/checkpoint-" + build.token + ".groups";
      written.push_back(entry.groups_key);
      FE_RETURN_IF_ERROR(write_groups(*store_, entry.groups_key, build.groups[n]));
    }
    entry.runtime = build.runtime[n];
    entry.runtime_epochs = build.runtime_epochs[n];
    info.nodes.push_back(entry.info);
    manifest.nodes.push_back(std::move(entry));
  }
  const bool sources_resume =
      std::all_of(info.sources.begin(), info.sources.end(), [](const SourceCheckpoint& source) {
        return source.recovery != SourceRecovery::NotRecoverable;
      });
  info.exactly_once =
      info.guarantee == RecoveryCapability::TransactionalIdempotent && sources_resume;
  info.completed_ns = wall_ns();
  manifest.info = info;
  return store_->write(build.location + "/manifest", encode_manifest(manifest));
}

NodeCheckpoint InstanceCore::node_checkpoint(std::size_t n, const CheckpointBuild& build) const {
  const NodeRuntime& node = *nodes_[n];
  NodeCheckpoint checkpoint;
  checkpoint.node = node.id;
  checkpoint.type_id = node.descriptor.type_id;
  checkpoint.version = node.descriptor.version;
  checkpoint.implementation_version = node.descriptor.implementation_version;
  checkpoint.state = node.descriptor.state;
  checkpoint.state_schema_version = node.descriptor.state_schema_version;
  checkpoint.recovery = node.descriptor.recovery;
  checkpoint.config_epoch = build.node_epoch[n];
  checkpoint.buffered_packets = buffered(build.groups[n]);
  return checkpoint;
}

namespace {

Status check_checkpoint_name(const std::string& graph, const std::string& name) {
  if (!std::all_of(name.begin(), name.end(),
                   [](char c) { return is_identifier_char(c) || c == '.'; })) {
    return invalid_argument_error("graph '" + graph + "': invalid checkpoint name '" + name + "'");
  }
  return {};
}

}  // namespace

Result<CheckpointInfo> InstanceCore::checkpoint(const CheckpointRequest& request) {
  const std::string name = request.name.empty() ? std::string("checkpoint") : request.name;
  FE_RETURN_IF_ERROR(check_checkpoint_name(graph_.name(), name));
  // No config transaction commits during a checkpoint: the runtime layer saved and the
  // epochs the nodes are captured at belong to the same committed configuration.
  const std::scoped_lock txn_lock(txn_mutex_);
  std::unique_lock lock(mutex_);
  FE_ASSIGN_OR_RETURN(const std::shared_ptr<CheckpointBuild> build, begin_checkpoint_locked(name));
  BarrierInfo barrier;
  const Status settled = await_checkpoint(lock, *build, request.timeout_ns, barrier);
  const std::uint64_t run_id = run_id_;
  lock.unlock();
  return commit_checkpoint(*build, barrier, settled, run_id);
}

// ---- Revision cutover ----

Status InstanceCore::cutover_refusal() const {
  const std::scoped_lock lock(mutex_);
  return cutover_refusal_locked();
}

Status InstanceCore::cutover_refusal_locked() const {
  Status error;
  const std::string what = "graph '" + graph_.name() + "': cutover: ";
  if (!control_api_ready_locked(error, "cutover")) {
    return error;
  }
  if (reconfiguring_) {
    return failed_precondition_error(what + "a Warm update or another cutover holds the run");
  }
  if (stopping_) {
    return failed_precondition_error(what + "the run is stopping");
  }
  if (paused_) {
    return failed_precondition_error(what + "the run is paused (resume it first)");
  }
#ifdef FE_HAVE_DEBUG
  if (debug_ != nullptr) {
    return failed_precondition_error(what + "a debug session is open (close it first)");
  }
#endif
  return {};
}

Status InstanceCore::cutover_hold() {
  const std::scoped_lock txn_lock(txn_mutex_);
  const std::scoped_lock lock(mutex_);
  FE_RETURN_IF_ERROR(cutover_refusal_locked());
  cutover_resume_ = draining_ ? WarmResume::Drained : WarmResume::Running;
  reconfiguring_ = true;
  cutover_active_ = true;
  return {};
}

void InstanceCore::halt_for_cutover_locked() {
  if (!busy_ || !run_active_ || cancelled() || stopping_) {
    return;
  }
  paused_ = true;
  draining_ = false;
  set_state_locked(in_flight_ == 0 ? RunState::Paused : RunState::Pausing);
  notify_controller_locked();
}

Result<CheckpointInfo> InstanceCore::cutover_checkpoint(const std::string& name,
                                                        std::int64_t timeout_ns,
                                                        std::int64_t& halted_ns) {
  FE_RETURN_IF_ERROR(check_checkpoint_name(graph_.name(), name));
  const std::scoped_lock txn_lock(txn_mutex_);
  std::unique_lock lock(mutex_);
  FE_RETURN_IF_ERROR(cutover_refusal_locked());
  cutover_resume_ = draining_ ? WarmResume::Drained : WarmResume::Running;
  reconfiguring_ = true;
  cutover_active_ = true;
  // Drain at the barrier: a source inserts it after its last activation and is not
  // activated again, so the old run emits nothing the checkpoint does not cover.
  draining_ = true;
  if (state_ != RunState::Starting && state_ != RunState::Drained) {
    set_state_locked(RunState::Draining);
  }
  mark_all_dirty_locked();
  Result<std::shared_ptr<CheckpointBuild>> build = begin_checkpoint_locked(name, true);
  if (!build.ok()) {
    cutover_barrier_ = 0;
    lock.unlock();
    cutover_release(true);
    return build.status();
  }
  notify_controller_locked();
  BarrierInfo barrier;
  Status settled = await_checkpoint(lock, **build, timeout_ns, barrier);
  cutover_barrier_ = 0;
  if (settled.ok() && (stopping_ || cancelled())) {
    settled = failed_precondition_error("graph '" + graph_.name() +
                                        "': cutover: the run was stopped meanwhile");
  }
  if (settled.ok()) {
    halt_for_cutover_locked();  // if the barrier completed before it was registered
    halted_ns = barrier.completed_ns;
  }
  const std::uint64_t run_id = run_id_;
  lock.unlock();
  Result<CheckpointInfo> info = commit_checkpoint(**build, barrier, settled, run_id);
  if (!info.ok()) {
    cutover_release(true);
  }
  return info;
}

void InstanceCore::cutover_release(bool resume) {
  const std::scoped_lock lock(mutex_);
  cutover_active_ = false;
  if (resume) {
    resume_after_warm_locked(cutover_resume_);
  } else {
    reconfiguring_ = false;
    state_cv_.notify_all();
  }
}

Result<CheckpointInfo> InstanceCore::commit_checkpoint(CheckpointBuild& build,
                                                       const BarrierInfo& barrier,
                                                       const Status& settled,
                                                       std::uint64_t run_id) {
  const std::string& name = build.name;
  const auto failed = [this, &name, run_id](const Status& error) {
    Event event;
    event.kind = EventKind::Checkpoint;
    event.severity = LogLevel::Warn;
    event.component = "checkpoint";
    event.message = "checkpoint '" + name + "' failed: " + error.to_string();
    event.error = error;
    publish(std::move(event), log_context(kNoIndex, run_id));
    return error;
  };
  if (!settled.ok()) {
    remove_records(*store_, build, {});
    return failed(settled);
  }
  CheckpointInfo info;
  std::vector<std::string> written;
  const Status status = write_checkpoint(build, barrier, info, written);
  if (!status.ok()) {
    remove_records(*store_, build, written);
    return failed(Status(status.code(), "graph '" + graph_.name() + "': checkpoint '" + name +
                                            "' could not be written: " + status.message()));
  }
  LogContext context = log_context(kNoIndex, info.run_id);
  context.config_epoch = info.config_epoch;
  Event event;
  event.kind = EventKind::Checkpoint;
  event.component = "checkpoint";
  event.checkpoint = info;
  log(LogLevel::Info, graph_.name(),
      "checkpoint '" + name + "' #" + std::to_string(info.id) + " committed at '" + info.location +
          "' (barrier " + std::to_string(info.barrier_id) + ", config epoch " +
          std::to_string(info.config_epoch) + ")",
      context, &event);
  return info;
}

// ---- Finalize freeze ----
//
// Runs on the thread that ends a drained graph run of a Main phase (PhaseOptions::freeze),
// after every node finished and before any is stopped: nothing is in flight and nothing
// will be, so the participants are called directly, one at a time, in graph order. The
// instance of a Run phase is private to the Run, so no config transaction commits
// meanwhile: the Config Epoch checked when the barrier is established stays in force.

bool InstanceCore::freeze_requested() const noexcept {
  return services_ != nullptr && services_->freeze_requested();
}

Status InstanceCore::begin_freeze_locked(FreezeBuild& pending) {
  if (store_ == nullptr) {
    return failed_precondition_error("graph '" + graph_.name() + "': no state store");
  }
  FreezePoint& point = pending.point;
  point.run_id = services_->run_id();
  point.graph = graph_.name();
  point.graph_revision = graph_.revision();
  point.config_epoch = config_epoch_;
  point.membership_epoch = membership_epoch_;
  for (const std::size_t n : order_) {
    const NodeRuntime& node = *nodes_[n];
    if (node.role != NodeRole::User || !snapshots_state(node.descriptor.state)) {
      continue;
    }
    if (node.config->epoch != config_epoch_) {
      return failed_precondition_error(
          "graph '" + graph_.name() + "': node '" + node.id + "' is at Config Epoch " +
          std::to_string(node.config->epoch) + ", not " + std::to_string(config_epoch_));
    }
    pending.members.push_back(n);
    point.participants.push_back(node.id);
  }
  auto snapshot = std::make_shared<CheckpointBuild>();
  snapshot->id = next_checkpoint_ + 1;
  snapshot->name = "fe.finalize";
  snapshot->run_id = run_id_;
  snapshot->config_epoch = config_epoch_;
  snapshot->token = std::to_string(snapshot->id) + "-" + std::to_string(wall_ns());
  FE_ASSIGN_OR_RETURN(snapshot->location, checkpoint_location(snapshot->token));
  ++next_checkpoint_;
  pending.barrier = record_drained_barrier_locked(snapshot->name);
  snapshot->barrier = pending.barrier.id;
  snapshot->captured.assign(nodes_.size(), true);
  snapshot->groups.resize(nodes_.size());
  snapshot->records.resize(nodes_.size());
  const std::int64_t now = monotonic_ns();
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    const NodeRuntime& node = *nodes_[n];
    snapshot->node_epoch.push_back(node.config->epoch);
    snapshot->runtime.push_back(node.layers.runtime);
    snapshot->runtime_epochs.emplace_back(node.runtime_epochs.begin(), node.runtime_epochs.end());
    for (const auto& group : node.groups) {
      snapshot->groups[n].push_back(group->snapshot(now));
    }
  }
  point.barrier_id = snapshot->barrier;
  point.barrier_name = snapshot->name;
  point.sources = pending.barrier.sources;
  pending.snapshot = std::move(snapshot);
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    const Status saved = group_error(pending.snapshot->groups[n]);
    if (!saved.ok()) {
      return {saved.code(), "node '" + nodes_[n]->id + "': " + saved.message()};
    }
  }
  return {};
}

Status InstanceCore::freeze_call(std::size_t n, std::string_view step,
                                 const std::function<Status()>& call) {
  {
    // Registered before the token is checked: a cancel() that misses the registration
    // set the token first, and one that sees it wakes the watcher below.
    const std::scoped_lock lock(mutex_);
    freezing_ = true;
    freeze_cancel_ = false;
  }
  // Delivers cancel() to the node as on_cancel(), with no lock held, while the call runs.
  bool done = false;
  std::thread watcher([this, n, &done] {
    std::unique_lock lock(mutex_);
    state_cv_.wait(lock, [this, &done] { return done || freeze_cancel_; });
    if (!done) {
      lock.unlock();
      nodes_[n]->node->on_cancel();
    }
  });
  Status status;
  if (services_->cancel_requested()) {
    status = Status(StatusCode::Cancelled, "graph '" + graph_.name() + "': canceled before node '" +
                                               nodes_[n]->id + "' " + std::string(step));
  } else {
    status = call_node(n, step, nodes_[n]->options.lifecycle.freeze_ns, call);
    if (!status.ok()) {
      status = lifecycle_error(n, step, status);
    }
  }
  {
    const std::scoped_lock lock(mutex_);
    done = true;
    freezing_ = false;
  }
  state_cv_.notify_all();
  watcher.join();
  return status;
}

Status InstanceCore::prepare_freeze_members(FreezeBuild& pending) {
  for (const std::size_t n : pending.members) {
    NodeRuntime& node = *nodes_[n];
    FE_RETURN_IF_ERROR(freeze_call(n, "prepare_freeze", [&] {
      FreezeContext ctx(node.id, environment_.hooks, services_.get(), node.config, &pending.point);
      ContextAccess::attach(ctx, this);
      return node.node->prepare_freeze(ctx);
    }));
    pending.ready.push_back(n);
  }
  return {};
}

Status InstanceCore::write_freeze_snapshot(FreezeBuild& pending) {
  CheckpointBuild& snapshot = *pending.snapshot;
  for (const std::size_t n : pending.members) {
    NodeRuntime& node = *nodes_[n];
    FE_RETURN_IF_ERROR(freeze_call(n, "snapshot", [&] {
      SnapshotWriter writer(pending.snapshot, n, store_, state_namespace(n, snapshot.run_id));
      SnapshotContext ctx(node.id, environment_.hooks, services_.get(), node.config, &writer);
      ContextAccess::attach(ctx, this);
      return node.node->snapshot(ctx);
    }));
  }
  CheckpointInfo info;
  const Status written = write_checkpoint(snapshot, pending.barrier, info, pending.written);
  pending.written.push_back(snapshot.location + "/manifest");
  if (!written.ok()) {
    return {written.code(), "graph '" + graph_.name() +
                                "': the State Snapshot could not be written: " + written.message()};
  }
  pending.point.snapshot_location = info.location;
  // A later failure of the attempt (its commit) removes the State Snapshot again.
  std::vector<std::string> keys = pending.written;
  for (const auto& node : snapshot.records) {
    for (const RecordKey& record : node) {
      keys.push_back(record.key);
    }
  }
  return services_->register_rollback("remove the State Snapshot of the Finalize freeze",
                                      [store = store_, keys = std::move(keys)] {
                                        Status first;
                                        for (const std::string& key : keys) {
                                          const Status removed = store->remove(key);
                                          if (!removed.ok() && first.ok()) {
                                            first = removed;
                                          }
                                        }
                                        return first;
                                      });
}

Status InstanceCore::export_freeze_members(FreezeBuild& pending) {
  services_->begin_export(pending.point);
  for (const std::size_t n : pending.members) {
    NodeRuntime& node = *nodes_[n];
    FE_RETURN_IF_ERROR(freeze_call(n, "export_artifact", [&] {
      ArtifactContext ctx(node.id, environment_.hooks, services_.get(), node.config,
                          &pending.point);
      ContextAccess::attach(ctx, this);
      return node.node->export_artifact(ctx);
    }));
  }
  return {};
}

Status InstanceCore::freeze() {
  PhaseServices& services = *services_;
  FreezeBuild pending;
  Status status;
  {
    const std::scoped_lock lock(mutex_);
    status = begin_freeze_locked(pending);
  }
  services.begin_freeze(pending.point);
  // Phase 1: PrepareFreeze on every participant; all must be Ready.
  if (status.ok()) {
    status = prepare_freeze_members(pending);
  }
  // Phase 2: Freeze/Commit: the State Snapshot, then the exports.
  if (status.ok()) {
    services.freeze_prepared();
    status = write_freeze_snapshot(pending);
  }
  if (status.ok()) {
    status = export_freeze_members(pending);
  }
  if (status.ok()) {
    services.end_freeze(status);
    LogContext context = log_context(kNoIndex, 0);
    context.config_epoch = pending.point.config_epoch;
    log(LogLevel::Info, graph_.name(),
        "Finalize freeze at barrier " + std::to_string(pending.point.barrier_id) + ": " +
            std::to_string(pending.members.size()) + " participant(s) frozen, State Snapshot at '" +
            pending.point.snapshot_location + "'",
        context);
    return status;
  }
  // Abort: the Ready participants roll back and the snapshot records go; the exports are
  // discarded with the failed attempt.
  for (auto it = pending.ready.rbegin(); it != pending.ready.rend(); ++it) {
    NodeRuntime& node = *nodes_[*it];
    FreezeContext ctx(node.id, environment_.hooks, services_.get(), node.config, &pending.point);
    ContextAccess::attach(ctx, this);
    node.node->abort_freeze(ctx);
  }
  if (pending.snapshot != nullptr) {
    remove_records(*store_, *pending.snapshot, pending.written);
  }
  const Status error(status.code(), "Finalize freeze aborted: " + status.message());
  services.end_freeze(error);
  return error;
}

// ---- Restore ----

namespace {

const ManifestNode* find_saved(const Manifest& manifest, const std::string& id) {
  for (const ManifestNode& node : manifest.nodes) {
    if (node.info.node == id) {
      return &node;
    }
  }
  return nullptr;
}

const NodeCheckpoint* find_saved_info(const std::vector<NodeCheckpoint>& saved,
                                      const std::string& id) {
  for (const NodeCheckpoint& node : saved) {
    if (node.node == id) {
      return &node;
    }
  }
  return nullptr;
}

}  // namespace

namespace {

bool listed(const std::vector<std::string>& nodes, const std::string& id) {
  return std::find(nodes.begin(), nodes.end(), id) != nodes.end();
}

// The nodes a membership change lists that did not change as listed.
void membership_issues(const std::vector<NodeCheckpoint>& saved, const GraphRevision& graph,
                       const MembershipChange& change, std::vector<RestoreIssue>& issues) {
  for (const std::string& id : change.left) {
    if (find_saved_info(saved, id) == nullptr) {
      issues.push_back({id, "node '" + id + "' left with its item but is not in the checkpoint"});
    } else if (graph.find_node(id) != nullptr) {
      issues.push_back({id, "node '" + id + "' left with its item but is still in the graph"});
    }
  }
  for (const std::string& id : change.joined) {
    if (graph.find_node(id) == nullptr) {
      issues.push_back({id, "node '" + id + "' joined with its item but is not in the graph"});
    } else if (find_saved_info(saved, id) != nullptr) {
      issues.push_back({id, "node '" + id + "' joined with its item but is in the checkpoint"});
    }
  }
}

}  // namespace

std::vector<RestoreIssue> restore_issues(std::string_view saved_graph,
                                         const std::vector<NodeCheckpoint>& saved,
                                         const GraphRevision& graph,
                                         const MembershipChange& change) {
  std::vector<RestoreIssue> issues;
  if (saved_graph != graph.name()) {
    issues.push_back({{}, "the checkpoint belongs to graph '" + std::string(saved_graph) + "'"});
  }
  membership_issues(saved, graph, change, issues);
  for (const NodeCheckpoint& node : saved) {
    const GraphNode* found = graph.find_node(node.node);
    if (found == nullptr && listed(change.left, node.node)) {
      continue;  // its item left: the state is dropped
    }
    if (found == nullptr || found->type_id != node.type_id) {
      issues.push_back({node.node, "checkpoint node '" + node.node + "' (type '" + node.type_id +
                                       "') is not in the graph" +
                                       (found != nullptr ? " with that type" : "")});
    }
  }
  for (const GraphNode& node : graph.nodes()) {
    const NodeCheckpoint* found = find_saved_info(saved, node.id);
    if (found == nullptr) {
      if (snapshots_state(node.descriptor.state) && !listed(change.joined, node.id)) {
        issues.push_back({node.id, "stateful node '" + node.id + "' is not in the checkpoint"});
      }
      continue;
    }
    if (found->type_id != node.type_id) {
      continue;  // reported above
    }
    Result<std::vector<const StateMigrator*>> path = migration_path(
        node.descriptor, found->state_schema_version, node.descriptor.state_schema_version);
    if (!path.ok()) {
      issues.push_back({node.id, "node '" + node.id + "': " + path.status().message()});
    }
  }
  return issues;
}

Status InstanceCore::validate_restore(const Manifest& manifest,
                                      std::vector<std::vector<const StateMigrator*>>& paths) const {
  std::vector<NodeCheckpoint> saved;
  saved.reserve(manifest.nodes.size());
  for (const ManifestNode& node : manifest.nodes) {
    saved.push_back(node.info);
  }
  const std::vector<RestoreIssue> issues =
      restore_issues(manifest.info.graph, saved, graph_, options_.membership_change);
  if (!issues.empty()) {
    return failed_precondition_error("graph '" + graph_.name() + "': restore of '" +
                                     options_.restore_from + "': " + issues.front().message);
  }
  paths.assign(nodes_.size(), {});
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    const NodeRuntime& node = *nodes_[n];
    const ManifestNode* found =
        node.role == NodeRole::User ? find_saved(manifest, node.id) : nullptr;
    if (found != nullptr) {
      FE_ASSIGN_OR_RETURN(paths[n],
                          migration_path(node.descriptor, found->info.state_schema_version,
                                         node.descriptor.state_schema_version));
    }
  }
  return {};
}

Status InstanceCore::load_node_restore(NodeRuntime& node, const ManifestNode& saved,
                                       const std::vector<const StateMigrator*>& path) {
  const std::string where = "graph '" + graph_.name() + "': restore of '" + options_.restore_from +
                            "': node '" + node.id + "'";
  for (const RecordKey& key : saved.records) {
    Result<StateBlob> data = store_->read(key.key);
    if (!data.ok()) {
      return {StatusCode::DataLoss,
              where + ": record '" + key.name + "': " + data.status().message()};
    }
    node.restore.records.push_back(StateRecord{key.stream_key, key.name, std::move(data).value()});
  }
  for (const StateMigrator* migrator : path) {
    const Status status = migrator->migrate(node.restore.records);
    if (!status.ok()) {
      return {status.code(),
              where + ": state migration from version " + std::to_string(migrator->from_version) +
                  " to " + std::to_string(migrator->to_version) + " failed: " + status.message()};
    }
  }
  if (saved.groups_key.empty()) {
    return {};
  }
  Result<StateBlob> data = store_->read(saved.groups_key);
  if (!data.ok()) {
    return {StatusCode::DataLoss, where + ": Input Group record: " + data.status().message()};
  }
  Result<std::vector<GroupSnapshot>> groups = decode_groups(*data, environment_.spill_pool);
  if (!groups.ok() && groups.status().code() == StatusCode::ResourceExhausted) {
    // Every buffered payload is restored at once (and the pool is shared with the engine's
    // spill restores), so nothing can wait for a buffer here.
    return {StatusCode::ResourceExhausted,
            where + ": the payloads of its Input Group buffers do not fit the engine's spill " +
                "pool (" + groups.status().message() +
                "); give EngineOptions::spill_pool more max_blocks"};
  }
  if (!groups.ok()) {
    return {groups.status().code(), where + ": " + groups.status().message()};
  }
  node.restore_groups = std::move(groups).value();
  return {};
}

// Buffered data packets of a checkpoint written before Membership Epochs (manifest format 1)
// carry epoch 0: they take the instance's epoch, so that matchers comparing epochs
// (EpochRule::SameConfigAndMembershipEpoch) still pair them with packets emitted after the
// restore. Packets stamped with an epoch keep it. Under that rule WindowJoin's per-epoch
// window ends follow their packets (under the other rules its epochs carry no Membership
// Epoch, so they stay as saved).
void InstanceCore::adopt_membership(GroupSnapshot& group, EpochRule rule) const {
  for (GroupSnapshot::Port& port : group.ports) {
    for (PacketRef& packet : port.packets) {
      if (packet->header().membership_epoch == 0 && !is_control(*packet)) {
        auto stamped = std::make_shared<Packet>(*packet);  // header copy; payloads shared
        stamped->header().membership_epoch = membership_epoch_;
        packet = std::move(stamped);
      }
    }
  }
  if (rule != EpochRule::SameConfigAndMembershipEpoch) {
    return;
  }
  for (auto& fired : group.fired_end) {
    if (fired.first.second == 0) {
      fired.first.second = membership_epoch_;
    }
  }
}

Status InstanceCore::load_restore(const Manifest& manifest) {
  // Validate every node before reading any record (no partial restore).
  std::vector<std::vector<const StateMigrator*>> paths;
  FE_RETURN_IF_ERROR(validate_restore(manifest, paths));
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    NodeRuntime& node = *nodes_[n];
    if (node.role != NodeRole::User) {
      continue;
    }
    if (listed(options_.membership_change.joined, node.id)) {
      continue;  // its item joined: fresh state
    }
    node.restore.restoring = true;
    node.restore.checkpoint = manifest.info.id;
    for (const SourceCheckpoint& source : manifest.info.sources) {
      if (source.node == node.id) {
        node.restore.has_source = true;
        node.restore.source = source;
      }
    }
    if (const ManifestNode* saved = find_saved(manifest, node.id)) {
      FE_RETURN_IF_ERROR(load_node_restore(node, *saved, paths[n]));
    }
  }
  return restore_groups();
}

Status InstanceCore::restore_groups() {
  const std::int64_t now = monotonic_ns();
  const std::scoped_lock lock(mutex_);
  for (const auto& runtime : nodes_) {
    NodeRuntime& node = *runtime;
    for (GroupSnapshot& snapshot : node.restore_groups) {
      // Ports reopen: their edges deliver End-of-Stream (and barriers) again in the new run.
      for (GroupSnapshot::Port& port : snapshot.ports) {
        port.closed = false;
        port.blocked = false;
      }
      snapshot.aligning = false;
      const auto it =
          std::find_if(node.groups.begin(), node.groups.end(),
                       [&snapshot](const auto& group) { return group->id() == snapshot.group; });
      if (it != node.groups.end()) {
        adopt_membership(snapshot, (*it)->config().epoch_rule);
      }
      Status status = it == node.groups.end()
                          ? invalid_argument_error("no Input Group '" + snapshot.group + "'")
                          : (*it)->restore(snapshot, now);
      if (!status.ok()) {
        return failed_precondition_error("graph '" + graph_.name() + "': restore: node '" +
                                         node.id + "': " + status.message());
      }
    }
    node.restore_groups.clear();
  }
  return {};
}

}  // namespace fe::detail
