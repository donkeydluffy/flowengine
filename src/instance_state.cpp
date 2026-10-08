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
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/node.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "internal/clock.h"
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
  build.node_epoch[n] = node.config->epoch;
  const std::int64_t now = monotonic_ns();
  for (const auto& group : node.groups) {
    build.groups[n].push_back(group->snapshot(now));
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

Result<CheckpointInfo> InstanceCore::checkpoint(const CheckpointRequest& request) {
  const std::string name = request.name.empty() ? std::string("checkpoint") : request.name;
  if (!std::all_of(name.begin(), name.end(),
                   [](char c) { return is_identifier_char(c) || c == '.'; })) {
    return invalid_argument_error("graph '" + graph_.name() + "': invalid checkpoint name '" +
                                  name + "'");
  }
  auto build = std::make_shared<CheckpointBuild>();
  std::vector<ParamSet> runtime(nodes_.size());
  std::vector<std::map<std::string, std::uint64_t, std::less<>>> runtime_epochs(nodes_.size());
  std::unique_lock lock(mutex_);
  if (store_ == nullptr) {
    return failed_precondition_error("graph '" + graph_.name() + "': no state store");
  }
  Status error;
  if (!control_api_ready_locked(error, "checkpoint")) {
    return error;
  }
  build->id = ++next_checkpoint_;
  build->name = name;
  build->config_epoch = config_epoch_;
  build->captured.assign(nodes_.size(), false);
  build->node_epoch.assign(nodes_.size(), 0);
  build->groups.resize(nodes_.size());
  build->records.resize(nodes_.size());
  const std::uint64_t run_id = run_id_;
  StateNamespace location_ns = state_namespace(0, run_id);
  location_ns.node = "fe.checkpoints";
  location_ns.schema_version = 1;
  Result<std::string> prefix = location_ns.path();
  if (!prefix.ok()) {
    return prefix.status();
  }
  // ".../<phase>/fe.checkpoints/v1/key-0" -> ".../<phase>/fe.checkpoints/<id>"
  std::string location = *prefix;
  location.resize(location.rfind("/v1/key-0"));
  build->location = location + "/" + std::to_string(build->id);
  FE_ASSIGN_OR_RETURN(build->barrier, inject_barrier_locked(name));
  checkpoints_[build->barrier] = build;
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    runtime[n] = nodes_[n]->layers.runtime;
    runtime_epochs[n] = nodes_[n]->runtime_epochs;
    if (nodes_[n]->phase == NodePhase::Finished) {
      (void)capture_checkpoint_locked(n, build->barrier);
    }
  }
  drain_locked();

  const std::int64_t deadline =
      request.timeout_ns < 0 ? kNever : saturating_add(monotonic_ns(), request.timeout_ns);
  BarrierInfo barrier;
  bool found = false;
  const auto settled = [&] {
    const auto it = barriers_.find(build->barrier);
    found = it != barriers_.end();
    if (found) {
      barrier = it->second.info;
    }
    return (!found || barrier.state != BarrierState::Pending) && build->outstanding == 0;
  };
  bool done = true;
  if (deadline == kNever) {
    state_cv_.wait(lock, settled);
  } else {
    done = state_cv_.wait_until(
        lock, std::chrono::steady_clock::time_point(std::chrono::nanoseconds(deadline)), settled);
  }
  checkpoints_.erase(build->barrier);
  lock.unlock();

  Status failure;
  if (!done) {
    failure = Status(StatusCode::DeadlineExceeded,
                     "graph '" + graph_.name() + "': checkpoint '" + name + "' timed out");
  } else if (!found) {
    failure = Status(StatusCode::Aborted, "graph '" + graph_.name() + "': checkpoint '" + name +
                                              "': its barrier record was discarded");
  } else if (barrier.state != BarrierState::Completed) {
    failure = Status(StatusCode::Aborted, "graph '" + graph_.name() + "': checkpoint '" + name +
                                              "' aborted: " + barrier.abort_reason);
  } else {
    const std::scoped_lock build_lock(build->mutex);
    failure = build->error;
  }
  if (!failure.ok()) {
    remove_records(*store_, *build, {});
    return failure;
  }

  Manifest manifest;
  CheckpointInfo& info = manifest.info;
  info.id = build->id;
  info.name = name;
  info.location = build->location;
  info.graph = graph_.name();
  info.graph_revision = graph_.revision();
  info.run_id = services_ != nullptr ? services_->run_id() : run_id;
  info.config_epoch = build->config_epoch;
  info.barrier_id = build->barrier;
  info.barrier_name = name;
  info.sources = barrier.sources;
  info.guarantee = RecoveryCapability::TransactionalIdempotent;
  bool sources_resume = true;
  for (const SourceCheckpoint& source : info.sources) {
    sources_resume = sources_resume && source.recovery != SourceRecovery::NotRecoverable;
  }
  std::vector<std::string> written;
  Status status;
  for (std::size_t n = 0; n < nodes_.size() && status.ok(); ++n) {
    const NodeRuntime& node = *nodes_[n];
    if (node.role != NodeRole::User) {
      continue;
    }
    ManifestNode entry;
    NodeCheckpoint& checkpoint = entry.info;
    checkpoint.node = node.id;
    checkpoint.type_id = node.descriptor.type_id;
    checkpoint.version = node.descriptor.version;
    checkpoint.implementation_version = node.descriptor.implementation_version;
    checkpoint.state = node.descriptor.state;
    checkpoint.state_schema_version = node.descriptor.state_schema_version;
    checkpoint.recovery = node.descriptor.recovery;
    checkpoint.config_epoch = build->node_epoch[n];
    checkpoint.buffered_packets = buffered(build->groups[n]);
    {
      const std::scoped_lock build_lock(build->mutex);
      entry.records = build->records[n];
    }
    checkpoint.records = entry.records.size();
    info.guarantee = std::min(info.guarantee, node.descriptor.recovery);
    if (checkpoint.buffered_packets > 0) {
      Result<std::string> ns = state_namespace(n, run_id).path();
      if (!ns.ok()) {
        status = ns.status();
        break;
      }
      entry.groups_key = *ns + "/checkpoint-" + std::to_string(build->id) + ".groups";
      status = store_->write(entry.groups_key, encode_groups(build->groups[n]));
      written.push_back(entry.groups_key);
    }
    entry.runtime = runtime[n];
    entry.runtime_epochs.assign(runtime_epochs[n].begin(), runtime_epochs[n].end());
    info.nodes.push_back(checkpoint);
    manifest.nodes.push_back(std::move(entry));
  }
  info.exactly_once =
      info.guarantee == RecoveryCapability::TransactionalIdempotent && sources_resume;
  info.completed_ns = wall_ns();
  if (status.ok()) {
    status = store_->write(build->location + "/manifest", encode_manifest(manifest));
  }
  if (!status.ok()) {
    remove_records(*store_, *build, written);
    return Status(status.code(), "graph '" + graph_.name() + "': checkpoint '" + name +
                                     "' could not be written: " + status.message());
  }
  log(LogLevel::Info, graph_.name(),
      "checkpoint '" + name + "' #" + std::to_string(info.id) + " committed at '" + info.location +
          "' (barrier " + std::to_string(info.barrier_id) + ", config epoch " +
          std::to_string(info.config_epoch) + ")");
  return info;
}

// ---- Restore ----

Status InstanceCore::load_restore(const Manifest& manifest) {
  const std::string where =
      "graph '" + graph_.name() + "': restore of '" + options_.restore_from + "'";
  if (manifest.info.graph != graph_.name()) {
    return failed_precondition_error(where + ": the checkpoint belongs to graph '" +
                                     manifest.info.graph + "'");
  }
  const auto find_saved = [&manifest](const std::string& id) -> const ManifestNode* {
    for (const ManifestNode& node : manifest.nodes) {
      if (node.info.node == id) {
        return &node;
      }
    }
    return nullptr;
  };
  for (const ManifestNode& saved : manifest.nodes) {
    const GraphNode* node = graph_.find_node(saved.info.node);
    if (node == nullptr) {
      return failed_precondition_error(where + ": the graph has no node '" + saved.info.node + "'");
    }
    if (node->type_id != saved.info.type_id) {
      return failed_precondition_error(where + ": node '" + saved.info.node + "' is of type '" +
                                       node->type_id + "', the checkpoint has '" +
                                       saved.info.type_id + "'");
    }
  }
  // Validate every node before reading any record (no partial restore).
  std::vector<std::vector<const StateMigrator*>> paths(nodes_.size());
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    const NodeRuntime& node = *nodes_[n];
    if (node.role != NodeRole::User) {
      continue;
    }
    const ManifestNode* saved = find_saved(node.id);
    if (saved == nullptr) {
      if (snapshots_state(node.descriptor.state)) {
        return failed_precondition_error(where + ": stateful node '" + node.id +
                                         "' is not in the checkpoint");
      }
      continue;
    }
    Result<std::vector<const StateMigrator*>> path = migration_path(
        node.descriptor, saved->info.state_schema_version, node.descriptor.state_schema_version);
    if (!path.ok()) {
      return failed_precondition_error(where + ": node '" + node.id +
                                       "': " + path.status().message());
    }
    paths[n] = std::move(path).value();
  }
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    NodeRuntime& node = *nodes_[n];
    if (node.role != NodeRole::User) {
      continue;
    }
    node.restore.restoring = true;
    node.restore.checkpoint = manifest.info.id;
    for (const SourceCheckpoint& source : manifest.info.sources) {
      if (source.node == node.id) {
        node.restore.has_source = true;
        node.restore.source = source;
      }
    }
    const ManifestNode* saved = find_saved(node.id);
    if (saved == nullptr) {
      continue;
    }
    for (const RecordKey& key : saved->records) {
      Result<StateBlob> data = store_->read(key.key);
      if (!data.ok()) {
        return Status(data.status().code() == StatusCode::NotFound ? StatusCode::DataLoss
                                                                   : data.status().code(),
                      where + ": node '" + node.id + "': record '" + key.name +
                          "': " + data.status().message());
      }
      node.restore.records.push_back(StateRecord{key.stream_key, key.name, std::move(*data)});
    }
    for (const StateMigrator* migrator : paths[n]) {
      const Status status = migrator->migrate(node.restore.records);
      if (!status.ok()) {
        return {status.code(), where + ": node '" + node.id + "': state migration from version " +
                                   std::to_string(migrator->from_version) + " to " +
                                   std::to_string(migrator->to_version) +
                                   " failed: " + status.message()};
      }
    }
    if (!saved->groups_key.empty()) {
      Result<StateBlob> data = store_->read(saved->groups_key);
      if (!data.ok()) {
        return Status(
            StatusCode::DataLoss,
            where + ": node '" + node.id + "': Input Group record: " + data.status().message());
      }
      Result<std::vector<GroupSnapshot>> groups = decode_groups(*data, environment_.spill_pool);
      if (!groups.ok()) {
        return Status(groups.status().code(),
                      where + ": node '" + node.id + "': " + groups.status().message());
      }
      node.restore_groups = std::move(groups).value();
    }
  }
  restored_ = true;
  return {};
}

Status InstanceCore::restore_groups() {
  const std::int64_t now = monotonic_ns();
  const std::scoped_lock lock(mutex_);
  for (const auto& runtime : nodes_) {
    NodeRuntime& node = *runtime;
    for (const GroupSnapshot& snapshot : node.restore_groups) {
      const auto it =
          std::find_if(node.groups.begin(), node.groups.end(),
                       [&snapshot](const auto& group) { return group->id() == snapshot.group; });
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
