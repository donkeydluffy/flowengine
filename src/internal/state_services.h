// Checkpoint and restore internals (flowengine/state.h): the checkpoint being built, the
// writer behind SnapshotContext, the restore view behind InitializeStateContext, and the
// checkpoint record formats.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/node.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "internal/input_group.h"

namespace fe::detail {

// Where one node's checkpoint records are stored.
struct RecordKey {
  std::uint64_t stream_key = 0;
  std::string name;
  std::string key;
};

// A checkpoint in progress. The instance lock guards everything except `mutex` members.
struct CheckpointBuild {
  std::uint64_t id = 0;
  // "<id>-<wall clock ns>": names the checkpoint's keys uniquely, also across processes
  // (run and checkpoint ids restart in every process, e.g. after a restore).
  std::string token;
  std::string name;
  std::uint64_t run_id = 0;
  std::uint64_t barrier = 0;
  std::uint64_t config_epoch = 0;
  // Per node: the runtime config layer and its epochs when the barrier was injected.
  std::vector<ParamSet> runtime;
  std::vector<std::vector<std::pair<std::string, std::uint64_t>>> runtime_epochs;
  // Store key prefix of the manifest ("<...>/checkpoints/<id>").
  std::string location;
  // Per node (instance node index): captured at the barrier, the node's epoch then, and
  // its Input Group state.
  std::vector<bool> captured;
  std::vector<std::uint64_t> node_epoch;
  std::vector<std::vector<GroupSnapshot>> groups;
  // Snapshot activations dispatched and not finished.
  std::size_t outstanding = 0;

  // Written by snapshot activations (no instance lock).
  std::mutex mutex;
  bool abandoned = false;
  Status error;
  // Per node: records written.
  std::vector<std::vector<RecordKey>> records;
};

// A Finalize freeze in progress (instance_state.cpp). Owned by the freezing thread.
struct FreezeBuild {
  FreezePoint point;
  // Participants (instance node indices, graph order), and those whose prepare_freeze()
  // succeeded.
  std::vector<std::size_t> members;
  std::vector<std::size_t> ready;
  // The State Snapshot: a checkpoint of the drained instance at the Finalize Barrier.
  std::shared_ptr<CheckpointBuild> snapshot;
  BarrierInfo barrier;
  // Store keys written besides the node records (Input Group records, the manifest).
  std::vector<std::string> written;
};

// Behind SnapshotContext: writes one node's records of one checkpoint.
class SnapshotWriter {
 public:
  // `prefix(stream_key)` gives the node's namespace path for a stream key.
  SnapshotWriter(std::shared_ptr<CheckpointBuild> build, std::size_t node,
                 std::shared_ptr<StateStore> store, StateNamespace ns) noexcept
      : build_(std::move(build)), node_(node), store_(std::move(store)), ns_(std::move(ns)) {}

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): name, data, then stream key.
  Status write(std::string_view name, const StateBlob& data, std::uint64_t stream_key);
  std::uint64_t checkpoint_id() const noexcept { return build_->id; }
  std::uint64_t barrier_id() const noexcept { return build_->barrier; }

 private:
  std::shared_ptr<CheckpointBuild> build_;
  std::size_t node_;
  std::shared_ptr<StateStore> store_;
  StateNamespace ns_;
};

// Behind InitializeStateContext.
class RestoreView {
 public:
  bool restoring = false;
  std::uint64_t checkpoint = 0;
  StateRecords records;
  bool has_source = false;
  SourceCheckpoint source;
};

// One node of a manifest.
struct ManifestNode {
  NodeCheckpoint info;
  std::vector<RecordKey> records;
  // Store key of the encoded Input Group snapshots (empty: none buffered).
  std::string groups_key;
  // Runtime layer of the override chain and the epoch each value was set in.
  ParamSet runtime;
  std::vector<std::pair<std::string, std::uint64_t>> runtime_epochs;
};

// The commit record of a checkpoint ("<location>/manifest").
struct Manifest {
  CheckpointInfo info;
  std::vector<ManifestNode> nodes;
};

StateBlob encode_manifest(const Manifest& manifest);
Result<Manifest> decode_manifest(const StateBlob& data);
Result<Manifest> read_manifest(const StateStore& store, std::string_view location);

// Input Group snapshots of one node, packets with their payload bytes. Restored payloads
// are copied into `pool`.
StateBlob encode_groups(const std::vector<GroupSnapshot>& groups);
// Writes encode_groups(groups) to `store` under `key`; FailedPrecondition when a queued packet
// has a payload outside host memory (GpuDevice), whose bytes cannot be written.
Status write_groups(StateStore& store, std::string_view key,
                    const std::vector<GroupSnapshot>& groups);
Result<std::vector<GroupSnapshot>> decode_groups(const StateBlob& data, const BufferPool& pool);

// The chain of migrators from `from` to `to` (in order); FailedPrecondition naming both
// versions when there is none.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): from, then to.
Result<std::vector<const StateMigrator*>> migration_path(const NodeDescriptor& descriptor,
                                                         std::uint32_t from, std::uint32_t to);

// Whether checkpoints call Node::snapshot() for this state kind.
bool snapshots_state(StateKind kind) noexcept;

// Why a checkpoint of graph `saved_graph` holding the nodes `saved` cannot be restored into
// `graph` (InstanceOptions::restore_from, check_cutover()), in the order a restore reports
// them: another graph; a saved node missing from `graph` or of another type; then, in
// `graph`'s node order, a stateful node that was not saved or a state schema version
// without a migration path. Empty when the restore can proceed. The nodes of a membership
// change (InstanceOptions::membership_change) are exempt: a saved node that left need not be
// in `graph`, a stateful node that joined need not be saved; a node listed as left that is
// still in `graph` or was not saved, or listed as joined that is not in `graph` or was saved,
// is an issue (the lists must name exactly the nodes that changed).
struct RestoreIssue {
  std::string node;
  std::string message;
};
std::vector<RestoreIssue> restore_issues(std::string_view saved_graph,
                                         const std::vector<NodeCheckpoint>& saved,
                                         const GraphRevision& graph,
                                         const MembershipChange& change);

}  // namespace fe::detail
