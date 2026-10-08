// State namespaces, state stores, recovery declarations and state migration (PRD §14.1-14.2,
// FR-STATE-001..003, 010..013).
//
// Namespace (FR-STATE-001). Every state record lives under
//   <project>/plan-<run plan revision>/<graph>@<graph revision>/<deployment>/run-<run id>/
//   <phase>/<node instance>/v<state schema version>/key-<stream key>
// so different Runs, phases and node instances never share state implicitly. Nodes never
// name keys themselves: they write records through SnapshotContext and read them back
// through InitializeStateContext, scoped to their own namespace.
//
// Stores (FR-STATE-002). StateStore is the storage interface (databases and object stores
// plug in through it); the engine ships an in-memory store and a file store whose writes
// are atomic (temporary file + rename), so a reader sees a record completely or not at
// all. The file store does not fsync: records survive a process crash, not a power loss.
//
// Checkpoints (FR-STATE-003/010) are taken with GraphInstance::checkpoint() (see
// flowengine/engine.h) and restored by creating a new instance with
// InstanceOptions::restore_from. Their metadata is read with read_checkpoint().
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/status.h"

namespace fe {

// What a node, source or sink guarantees after a failure and restore (FR-STATE-011).
enum class RecoveryCapability : std::uint8_t {
  // Nothing: data may be lost or duplicated.
  None = 0,
  // Data may be lost, never duplicated.
  AtMostOnce = 1,
  // Data is never lost; replayed data may be duplicated.
  AtLeastOnce = 2,
  // Replayed data has no visible effect (transactional or idempotent outputs).
  TransactionalIdempotent = 3,
};

std::string_view recovery_capability_name(RecoveryCapability capability) noexcept;

// Components of a state namespace (FR-STATE-001). Text components use letters, digits,
// '_', '-' and '.'; empty text becomes "default" (deployment) or "none" (phase).
struct StateNamespace {
  std::string project = "default";
  std::uint64_t run_plan_revision = 0;
  std::string graph;
  std::uint64_t graph_revision = 0;
  std::string deployment;
  std::uint64_t run_id = 0;
  std::string phase;
  std::string node;
  std::uint32_t schema_version = 1;
  std::uint64_t stream_key = 0;

  // The key prefix (see the header comment); InvalidArgument for a bad component.
  Result<std::string> path() const;
};

using StateBlob = std::vector<std::uint8_t>;

// Checks a store key: '/'-separated segments of letters, digits, '_', '-', '.' and '@',
// none empty, "." or "..".
Status validate_state_key(std::string_view key);

// Key/value storage of state records and checkpoint manifests. Implementations must be
// thread-safe; write() replaces a record atomically.
class StateStore {
 public:
  StateStore() = default;
  virtual ~StateStore() = default;
  StateStore(const StateStore&) = delete;
  StateStore& operator=(const StateStore&) = delete;
  StateStore(StateStore&&) = delete;
  StateStore& operator=(StateStore&&) = delete;

  virtual Status write(std::string_view key, const StateBlob& data) = 0;
  // NotFound when absent.
  virtual Result<StateBlob> read(std::string_view key) const = 0;
  // OK when absent.
  virtual Status remove(std::string_view key) = 0;
  // Keys equal to `prefix` or below it ("<prefix>/..."), sorted.
  virtual Result<std::vector<std::string>> list(std::string_view prefix) const = 0;
};

// In-memory store (lost with the process).
std::shared_ptr<StateStore> make_memory_state_store();
// File store under `directory` (created if missing): one file per key, written to a
// temporary file in the same directory and renamed into place.
Result<std::shared_ptr<StateStore>> make_file_state_store(const std::string& directory);

// One state record of a node: a name and, for Keyed state, the stream key.
struct StateRecord {
  std::uint64_t stream_key = 0;
  // Letters, digits, '_', '-' and '.'.
  std::string name;
  StateBlob data;
};

using StateRecords = std::vector<StateRecord>;

// Converts a node's state records from state schema `from_version` to `to_version`
// (FR-STATE-013). Restore chains migrators from the checkpoint's version up to the node
// type's NodeDescriptor::state_schema_version; without a complete chain the restore fails
// with FailedPrecondition before any node runs.
struct StateMigrator {
  std::uint32_t from_version = 0;
  std::uint32_t to_version = 0;
  std::function<Status(StateRecords& records)> migrate;
};

}  // namespace fe
