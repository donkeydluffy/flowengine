// Node configuration of a graph instance: override chain, Config Epoch, effect boundaries
// and runtime config transactions (flowengine/config.h).
#include <algorithm>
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
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/config_resolve.h"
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

struct InstanceCore::ConfigPlan {
  struct Entry {
    std::size_t node = 0;
    // The node's new runtime layer, and the IDs set / reset.
    ParamSet runtime;
    std::vector<std::string> set;
    std::vector<std::string> reset;
    ConfigUpdate update;
  };
  std::vector<Entry> entries;
  UpdateMode mode = UpdateMode::Hot;
  std::uint64_t epoch = 0;
};

// ---- Setup ----

Status InstanceCore::setup_config(const Manifest* manifest) {
  const std::string where_graph = "graph '" + graph_.name() + "'";
  const auto check_nodes = [&](const ConfigOverlay& overlay, const std::string& layer) -> Status {
    for (const auto& entry : overlay) {
      if (graph_.find_node(entry.first) == nullptr) {
        return not_found_error(where_graph + ": " + layer + " sets parameters of unknown node '" +
                               entry.first + "'");
      }
    }
    return {};
  };
  FE_RETURN_IF_ERROR(check_nodes(options_.deployment.params, "the deployment profile"));
  FE_RETURN_IF_ERROR(check_nodes(options_.run_config, "the run config"));
  if (manifest != nullptr) {
    config_epoch_ = std::max<std::uint64_t>(1, manifest->info.config_epoch);
  }
  for (const auto& runtime : nodes_) {
    NodeRuntime& node = *runtime;
    if (node.role != NodeRole::User) {
      node.config = std::make_shared<const ConfigSnapshot>(ConfigSnapshot{config_epoch_, {}});
      continue;
    }
    const std::vector<ParamSpec>& specs = node.descriptor.params;
    const std::string where = where_graph + ": node '" + node.id + "'";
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
    if (manifest != nullptr) {
      for (const ManifestNode& saved : manifest->nodes) {
        if (saved.info.node != node.id) {
          continue;
        }
        Status status = check_layer(specs, saved.runtime, where + ": restored runtime value");
        if (!status.ok()) {
          return failed_precondition_error(status.message());
        }
        node.layers.runtime = saved.runtime;
        for (const auto& epoch : saved.runtime_epochs) {
          node.runtime_epochs[epoch.first] = epoch.second;
        }
      }
    }
    FE_ASSIGN_OR_RETURN(ParamSet effective, effective_values(specs, node.layers, where));
    FE_ASSIGN_OR_RETURN(ParamSet values,
                        resolve_values(specs, effective, environment_.secret_resolver, where));
    if (node.descriptor.validate_params) {
      const Status status = node.descriptor.validate_params(values);
      if (!status.ok()) {
        return {status.code(), where + ": " + status.message()};
      }
    }
    node.config =
        std::make_shared<const ConfigSnapshot>(ConfigSnapshot{config_epoch_, std::move(values)});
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
  NodeRuntime& node = *nodes_[n];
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
  NodeRuntime& node = *nodes_[n];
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
  NodeRuntime& node = *nodes_[n];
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
  NodeRuntime& node = *nodes_[n];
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

PacketRef InstanceCore::stamp_locked(const ActivationState& state, const PacketRef& packet) {
  if (packet->header().config_epoch != 0 || is_control(*packet)) {
    return packet;  // forwarded data keeps the epoch it was created with
  }
  auto stamped = std::make_shared<Packet>(*packet);  // header copy; payloads are shared
  stamped->header().config_epoch = emit_epoch_locked(state);
  return stamped;
}

bool InstanceCore::run_dispatching_locked() const {
  return busy_ && run_active_ && !cancelled();
}

// ---- Transactions ----

Result<InstanceCore::ConfigPlan> InstanceCore::plan_config(const ConfigTransaction& transaction) {
  const std::string where_graph = "graph '" + graph_.name() + "'";
  if (transaction.boundary == EffectBoundary::NamedBarrier && transaction.barrier_name.empty()) {
    return invalid_argument_error(where_graph +
                                  ": a NamedBarrier transaction needs a barrier name");
  }
  ConfigPlan plan;
  std::vector<ParamLayers> layers;
  {
    const std::scoped_lock lock(mutex_);
    if (transaction.expected_epoch != config_epoch_) {
      return Status(StatusCode::EpochConflict,
                    where_graph + ": the transaction expects Config Epoch " +
                        std::to_string(transaction.expected_epoch) + " but the current epoch is " +
                        std::to_string(config_epoch_));
    }
    plan.epoch = config_epoch_ + 1;
    const auto index_of = [this](std::string_view id) {
      for (std::size_t n = 0; n < nodes_.size(); ++n) {
        if (nodes_[n]->role == NodeRole::User && nodes_[n]->id == id) {
          return n;
        }
      }
      return kNoIndex;
    };
    std::vector<std::size_t> patched;
    for (const auto& entry : transaction.set) {
      patched.push_back(index_of(entry.first));
      if (patched.back() == kNoIndex) {
        return not_found_error(where_graph + ": no node '" + entry.first + "'");
      }
    }
    for (const auto& entry : transaction.reset) {
      patched.push_back(index_of(entry.first));
      if (patched.back() == kNoIndex) {
        return not_found_error(where_graph + ": no node '" + entry.first + "'");
      }
    }
    std::sort(patched.begin(), patched.end());
    patched.erase(std::unique(patched.begin(), patched.end()), patched.end());
    for (const std::size_t n : patched) {
      ConfigPlan::Entry entry;
      entry.node = n;
      plan.entries.push_back(std::move(entry));
      layers.push_back(nodes_[n]->layers);
    }
  }
  // Only transactions change the runtime layers, and they are serialized: the copies stay
  // current while the lock is released (the resolver and validators are user code).
  for (std::size_t i = 0; i < plan.entries.size(); ++i) {
    ConfigPlan::Entry& entry = plan.entries[i];
    const NodeRuntime& node = *nodes_[entry.node];
    const std::vector<ParamSpec>& specs = node.descriptor.params;
    const std::string where = where_graph + ": node '" + node.id + "'";
    ParamSet runtime = layers[i].runtime;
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
          return not_found_error(where + ": no parameter '" + id + "' is declared");
        }
        runtime.erase(id);
        entry.reset.push_back(id);
      }
    }
    std::vector<std::string> changed = entry.set;
    changed.insert(changed.end(), entry.reset.begin(), entry.reset.end());
    for (const std::string& id : changed) {
      const ParamSpec& spec = *find_spec(specs, id);
      if (spec.update_mode == UpdateMode::Cold) {
        return Status(
            StatusCode::RequiresNewGraphRevision,
            where + ": parameter '" + id + "' is Cold; changing it needs a new Graph Revision");
      }
      if (spec.update_mode == UpdateMode::Warm) {
        plan.mode = UpdateMode::Warm;
      }
    }
    layers[i].runtime = runtime;
    FE_ASSIGN_OR_RETURN(ParamSet effective, effective_values(specs, layers[i], where));
    FE_ASSIGN_OR_RETURN(ParamSet values,
                        resolve_values(specs, effective, environment_.secret_resolver, where));
    if (node.descriptor.validate_params) {
      const Status status = node.descriptor.validate_params(values);
      if (!status.ok()) {
        return Status(status.code(), where + ": " + status.message());
      }
    }
    entry.runtime = std::move(runtime);
    entry.update.epoch = plan.epoch;
    entry.update.boundary = transaction.boundary;
    entry.update.values = std::move(values);
    entry.update.changed = std::move(changed);
  }
  if (plan.mode == UpdateMode::Hot && transaction.boundary == EffectBoundary::Immediate) {
    for (const ConfigPlan::Entry& entry : plan.entries) {
      for (const std::string& id : entry.update.changed) {
        if (!find_spec(nodes_[entry.node]->descriptor.params, id)->immediate_safe) {
          return invalid_argument_error(where_graph + ": node '" + nodes_[entry.node]->id +
                                        "': parameter '" + id +
                                        "' is not immediate_safe and cannot use the Immediate "
                                        "boundary");
        }
      }
    }
  }
  for (ConfigPlan::Entry& entry : plan.entries) {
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
  std::vector<const ConfigPlan::Entry*> by_node(nodes_.size(), nullptr);
  for (const ConfigPlan::Entry& entry : plan.entries) {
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
    ParamSet values = by_node[n] != nullptr         ? by_node[n]->update.values
                      : node.pending_config.empty() ? node.config->values
                                                    : node.pending_config.back().snapshot->values;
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
  for (const ConfigPlan::Entry& entry : plan.entries) {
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
      refused = failed_precondition_error("graph '" + graph_.name() +
                                          "': barrier boundaries need a FiniteBatch or "
                                          "ContinuousStream run (a SingleShot run is active)");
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
      drain_locked();
    }
  }
  if (!refused.ok()) {
    abort_prepared(plan, plan.entries.size());
    return refused;
  }
  return commit;
}

Result<ConfigCommit> InstanceCore::commit_warm(const ConfigTransaction& transaction,
                                               ConfigPlan& plan) {
  std::unique_lock lock(mutex_);
  bool active = busy_ && run_active_ && !cancelled();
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
  const bool was_drained = draining_ && !paused_;
  const std::int64_t deadline = deadline_after(transaction.warm_timeout_ns);
  const auto run_over = [this] { return !run_active_ || cancelled(); };
  bool reached = true;
  if (active) {
    // Pause -> Drain: sources stop, the graph processes what was emitted, then dispatch
    // stops entirely (pause) so no timer can start an activation while nodes apply.
    paused_ = false;
    draining_ = true;
    if (state_ != RunState::Starting && state_ != RunState::Drained) {
      set_state_locked(RunState::Draining);
    }
    mark_all_dirty_locked();
    drain_locked();
    notify_controller_locked();
    reached = wait_for(state_cv_, lock, deadline,
                       [&] { return run_over() || state_ == RunState::Drained; });
    if (reached && !run_over()) {
      paused_ = true;
      draining_ = false;
      set_state_locked(RunState::Pausing);
      notify_controller_locked();
      reached = wait_for(state_cv_, lock, deadline,
                         [&] { return run_over() || state_ == RunState::Paused; });
    }
    active = !run_over();
  }
  const auto resume_locked = [&] {
    if (busy_ && run_active_ && !cancelled() && !stopping_) {
      paused_ = false;
      draining_ = was_drained;
      set_state_locked(was_drained ? RunState::Draining : RunState::Running);
      mark_all_dirty_locked();
      drain_locked();
      notify_controller_locked();
    }
    reconfiguring_ = false;
    state_cv_.notify_all();
  };
  if (!reached) {
    resume_locked();
    lock.unlock();
    abort_prepared(plan, plan.entries.size());
    return Status(StatusCode::DeadlineExceeded,
                  "graph '" + graph_.name() + "': the Warm update could not drain the run within " +
                      std::to_string(transaction.warm_timeout_ns) + " ns");
  }
  ConfigCommit commit = commit_locked(transaction, plan, 0, /*immediate=*/true);
  lock.unlock();

  // Apply -> Warmup, with the graph paused (or no run active).
  Status failure;
  for (const ConfigPlan::Entry& entry : plan.entries) {
    NodeRuntime& node = *nodes_[entry.node];
    const std::shared_ptr<const ConfigSnapshot> config = config_of(entry.node);
    Status status = call_node(entry.node, "apply_update", 0, [this, &node, &entry, &config] {
      LifecycleContext ctx(node.id, environment_.hooks, services_.get(), config);
      return node.node->apply_update(ctx, entry.update);
    });
    if (status.ok()) {
      status =
          call_node(entry.node, "warmup", node.options.lifecycle.warmup_ns, [this, &node, &config] {
            LifecycleContext ctx(node.id, environment_.hooks, services_.get(), config);
            return node.node->warmup(ctx);
          });
    }
    if (!status.ok() && failure.ok()) {
      failure = lifecycle_error(entry.node, "apply_update", status);
    }
  }
  lock.lock();
  if (!failure.ok() && active && run_active_) {
    fail_locked(failure);
  }
  resume_locked();
  lock.unlock();
  if (!failure.ok()) {
    return Status(failure.code(),
                  "Config Epoch " + std::to_string(commit.epoch) +
                      " was committed, but applying it failed: " + failure.message());
  }
  return commit;
}

Result<ConfigCommit> InstanceCore::commit_config(ConfigTransaction transaction) {
  const std::scoped_lock txn_lock(txn_mutex_);
  FE_ASSIGN_OR_RETURN(ConfigPlan plan, plan_config(transaction));
  // Prepare: every patched node may still refuse; one refusal aborts the transaction.
  for (std::size_t i = 0; i < plan.entries.size(); ++i) {
    const ConfigPlan::Entry& entry = plan.entries[i];
    const Status status = nodes_[entry.node]->node->prepare_update(entry.update);
    if (!status.ok()) {
      abort_prepared(plan, i);
      return annotate(entry.node, "refused the config update", status);
    }
  }
  Result<ConfigCommit> commit = plan.mode == UpdateMode::Warm ? commit_warm(transaction, plan)
                                                              : commit_hot(transaction, plan);
  if (commit.ok()) {
    std::string changed;
    for (const ConfigPlan::Entry& entry : plan.entries) {
      const NodeRuntime& node = *nodes_[entry.node];
      ParamSet values;
      for (const std::string& id : entry.set) {
        values.set(id, *entry.runtime.find(id));
      }
      changed += (changed.empty() ? "" : "; ") + node.id + ": " +
                 param_summary(node.descriptor.params, values);
      for (const std::string& id : entry.reset) {
        changed += (changed.empty() ? "" : ", ") + id + " reset";
      }
    }
    log(LogLevel::Info, graph_.name(),
        "config epoch " + std::to_string(commit->epoch) + " committed" +
            (transaction.caller.empty() ? std::string() : " by '" + transaction.caller + "'") +
            " (" + std::string(update_mode_name(commit->mode)) + ", " +
            std::string(effect_boundary_name(commit->boundary)) + "): " + changed);
  }
  return commit;
}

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
        waiting +=
            (waiting.empty() ? "" : ", ") + node->id + "@" + std::to_string(node->config->epoch);
      }
    }
    return Status(StatusCode::DeadlineExceeded, "graph '" + graph_.name() + "': Config Epoch " +
                                                    std::to_string(epoch) +
                                                    " is not applied yet by " + waiting);
  }
  return {};
}

Result<std::vector<ParamProvenance>> InstanceCore::config_provenance(std::string_view id) const {
  const std::scoped_lock lock(mutex_);
  for (const auto& runtime : nodes_) {
    const NodeRuntime& node = *runtime;
    if (node.role != NodeRole::User || node.id != id) {
      continue;
    }
    std::vector<ParamProvenance> out;
    for (const ParamSpec& spec : node.descriptor.params) {
      ParamProvenance p;
      p.param = spec.id;
      p.type = spec.type;
      p.update_mode = spec.update_mode;
      p.category = spec.category;
      p.sensitive = spec.sensitive;
      p.unit = spec.unit;
      p.default_value = spec.default_value;
      const auto layer = [&spec](const ParamSet& set) -> std::optional<ParamValue> {
        const ParamValue* value = set.find(spec.id);
        return value != nullptr ? std::optional<ParamValue>(*value) : std::nullopt;
      };
      p.graph_value = layer(node.layers.graph);
      p.deployment_value = layer(node.layers.deployment);
      p.run_value = layer(node.layers.run);
      p.runtime_value = layer(node.layers.runtime);
      const std::pair<const std::optional<ParamValue>*, ParamLayer> order[] = {
          {&p.runtime_value, ParamLayer::Runtime},
          {&p.run_value, ParamLayer::Run},
          {&p.deployment_value, ParamLayer::Deployment},
          {&p.graph_value, ParamLayer::Graph},
          {&p.default_value, ParamLayer::TypeDefault}};
      for (const auto& candidate : order) {
        if (candidate.first->has_value()) {
          p.source = candidate.second;
          p.current = *candidate.first;
          break;
        }
      }
      // Plain values come from the snapshot the node runs with; secrets stay references.
      if (!spec.sensitive) {
        if (const ParamValue* value = node.config->values.find(spec.id)) {
          p.current = *value;
        }
      }
      p.applied_epoch = node.config->epoch;
      const auto epoch = node.runtime_epochs.find(spec.id);
      p.runtime_epoch = epoch != node.runtime_epochs.end() ? epoch->second : 0;
      out.push_back(std::move(p));
    }
    return out;
  }
  return not_found_error("graph '" + graph_.name() + "': no node '" + std::string(id) + "'");
}

}  // namespace fe::detail
