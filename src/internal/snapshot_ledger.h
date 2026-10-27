// Lifetime of the State Snapshots that later Runs bind (FR-RUN-008): the frozen State
// Snapshot of a finished Run's Main phase stays in the state store until it is released, and a
// rerun of Finalize or Cleanup holds it until that rerun ends.
#pragma once

#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "flowengine/state.h"
#include "flowengine/status.h"

namespace fe::detail {

// Hold counts per snapshot location (CheckpointInfo::location). Thread-safe; its mutex is a
// leaf lock (the store is called with it held, nothing else is).
class SnapshotLedger {
 public:
  // `store`: EngineOptions::state_store (null = no snapshot can exist).
  explicit SnapshotLedger(std::shared_ptr<StateStore> store) noexcept : store_(std::move(store)) {}

  // Adds a hold on the snapshot at `location`. FailedPrecondition when it was released (also
  // while a hold keeps its records) or its records are gone from the store.
  Status hold(std::string_view location);
  // Drops one hold; the last one removes the records of a pending release. Returns the error
  // of removing them (records that could not be removed stay).
  Status unhold(std::string_view location);
  // Releases the snapshot: its records are removed now, or, while Runs hold it, when the last
  // hold ends; from now on hold() refuses it. NotFound when the store has no snapshot there.
  Status release(std::string_view location);

 private:
  struct Entry {
    std::size_t holds = 0;
    bool released = false;
  };

  // Removes the manifest first (readers then see no snapshot), then its records.
  Status remove_locked(const std::string& location);

  std::shared_ptr<StateStore> store_;
  std::mutex mutex_;
  std::map<std::string, Entry, std::less<>> entries_;
};

}  // namespace fe::detail
