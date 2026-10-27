// Hold counts and release of State Snapshots (internal/snapshot_ledger.h).
#include "internal/snapshot_ledger.h"

#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/state.h"
#include "flowengine/status.h"

#include "internal/state_services.h"

namespace fe::detail {

Status SnapshotLedger::hold(std::string_view location) {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(location);
  if (it != entries_.end() && it->second.released) {
    return failed_precondition_error("the State Snapshot at '" + std::string(location) +
                                     "' was released");
  }
  if (store_ == nullptr) {
    return failed_precondition_error("the State Snapshot at '" + std::string(location) +
                                     "' is gone: the engine has no state store");
  }
  const Result<Manifest> manifest = read_manifest(*store_, location);
  if (!manifest.ok()) {
    return failed_precondition_error("the State Snapshot at '" + std::string(location) +
                                     "' is gone: " + manifest.status().message());
  }
  ++entries_[std::string(location)].holds;
  return {};
}

Status SnapshotLedger::unhold(std::string_view location) {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(location);
  if (it == entries_.end() || it->second.holds == 0) {
    return {};
  }
  if (--it->second.holds > 0) {
    return {};
  }
  const bool released = it->second.released;
  const std::string key = it->first;
  entries_.erase(it);
  return released ? remove_locked(key) : Status();
}

Status SnapshotLedger::release(std::string_view location) {
  const std::scoped_lock lock(mutex_);
  if (store_ == nullptr || !read_manifest(*store_, location).ok()) {
    return not_found_error("no State Snapshot at '" + std::string(location) + "'");
  }
  const auto it = entries_.find(location);
  if (it != entries_.end() && it->second.holds > 0) {
    it->second.released = true;
    return {};
  }
  return remove_locked(std::string(location));
}

Status SnapshotLedger::remove_locked(const std::string& location) {
  const Result<Manifest> manifest = read_manifest(*store_, location);
  if (!manifest.ok()) {
    return manifest.status().code() == StatusCode::NotFound ? Status() : manifest.status();
  }
  std::vector<std::string> keys;
  for (const ManifestNode& node : manifest->nodes) {
    for (const RecordKey& record : node.records) {
      keys.push_back(record.key);
    }
    if (!node.groups_key.empty()) {
      keys.push_back(node.groups_key);
    }
  }
  Status first = store_->remove(location + "/manifest");
  for (const std::string& key : keys) {
    const Status removed = store_->remove(key);
    if (!removed.ok() && first.ok()) {
      first = removed;
    }
  }
  return first;
}

}  // namespace fe::detail
