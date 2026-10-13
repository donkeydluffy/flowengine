// Node configuration of a graph instance: override chain, Config Epoch, effect boundaries
// and runtime config transactions (flowengine/config.h).
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/config_resolve.h"
#include "internal/event_bus.h"
#include "internal/graph_data.h"
#include "internal/instance.h"
#include "internal/state_services.h"

namespace fe::detail {
namespace {

std::chrono::steady_clock::time_point to_time_point(std::int64_t ns) {
  return std::chrono::steady_clock::time_point(std::chrono::nanoseconds(ns));
}

// Waits on `cv` until `done` or the monotonic `deadline` (kNever = no limit).
template <typename Predicate>
bool wait_for(std::condition_variable& cv, std::unique_lock<std::mutex>& lock,
              std::int64_t deadline, Predicate done) {
  if (deadline == kNever) {
    cv.wait(lock, done);
    return true;
  }
  return cv.wait_until(lock, to_time_point(deadline), done);
}

std::int64_t deadline_after(std::int64_t timeout_ns) {
  return timeout_ns <= 0 ? kNever : saturating_add(monotonic_ns(), timeout_ns);
}

const ParamSet* find_overlay(const ConfigOverlay& overlay, std::string_view node) {
  const auto it = overlay.find(node);
  return it != overlay.end() ? &it->second : nullptr;
}

}  // namespace

// ---- Setup ----

namespace {

// The resolved values of one node: layers merged, secrets resolved, semantic check.
Result<ParamSet> resolve_node(const NodeDescriptor& descriptor, const ParamLayers& layers,
                              const SecretResolver& resolver, const std::string& where) {
  FE_ASSIGN_OR_RETURN(ParamSet effective, effective_values(descriptor.params, layers, where));
  FE_ASSIGN_OR_RETURN(ParamSet values,
                      resolve_values(descriptor.params, effective, resolver, where));
  if (descriptor.validate_params) {
    const Status status = descriptor.validate_params(values);
    if (!status.ok()) {
      return Status(status.code(), where + ": " + status.message());
    }
  }
  return values;
}

Status check_overlay_nodes(const GraphRevision& graph, const ConfigOverlay& overlay,
                           const std::string& layer) {
  for (const auto& entry : overlay) {
    if (graph.find_node(entry.first) == nullptr) {
      std::string message = "graph '";
      message += graph.name();
      message += "': " + layer;
      message += " sets parameters of unknown node '";
      message += entry.first;
      message += "'";
      return not_found_error(std::move(message));
    }
  }
  return {};
}

}  // namespace

Status InstanceCore::setup_node_config(NodeRuntime& node, const Manifest* manifest) {
  const std::vector<ParamSpec>& specs = node.descriptor.params;
  const std::string where = "graph '" + graph_.name() + "': node '" + node.id + "'";
  node.layers.graph = node.options.config;
  FE_RETURN_IF_ERROR(check_layer(specs, node.layers.graph, where + ": graph value"));
  if (const ParamSet* values = find_overlay(options_.deployment.params, node.id)) {
    node.layers.deployment = *values;
    FE_RETURN_IF_ERROR(check_layer(specs, *values, where + ": deployment value"));
  }
  if (const ParamSet* values = find_overlay(options_.run_config, node.id)) {
    node.layers.run = *values;
    FE_RETURN_IF_ERROR(check_layer(specs, *values, where + ": run config value"));
  }
  const ManifestNode* saved = nullptr;
  if (manifest != nullptr) {
    for (const ManifestNode& candidate : manifest->nodes) {
      saved = candidate.info.node == node.id ? &candidate : saved;
    }
  }
  if (saved != nullptr) {
    const Status status = check_layer(specs, saved->runtime, where + ": restored runtime value");
    if (!status.ok()) {
      return failed_precondition_error(status.message());
    }
    node.layers.runtime = saved->runtime;
    node.runtime_epochs.insert(saved->runtime_epochs.begin(), saved->runtime_epochs.end());
  }
  FE_ASSIGN_OR_RETURN(ParamSet values, resolve_node(node.descriptor, node.layers,
                                                    environment_.secret_resolver, where));
  node.config =
      std::make_shared<const ConfigSnapshot>(ConfigSnapshot{config_epoch_, std::move(values)});
  return {};
}

Status InstanceCore::setup_config(const Manifest* manifest) {
  FE_RETURN_IF_ERROR(
      check_overlay_nodes(graph_, options_.deployment.params, "the deployment profile"));
  FE_RETURN_IF_ERROR(check_overlay_nodes(graph_, options_.run_config, "the run config"));
  if (manifest != nullptr) {
    config_epoch_ = std::max<std::uint64_t>(1, manifest->info.config_epoch);
  }
  for (const auto& runtime : nodes_) {
    if (runtime->role == NodeRole::User) {
      FE_RETURN_IF_ERROR(setup_node_config(*runtime, manifest));
    } else {
      runtime->config = std::make_shared<const ConfigSnapshot>(ConfigSnapshot{config_epoch_, {}});
    }
  }
  return {};
}

std::shared_ptr<const ConfigSnapshot> InstanceCore::config_of(std::size_t node) const {
  const std::scoped_lock lock(mutex_);
  return nodes_[node]->config;
}

std::uint64_t InstanceCore::config_epoch() const {
  const std::scoped_lock lock(mutex_);
  return config_epoch_;
}

// ---- Effect boundaries ----

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then epoch.
void InstanceCore::apply_config_locked(std::size_t n, std::uint64_t epoch) {
  NodeRuntime& node = *nodes_[n];
  bool changed = false;
  while (!node.pending_config.empty() && node.pending_config.front().snapshot->epoch <= epoch) {
    node.config = std::move(node.pending_config.front().snapshot);
    node.pending_config.pop_front();
    changed = true;
  }
  if (changed) {
    state_cv_.notify_all();
  }
}

void InstanceCore::apply_all_config_locked() {
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    if (!nodes_[n]->pending_config.empty()) {
      apply_config_locked(n, nodes_[n]->pending_config.back().snapshot->epoch);
    }
  }
}

namespace {

// Epoch of the newest pending entry matching `match` (0 = none).
template <typename Match>
std::uint64_t newest_matching(const std::deque<PendingConfig>& pending, Match match) {
  std::uint64_t epoch = 0;
  for (const PendingConfig& entry : pending) {
    if (match(entry)) {
      epoch = entry.snapshot->epoch;
    }
  }
  return epoch;
}

}  // namespace

void InstanceCore::config_at_source_dispatch_locked(std::size_t n) {
  const NodeRuntime& node = *nodes_[n];
  if (node.pending_config.empty()) {
    return;
  }
  const std::uint64_t epoch = newest_matching(node.pending_config, [](const PendingConfig& entry) {
    return entry.boundary == EffectBoundary::NextPacket ||
           entry.boundary == EffectBoundary::Immediate;
  });
  if (epoch != 0) {
    apply_config_locked(n, epoch);
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then barrier id.
void InstanceCore::config_at_barrier_locked(std::size_t n, std::uint64_t barrier) {
  const NodeRuntime& node = *nodes_[n];
  if (node.pending_config.empty()) {
    return;
  }
  const std::uint64_t epoch =
      newest_matching(node.pending_config, [barrier](const PendingConfig& entry) {
        return entry.barrier == barrier && (entry.boundary == EffectBoundary::NextFrameBarrier ||
                                            entry.boundary == EffectBoundary::NamedBarrier);
      });
  if (epoch != 0) {
    apply_config_locked(n, epoch);
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then epoch.
void InstanceCore::config_at_data_locked(std::size_t n, std::uint64_t epoch) {
  if (epoch != 0 && !nodes_[n]->pending_config.empty()) {
    apply_config_locked(n, epoch);
  }
}

void InstanceCore::config_before_emit_locked(std::size_t n, const Packet& packet) {
  const NodeRuntime& node = *nodes_[n];
  if (node.pending_config.empty()) {
    return;
  }
  const ControlKind kind = control_kind(packet);
  if (kind != ControlKind::None && kind != ControlKind::Watermark) {
    return;
  }
  const std::int64_t time = packet.header().event_time_ns;
  const std::uint64_t epoch =
      newest_matching(node.pending_config, [time](const PendingConfig& entry) {
        return entry.boundary == EffectBoundary::Timestamp && time >= entry.timestamp_ns;
      });
  if (epoch != 0) {
    apply_config_locked(n, epoch);
  }
}

void InstanceCore::config_after_emit_locked(std::size_t n, const Packet& packet) {
  const NodeRuntime& node = *nodes_[n];
  if (node.pending_config.empty() || control_kind(packet) != ControlKind::Watermark) {
    return;
  }
  const std::uint64_t epoch = newest_matching(node.pending_config, [](const PendingConfig& entry) {
    return entry.boundary == EffectBoundary::NextWatermark;
  });
  if (epoch != 0) {
    apply_config_locked(n, epoch);
  }
}

std::uint64_t InstanceCore::emit_epoch_locked(const ActivationState& state) const {
  const NodeRuntime& node = *nodes_[state.node];
  // A source follows its own switches, which may happen within an activation (watermark
  // and timestamp boundaries); other nodes stamp the epoch their activation runs with.
  if (node.is_source || state.config == nullptr) {
    return node.config->epoch;
  }
  return state.config->epoch;
}

void InstanceCore::stamp_owned_locked(const ActivationState& state, Packet& packet) {
  // Packets entering through a graph input belong to this instance's configuration and
  // membership.
  const bool input = nodes_[state.node]->role == NodeRole::GraphInput;
  if (packet.header().config_epoch == 0 || input) {
    packet.header().config_epoch = emit_epoch_locked(state);
  }
  if (packet.header().membership_epoch == 0 || input) {
    packet.header().membership_epoch = membership_epoch_;
  }
}

PacketRef InstanceCore::stamp_locked(const ActivationState& state, const PacketRef& packet) {
  const PacketHeader& header = packet->header();
  if ((header.config_epoch != 0 && header.membership_epoch != 0) || is_control(*packet)) {
    return packet;  // forwarded data keeps the epochs it was created with
  }
  auto stamped = std::make_shared<Packet>(*packet);  // header copy; payloads are shared
  if (header.config_epoch == 0) {
    stamped->header().config_epoch = emit_epoch_locked(state);
  }
  if (header.membership_epoch == 0) {
    stamped->header().membership_epoch = membership_epoch_;
  }
  return stamped;
}

bool InstanceCore::run_dispatching_locked() const {
  return busy_ && run_active_ && !cancelled();
}

// ---- Transactions ----

Status InstanceCore::collect_plan_locked(const ConfigTransaction& transaction, ConfigPlan& plan,
                                         std::vector<ParamLayers>& layers) const {
  const std::string where = "graph '" + graph_.name() + "'";
  if (transaction.expected_epoch != config_epoch_) {
    return {StatusCode::EpochConflict, where + ": the transaction expects Config Epoch " +
                                           std::to_string(transaction.expected_epoch) +
                                           " but the current epoch is " +
                                           std::to_string(config_epoch_)};
  }
  plan.epoch = config_epoch_ + 1;
  std::vector<std::string_view> ids;
  for (const auto& entry : transaction.set) {
    ids.emplace_back(entry.first);
  }
  for (const auto& entry : transaction.reset) {
    ids.emplace_back(entry.first);
  }
  std::vector<std::size_t> patched;
  for (const std::string_view id : ids) {
    const auto it = std::find_if(nodes_.begin(), nodes_.end(), [id](const auto& node) {
      return node->role == NodeRole::User && node->id == id;
    });
    if (it == nodes_.end()) {
      return not_found_error(where + ": no node '" + std::string(id) + "'");
    }
    patched.push_back(static_cast<std::size_t>(it - nodes_.begin()));
  }
  std::sort(patched.begin(), patched.end());
  patched.erase(std::unique(patched.begin(), patched.end()), patched.end());
  for (const std::size_t n : patched) {
    ConfigPlanEntry entry;
    entry.node = n;
    plan.entries.push_back(std::move(entry));
    layers.push_back(nodes_[n]->layers);
  }
  return {};
}

Status InstanceCore::plan_entry(const ConfigTransaction& transaction, ConfigPlan& plan,
                                ConfigPlanEntry& entry, ParamLayers& layers) const {
  const NodeRuntime& node = *nodes_[entry.node];
  const std::vector<ParamSpec>& specs = node.descriptor.params;
  const std::string where = "graph '" + graph_.name() + "': node '" + node.id + "'";
  ParamSet runtime = layers.runtime;
  if (const auto it = transaction.set.find(node.id); it != transaction.set.end()) {
    FE_RETURN_IF_ERROR(check_layer(specs, it->second, where));
    for (const auto& value : it->second.entries()) {
      runtime.set(value.first, value.second);
      entry.set.push_back(value.first);
    }
  }
  if (const auto it = transaction.reset.find(node.id); it != transaction.reset.end()) {
    for (const std::string& id : it->second) {
      if (find_spec(specs, id) == nullptr) {
        std::string message = where;
        message += ": no parameter '" + id;
        message += "' is declared";
        return not_found_error(std::move(message));
      }
      runtime.erase(id);
      entry.reset.push_back(id);
    }
  }
  std::vector<std::string> changed = entry.set;
  changed.insert(changed.end(), entry.reset.begin(), entry.reset.end());
  for (const std::string& id : changed) {
    const UpdateMode mode = find_spec(specs, id)->update_mode;
    if (mode == UpdateMode::Cold) {
      std::string message = where;
      message += ": parameter '" + id;
      message += "' is Cold; changing it needs a new Graph Revision";
      return {StatusCode::RequiresNewGraphRevision, std::move(message)};
    }
    plan.mode = mode == UpdateMode::Warm ? UpdateMode::Warm : plan.mode;
  }
  layers.runtime = runtime;
  FE_ASSIGN_OR_RETURN(ParamSet values,
                      resolve_node(node.descriptor, layers, environment_.secret_resolver, where));
  entry.runtime = std::move(runtime);
  entry.update.epoch = plan.epoch;
  entry.update.boundary = transaction.boundary;
  entry.update.values = std::move(values);
  entry.update.changed = std::move(changed);
  return {};
}

Status InstanceCore::check_immediate(const ConfigPlan& plan) const {
  for (const ConfigPlanEntry& entry : plan.entries) {
    const NodeRuntime& node = *nodes_[entry.node];
    for (const std::string& id : entry.update.changed) {
      if (!find_spec(node.descriptor.params, id)->immediate_safe) {
        return invalid_argument_error("graph '" + graph_.name() + "': node '" + node.id +
                                      "': parameter '" + id +
                                      "' is not immediate_safe and cannot use the Immediate "
                                      "boundary");
      }
    }
  }
  return {};
}

Result<ConfigPlan> InstanceCore::plan_config(const ConfigTransaction& transaction) {
  if (transaction.boundary == EffectBoundary::NamedBarrier && transaction.barrier_name.empty()) {
    return invalid_argument_error("graph '" + graph_.name() +
                                  "': a NamedBarrier transaction needs a barrier name");
  }
  ConfigPlan plan;
  std::vector<ParamLayers> layers;
  {
    const std::scoped_lock lock(mutex_);
    FE_RETURN_IF_ERROR(collect_plan_locked(transaction, plan, layers));
  }
  // Only transactions change the runtime layers, and they are serialized: the copies stay
  // current while the lock is released (the resolver and validators are user code).
  for (std::size_t i = 0; i < plan.entries.size(); ++i) {
    FE_RETURN_IF_ERROR(plan_entry(transaction, plan, plan.entries[i], layers[i]));
  }
  if (plan.mode == UpdateMode::Hot && transaction.boundary == EffectBoundary::Immediate) {
    FE_RETURN_IF_ERROR(check_immediate(plan));
  }
  for (ConfigPlanEntry& entry : plan.entries) {
    entry.update.mode = plan.mode;
  }
  return plan;
}

void InstanceCore::abort_prepared(const ConfigPlan& plan, std::size_t prepared) {
  for (std::size_t i = prepared; i-- > 0;) {
    nodes_[plan.entries[i].node]->node->abort_update(plan.entries[i].update);
  }
}

ConfigCommit InstanceCore::commit_locked(const ConfigTransaction& transaction,
                                         const ConfigPlan& plan, std::uint64_t barrier,
                                         bool immediate) {
  config_epoch_ = plan.epoch;
  std::vector<const ConfigPlanEntry*> by_node(nodes_.size(), nullptr);
  for (const ConfigPlanEntry& entry : plan.entries) {
    by_node[entry.node] = &entry;
    NodeRuntime& node = *nodes_[entry.node];
    node.layers.runtime = entry.runtime;
    for (const std::string& id : entry.set) {
      node.runtime_epochs[id] = plan.epoch;
    }
    for (const std::string& id : entry.reset) {
      node.runtime_epochs.erase(id);
    }
  }
  // Every node moves to the new epoch (unpatched ones with the values they have).
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    NodeRuntime& node = *nodes_[n];
    const ConfigSnapshot& latest =
        node.pending_config.empty() ? *node.config : *node.pending_config.back().snapshot;
    ParamSet values = by_node[n] != nullptr ? by_node[n]->update.values : latest.values;
    auto snapshot =
        std::make_shared<const ConfigSnapshot>(ConfigSnapshot{plan.epoch, std::move(values)});
    if (immediate) {
      node.pending_config.clear();
      node.config = std::move(snapshot);
      continue;
    }
    PendingConfig pending;
    pending.snapshot = std::move(snapshot);
    pending.boundary = transaction.boundary;
    pending.barrier = barrier;
    pending.barrier_name = transaction.barrier_name;
    pending.timestamp_ns = transaction.timestamp_ns;
    node.pending_config.push_back(std::move(pending));
  }
  state_cv_.notify_all();
  ConfigCommit commit;
  commit.epoch = plan.epoch;
  commit.mode = plan.mode;
  commit.boundary = transaction.boundary;
  commit.barrier_id = barrier;
  commit.applied = immediate;
  for (const ConfigPlanEntry& entry : plan.entries) {
    commit.nodes.push_back(nodes_[entry.node]->id);
  }
  return commit;
}

Result<ConfigCommit> InstanceCore::commit_hot(const ConfigTransaction& transaction,
                                              ConfigPlan& plan) {
  Status refused;
  ConfigCommit commit;
  {
    const std::scoped_lock lock(mutex_);
    const bool active = run_dispatching_locked();
    const bool at_barrier = transaction.boundary == EffectBoundary::NextFrameBarrier ||
                            transaction.boundary == EffectBoundary::NamedBarrier;
    std::uint64_t barrier = 0;
    if (active && at_barrier && mode_ == RunMode::SingleShot) {
      refused = failed_precondition_error(
          "graph '" + graph_.name() +
          "': barrier boundaries need a FiniteBatch or ContinuousStream run (a SingleShot run "
          "is active)");
    } else if (active && transaction.boundary == EffectBoundary::NextFrameBarrier) {
      Result<std::uint64_t> injected =
          inject_barrier_locked("fe.config." + std::to_string(plan.epoch));
      if (injected.ok()) {
        barrier = *injected;
      } else {
        refused = injected.status();
      }
    }
    if (refused.ok()) {
      commit = commit_locked(transaction, plan, barrier,
                             !active || transaction.boundary == EffectBoundary::Immediate);
      drain_locked();  // only now may the sources insert the barrier
    }
  }
  if (!refused.ok()) {
    abort_prepared(plan, plan.entries.size());
    return refused;
  }
  return commit;
}

bool InstanceCore::quiesce_locked(std::unique_lock<std::mutex>& lock, std::int64_t deadline) {
  const auto ending = [this] { return !run_active_ || cancelled(); };
  // A run that ends meanwhile is waited for until it released the instance (its nodes were
  // stopped): nodes never apply while activations or Stop calls are in flight.
  const auto settled = [&](RunState target) { return !busy_ || (!ending() && state_ == target); };
  if (busy_ && !ending()) {
    // Drain -> Pause: sources stop, the graph processes what was emitted, then dispatch
    // stops entirely so no timer can start an activation while nodes apply.
    paused_ = false;
    draining_ = true;
    if (state_ != RunState::Starting && state_ != RunState::Drained) {
      set_state_locked(RunState::Draining);
    }
    mark_all_dirty_locked();
    drain_locked();
    notify_controller_locked();
    if (!wait_for(state_cv_, lock, deadline, [&] { return settled(RunState::Drained); })) {
      return false;
    }
  }
  if (busy_ && !ending()) {
    paused_ = true;
    draining_ = false;
    set_state_locked(RunState::Pausing);
    notify_controller_locked();
  }
  // Paused: nothing dispatched and nothing in flight (also when a graceful stop requested
  // meanwhile moved the state to Stopping).
  return wait_for(state_cv_, lock, deadline,
                  [&] { return !busy_ || (!ending() && paused_ && in_flight_ == 0); });
}

void InstanceCore::resume_after_warm_locked(WarmResume resume) {
  if (busy_ && run_active_ && !cancelled()) {
    if (stopping_) {
      paused_ = false;  // a graceful stop requested meanwhile proceeds now
    } else if (resume == WarmResume::Paused) {
      paused_ = true;
      draining_ = false;
      set_state_locked(in_flight_ == 0 ? RunState::Paused : RunState::Pausing);
    } else {
      paused_ = false;
      draining_ = resume == WarmResume::Drained;
      set_state_locked(draining_ ? RunState::Draining : RunState::Running);
    }
    mark_all_dirty_locked();
    drain_locked();
    notify_controller_locked();
  }
  reconfiguring_ = false;
  warm_applying_ = false;
  state_cv_.notify_all();
}

Status InstanceCore::hold_for_domain(std::int64_t deadline, WarmResume& resume) {
  std::unique_lock lock(mutex_);
  const bool active = busy_ && run_active_ && !cancelled();
  const std::string what = "graph '" + graph_.name() + "': a Domain update ";
  if (reconfiguring_) {
    return failed_precondition_error(what + "waits for a Warm update or a cutover holding the run");
  }
  if (active && mode_ == RunMode::SingleShot) {
    return failed_precondition_error(what + "cannot pause a SingleShot run");
  }
  if (active && stopping_) {
    return failed_precondition_error(what + "cannot drain a stopping run");
  }
  reconfiguring_ = true;  // no new run may start meanwhile
  resume = WarmResume::Running;
  if (paused_) {
    resume = WarmResume::Paused;
  } else if (draining_) {
    resume = WarmResume::Drained;
  }
  if (!quiesce_locked(lock, deadline)) {
    resume_after_warm_locked(resume);
    return {StatusCode::DeadlineExceeded, what + "could not drain the run in time"};
  }
  return {};
}

void InstanceCore::release_domain(const Domain& domain, WarmResume resume) {
  const std::scoped_lock lock(mutex_);
  refresh_slot_limits_locked(domain);
  resume_after_warm_locked(resume);
}

void InstanceCore::refresh_domain(const Domain& domain) {
  const std::scoped_lock lock(mutex_);
  refresh_slot_limits_locked(domain);
  drain_locked();
}

bool InstanceCore::uses_domain(const Domain* domain) const {
  return std::find_if(domains_used_.begin(), domains_used_.end(), [domain](const auto& used) {
           return used.get() == domain;
         }) != domains_used_.end();
}

Status InstanceCore::apply_warm(const ConfigPlan& plan) {
  Status failure;
  for (const ConfigPlanEntry& entry : plan.entries) {
    NodeRuntime& node = *nodes_[entry.node];
    const std::shared_ptr<const ConfigSnapshot> config = config_of(entry.node);
    Status status = call_node(entry.node, "apply_update", 0, [this, &node, &entry, &config] {
      LifecycleContext ctx(node.id, environment_.hooks, services_.get(), config);
      ContextAccess::attach(ctx, this);
      return node.node->apply_update(ctx, entry.update);
    });
    if (status.ok()) {
      status =
          call_node(entry.node, "warmup", node.options.lifecycle.warmup_ns, [this, &node, &config] {
            LifecycleContext ctx(node.id, environment_.hooks, services_.get(), config);
            ContextAccess::attach(ctx, this);
            return node.node->warmup(ctx);
          });
    }
    if (!status.ok() && failure.ok()) {
      failure = lifecycle_error(entry.node, "apply_update", status);
    }
  }
  return failure;
}

Result<ConfigCommit> InstanceCore::commit_warm(const ConfigTransaction& transaction,
                                               ConfigPlan& plan) {
  std::unique_lock lock(mutex_);
  const bool active = busy_ && run_active_ && !cancelled();
  Status refused;
  if (reconfiguring_) {
    refused = failed_precondition_error("graph '" + graph_.name() +
                                        "': another Warm update is being applied");
  } else if (active && mode_ == RunMode::SingleShot) {
    refused = failed_precondition_error("graph '" + graph_.name() +
                                        "': a Warm update cannot pause a SingleShot run");
  } else if (active && stopping_) {
    refused = failed_precondition_error("graph '" + graph_.name() +
                                        "': a Warm update cannot drain a stopping run");
  }
  if (!refused.ok()) {
    lock.unlock();
    abort_prepared(plan, plan.entries.size());
    return refused;
  }
  reconfiguring_ = true;  // no new run may start meanwhile
  // The run continues in the mode it had (a user pause or drain is kept).
  WarmResume resume = WarmResume::Running;
  if (paused_) {
    resume = WarmResume::Paused;
  } else if (draining_) {
    resume = WarmResume::Drained;
  }
  if (!quiesce_locked(lock, deadline_after(transaction.warm_timeout_ns))) {
    resume_after_warm_locked(resume);
    lock.unlock();
    abort_prepared(plan, plan.entries.size());
    return Status(StatusCode::DeadlineExceeded,
                  "graph '" + graph_.name() + "': the Warm update could not drain the run within " +
                      std::to_string(transaction.warm_timeout_ns) + " ns");
  }
  ConfigCommit commit = commit_locked(transaction, plan, 0, /*immediate=*/true);
  // Apply -> Warmup, with the graph paused (or no run active). A run ending meanwhile does
  // not stop its nodes before this window closed (end_run waits for warm_applying_).
  warm_applying_ = true;
  lock.unlock();
  const Status failure = apply_warm(plan);
  lock.lock();
  if (!failure.ok() && run_active_) {
    fail_locked(failure);
  }
  resume_after_warm_locked(resume);
  lock.unlock();
  if (!failure.ok()) {
    return Status(failure.code(),
                  "Config Epoch " + std::to_string(commit.epoch) +
                      " was committed, but applying it failed: " + failure.message());
  }
  return commit;
}

namespace {

std::string describe_commit(const ConfigTransaction& transaction, const ConfigCommit& commit) {
  std::string text = "config epoch " + std::to_string(commit.epoch) + " committed";
  if (!transaction.caller.empty()) {
    text += " by '" + transaction.caller + "'";
  }
  text += " (";
  text += update_mode_name(commit.mode);
  text += ", ";
  text += effect_boundary_name(commit.boundary);
  text += ")";
  return text;
}

}  // namespace

Result<ConfigCommit> InstanceCore::commit_config(const ConfigTransaction& transaction) {
  Result<ConfigCommit> commit = commit_transaction(transaction);
  if (!commit.ok()) {
    Event event;
    event.kind = EventKind::ConfigRejected;
    event.severity = LogLevel::Warn;
    event.component = "config";
    event.message = "config transaction";
    if (!transaction.caller.empty()) {
      event.message += " by '" + transaction.caller + "'";
    }
    event.message += " rejected: " + commit.status().to_string();
    event.error = commit.status();
    LogContext context = log_context(kNoIndex, 0);
    context.config_epoch = config_epoch();
    publish(std::move(event), context);
  }
  return commit;
}

Result<ConfigCommit> InstanceCore::commit_transaction(const ConfigTransaction& transaction) {
  const std::scoped_lock txn_lock(txn_mutex_);
  {
    // A cutover's checkpoint has the configuration the new revision continues from.
    const std::scoped_lock lock(mutex_);
    if (cutover_active_) {
      return failed_precondition_error("graph '" + graph_.name() +
                                       "': a revision cutover holds the run");
    }
  }
  FE_ASSIGN_OR_RETURN(ConfigPlan plan, plan_config(transaction));
  // Prepare: every patched node may still refuse; one refusal aborts the transaction.
  for (std::size_t i = 0; i < plan.entries.size(); ++i) {
    const ConfigPlanEntry& entry = plan.entries[i];
    const Status status = nodes_[entry.node]->node->prepare_update(entry.update);
    if (!status.ok()) {
      abort_prepared(plan, i);
      return annotate(entry.node, "refused the config update", status);
    }
  }
  Result<ConfigCommit> commit = plan.mode == UpdateMode::Warm ? commit_warm(transaction, plan)
                                                              : commit_hot(transaction, plan);
  if (commit.ok()) {
    std::string text = describe_commit(transaction, *commit) + ":";
    for (const ConfigPlanEntry& entry : plan.entries) {
      const NodeRuntime& node = *nodes_[entry.node];
      ParamSet values;
      for (const std::string& id : entry.set) {
        values.set(id, *entry.runtime.find(id));
      }
      text += " ";
      text += node.id;
      text += "{";
      text += param_summary(node.descriptor.params, values);
      for (const std::string& id : entry.reset) {
        text += " " + id + " reset";
      }
      text += "}";
    }
    LogContext context = log_context(kNoIndex, 0);
    context.config_epoch = commit->epoch;
    Event event;
    event.kind = EventKind::ConfigCommitted;
    event.component = "config";
    event.config = *commit;
    log(LogLevel::Info, graph_.name(), text, context, &event);
  }
  return commit;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): epoch, then timeout.
Status InstanceCore::wait_config(std::uint64_t epoch, std::int64_t timeout_ns) {
  std::unique_lock lock(mutex_);
  if (epoch > config_epoch_) {
    return invalid_argument_error("graph '" + graph_.name() + "': Config Epoch " +
                                  std::to_string(epoch) + " is not committed (current " +
                                  std::to_string(config_epoch_) + ")");
  }
  const auto applied = [this, epoch] {
    return std::all_of(nodes_.begin(), nodes_.end(),
                       [epoch](const auto& node) { return node->config->epoch >= epoch; });
  };
  const std::int64_t deadline =
      timeout_ns < 0 ? kNever : saturating_add(monotonic_ns(), timeout_ns);
  if (!wait_for(state_cv_, lock, deadline, applied)) {
    std::string waiting;
    for (const auto& node : nodes_) {
      if (node->config->epoch < epoch) {
        waiting += waiting.empty() ? "" : ", ";
        waiting += node->id;
        waiting += "@" + std::to_string(node->config->epoch);
      }
    }
    return {StatusCode::DeadlineExceeded, "graph '" + graph_.name() + "': Config Epoch " +
                                              std::to_string(epoch) + " is not applied yet by " +
                                              waiting};
  }
  return {};
}

namespace {

std::optional<ParamValue> layer_value(const ParamSet& layer, const std::string& id) {
  const ParamValue* value = layer.find(id);
  return value != nullptr ? std::optional<ParamValue>(*value) : std::nullopt;
}

ParamProvenance provenance_of(const NodeRuntime& node, const ParamSpec& spec) {
  ParamProvenance p;
  p.param = spec.id;
  p.type = spec.type;
  p.update_mode = spec.update_mode;
  p.category = spec.category;
  p.sensitive = spec.sensitive;
  p.unit = spec.unit;
  p.default_value = spec.default_value;
  p.graph_value = layer_value(node.layers.graph, spec.id);
  p.deployment_value = layer_value(node.layers.deployment, spec.id);
  p.run_value = layer_value(node.layers.run, spec.id);
  p.runtime_value = layer_value(node.layers.runtime, spec.id);
  const std::array<std::pair<const std::optional<ParamValue>*, ParamLayer>, 5> order = {{
      {&p.runtime_value, ParamLayer::Runtime},
      {&p.run_value, ParamLayer::Run},
      {&p.deployment_value, ParamLayer::Deployment},
      {&p.graph_value, ParamLayer::Graph},
      {&p.default_value, ParamLayer::TypeDefault},
  }};
  // The highest layer that sets the value (std::array iterators are not pointers everywhere).
  for (const auto& candidate : order) {
    if (candidate.first->has_value()) {
      p.source = candidate.second;
      p.current = *candidate.first;
      break;
    }
  }
  // Plain values come from the snapshot the node runs with; secrets stay references.
  const ParamValue* applied = node.config->values.find(spec.id);
  if (!spec.sensitive && applied != nullptr) {
    p.current = *applied;
  }
  p.applied_epoch = node.config->epoch;
  const auto epoch = node.runtime_epochs.find(spec.id);
  p.runtime_epoch = epoch != node.runtime_epochs.end() ? epoch->second : 0;
  return p;
}

}  // namespace

Result<std::vector<ParamProvenance>> InstanceCore::config_provenance(std::string_view node) const {
  const std::scoped_lock lock(mutex_);
  for (const auto& runtime : nodes_) {
    if (runtime->role != NodeRole::User || runtime->id != node) {
      continue;
    }
    std::vector<ParamProvenance> out;
    for (const ParamSpec& spec : runtime->descriptor.params) {
      out.push_back(provenance_of(*runtime, spec));
    }
    return out;
  }
  return not_found_error("graph '" + graph_.name() + "': no node '" + std::string(node) + "'");
}

}  // namespace fe::detail
