// Artifacts (PRD §14.3, FR-ART-001..004, minimal): typed, immutable result handles that
// cross node, phase and run boundaries, and the per-engine Artifact Catalog.
//
// Nodes of a Run Plan phase publish artifacts through PhaseContext (flowengine/
// phase_context.h). A published artifact is a candidate until its phase commits: then a
// file artifact is moved from its temporary path to its final path with an atomic rename
// and the artifact is registered in the engine's catalog (FR-ART-003). A phase that fails
// or is canceled discards its candidates and deletes their files. Committed artifacts are
// immutable (FR-ART-002): a new result is a new artifact with a new id.
//
// Reference counting (FR-ART-004): the catalog keeps a reference count per artifact.
// A Run holds a reference on every artifact a phase binding of its plan consumes and on
// every artifact of its PreparedRunContext, until the Run ends; users add references with
// pin(). remove() refuses an artifact that is still referenced. Artifact handles keep the
// metadata (and a memory artifact's buffer) alive, not the catalog entry or the file.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/buffer_view.h"
#include "flowengine/source.h"
#include "flowengine/status.h"

namespace fe {

// Phase of a Run Plan (PRD §7, see flowengine/run_plan.h), in execution order.
enum class PhaseKind : std::uint8_t {
  Prepare = 0,
  Main = 1,
  Finalize = 2,
  Cleanup = 3,
};

inline constexpr std::size_t kPhaseCount = 4;

std::string_view phase_kind_name(PhaseKind phase) noexcept;

// Where an artifact's content lives.
enum class StorageDomain : std::uint8_t {
  // An immutable BufferView in process memory (zero-copy).
  Memory = 0,
  // A local file under EngineOptions::artifact_directory.
  File = 1,
};

std::string_view storage_domain_name(StorageDomain storage) noexcept;

// The consistency point a Finalize freeze froze its participants at (FR-FINAL-001): every
// participant of the freeze sees the same point, and it is recorded in the State Snapshot
// and in every artifact the participants export (see PhaseOptions::freeze in
// flowengine/run_plan.h).
struct FreezePoint {
  // The Run (not the graph run).
  std::uint64_t run_id = 0;
  // The Finalize Barrier, established once the Main graph run drained; its id follows the
  // ids of the barriers injected during that graph run.
  std::uint64_t barrier_id = 0;
  std::string barrier_name;
  std::string graph;
  std::uint64_t graph_revision = 0;
  // The Config Epoch every participant was at.
  std::uint64_t config_epoch = 0;
  // Source Range: the position of every source at the barrier, in graph order.
  std::vector<SourceCheckpoint> sources;
  // Participating node instances, in graph order.
  std::vector<std::string> participants;
  // Location (CheckpointInfo::location) of the State Snapshot in the graph instance's
  // state store; empty until the participants' state was frozen.
  std::string snapshot_location;
  // The Membership Epoch of the graph instance (InstanceOptions::membership_epoch); every
  // participant belongs to that instance, so all share it.
  std::uint64_t membership_epoch = 0;
};

// Metadata of an artifact (FR-ART-001).
struct ArtifactInfo {
  // Engine-unique catalog id (assigned when the producing phase commits).
  std::uint64_t id = 0;
  // Name declared by the producing phase (ArtifactDecl::name).
  std::string name;
  // Type and schema version declared by the producing phase.
  std::string type;
  std::uint32_t schema_version = 0;
  // Producer: Run, phase, attempt and node instance ID.
  std::uint64_t run_id = 0;
  PhaseKind phase = PhaseKind::Main;
  std::uint32_t attempt = 0;
  std::string producer_node;
  StorageDomain storage = StorageDomain::Memory;
  // File: the committed file's path. Memory: "memory://run-<run>/<phase>/<name>".
  std::string uri;
  std::uint64_t size = 0;
  // 64-bit FNV-1a of the content.
  std::uint64_t checksum = 0;
  // Config Epoch of the producing graph instance when the artifact was published
  // (FR-CONFIG-022).
  std::uint64_t config_epoch = 0;
  // Set for artifacts exported by a Finalize freeze (Node::export_artifact()).
  std::optional<FreezePoint> freeze;
};

namespace detail {
struct ArtifactData;
struct ArtifactAccess;
class CatalogCore;
}  // namespace detail

// Shared, immutable handle to an artifact. Copies share the same data.
class Artifact {
 public:
  Artifact() noexcept = default;

  bool valid() const noexcept { return data_ != nullptr; }
  // Precondition: valid().
  const ArtifactInfo& info() const noexcept;
  // Memory artifacts: the content (shares the buffer, never copies it). An invalid view
  // for file artifacts (read the file at info().uri).
  const BufferView& data() const noexcept;

 private:
  friend struct detail::ArtifactAccess;
  explicit Artifact(std::shared_ptr<const detail::ArtifactData> data) noexcept;

  std::shared_ptr<const detail::ArtifactData> data_;
};

// The engine's Artifact Catalog (Engine::artifacts()). A handle: copies share the same
// catalog, which lives as long as the engine or any handle. Thread-safe.
class ArtifactCatalog {
 public:
  // NotFound for an unknown (or removed) id.
  Result<Artifact> find(std::uint64_t id) const;
  // Metadata of every registered artifact, by increasing id.
  std::vector<ArtifactInfo> list() const;
  std::size_t size() const;

  // Adds / removes a user reference (a "pin"). NotFound for an unknown id;
  // unpin() fails with FailedPrecondition when the artifact has no pin.
  Status pin(std::uint64_t id);
  Status unpin(std::uint64_t id);
  // Current references (Run bindings + pins). NotFound for an unknown id.
  Result<std::uint32_t> references(std::uint64_t id) const;
  // Unregisters an unreferenced artifact and deletes its file. FailedPrecondition while
  // it is referenced; NotFound for an unknown id; the file deletion error otherwise (the
  // artifact stays registered then).
  Status remove(std::uint64_t id);

 private:
  friend struct detail::ArtifactAccess;
  explicit ArtifactCatalog(std::shared_ptr<detail::CatalogCore> core) noexcept;

  std::shared_ptr<detail::CatalogCore> core_;
};

}  // namespace fe
