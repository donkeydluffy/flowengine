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
// pin(). A recording (flowengine/recording/recording.h) holds every artifact it lists in its
// ArtifactManifest entries while its directory exists, stopped or not (CatalogEntry::recordings
// names it by that absolute directory, local files only). Deleting a recording means removing
// its directory: its references are released by the next cleanup that would remove the
// artifact otherwise (a retention sweep, at engine start too, or remove()); only a directory
// that is certainly gone releases them, not one that cannot be read. A recording that holds a
// FailureCleanup::Delete artifact when its Run fails keeps it as a pin would; failure cleanup
// does not come back for it. remove() refuses an artifact that is still referenced. Artifact
// handles keep the metadata (and a memory artifact's buffer) alive, not the catalog entry or
// the file.
//
// Persistence (EngineOptions::persist_artifact_catalog): the catalog of file artifacts is
// kept in an index file (".catalog") in the artifact directory, rewritten atomically
// (temporary file, then rename) whenever it changes. Engine::create() reloads it: every file is
// checked against its recorded size and checksums, and an entry whose file is missing or differs
// stays listed with ArtifactState::Missing / Damaged (the file is never deleted for it). Temporary
// files a crashed engine left in the staging directory are deleted. Pins and recording references
// persist; Run references do not (Runs do not survive the engine). Memory artifacts are not
// persisted. An artifact directory has one engine at a time: two engines sharing one would
// overwrite each other's index. An index this version cannot read fails Engine::create() with
// DataLoss.
//
// Retention (FR-ART-004, FR-BIND-003): each artifact carries the policy its declaration
// gave it (ArtifactPolicy). A retention sweep runs when the engine starts, after every phase
// commit and on ArtifactCatalog::sweep(); it removes artifacts whose keep-for period has
// passed or that have keep_last newer Ok artifacts of the same name and type, and never an
// artifact that is referenced or not ArtifactState::Ok. Artifacts with
// FailureCleanup::Delete of a Run that has not succeeded yet count as newer, and can be
// bound across Runs, only once that Run succeeded.
//
// Handles (FR-ART-005): "artifact://<engine>/<id>" names an artifact outside the engine's
// process without its path: <engine> is the engine's ID (EngineOptions::engine_id; "local"
// when not set; flowengine-service uses its repository ID, which survives restarts) and
// <id> the catalog id in decimal (engines left at "local" give handles that do not tell them
// apart; give each its own ID where handles leave the process). Process plugins and remote
// nodes read artifacts by handle through their data channel (docs/plugin-sdk.md
// "Artifacts"), when the artifact's policy says remote_readable.
//
// Artifacts of other engines (D11, docs/control-api.md "Cross-engine artifacts"): a cross-Run
// binding with a handle (PhaseBinding::handle) binds the artifact it names. A handle of
// another engine is resolved through the catalog's fetcher (ArtifactCatalog::set_fetcher(),
// which an engine manager, flowengine-service --manage, sets): the other engine exports the
// artifact (remote_readable and shareable_across_runs only), and the engine keeps a cached
// copy, a file artifact whose ArtifactInfo::origin is the handle. A cached copy whose SHA-256
// equals the original's is used again; otherwise the content is fetched into the staging
// directory, its size and checksums are verified against the original's, and only then is it
// registered (FR-ART-003). Cached copies are not shareable across Runs, not remote readable,
// and kept for kCachedArtifactKeepForNs after they were fetched (never while a Run binds them or
// a recording of this engine lists them; the other engine's artifact gets no reference from it).
// There is no replication protocol: the other engine's artifact stays its own.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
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

// What happens to a committed artifact when its Run does not succeed (FR-BIND-003).
enum class FailureCleanup : std::uint8_t {
  // Kept like the artifacts of a successful Run.
  Keep = 0,
  // Removed when the Run ends with an outcome other than Succeeded, unless it is still
  // referenced then (e.g. pinned, or bound by another Run).
  Delete = 1,
};

std::string_view failure_cleanup_name(FailureCleanup cleanup) noexcept;

// Retention and access policy of an artifact (FR-ART-004, FR-BIND-003), declared with it
// in the Run Plan (PhaseOptions::artifact_policies) and kept with it in the catalog. The
// defaults keep an artifact until it is removed.
struct ArtifactPolicy {
  // A retention sweep removes the artifact once this long has passed since its commit
  // (wall clock), in nanoseconds; 0 = no limit.
  std::int64_t keep_for_ns = 0;
  // A retention sweep removes the artifact once the catalog has this many newer Ok
  // artifacts of the same name and type; 0 = no limit.
  std::uint32_t keep_last = 0;
  // Later Runs may bind it (PhaseBinding::cross_run).
  bool shareable_across_runs = false;
  // It may be read from outside the engine's process: by process plugins and remote nodes
  // through their data channel (by handle, see "Handles" above).
  bool remote_readable = false;
  FailureCleanup failure_cleanup = FailureCleanup::Keep;
  // Encryption at rest: "none" only (RunPlanBuilder::build() refuses anything else).
  std::string encryption = "none";
};

// What the engine found when it reloaded a file artifact (see "Persistence" above).
enum class ArtifactState : std::uint8_t {
  Ok = 0,
  // The file is gone.
  Missing = 1,
  // The file's size or checksum differs from the recorded one, or it cannot be read.
  Damaged = 2,
};

std::string_view artifact_state_name(ArtifactState state) noexcept;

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
  // File artifacts: SHA-256 of the content, 64 lowercase hex digits; empty for memory
  // artifacts and where the platform offers no SHA-256 (then `checksum` alone is checked).
  std::string sha256;
  // Config Epoch of the producing graph instance when the artifact was published
  // (FR-CONFIG-022).
  std::uint64_t config_epoch = 0;
  // Set for artifacts exported by a Finalize freeze (Node::export_artifact()).
  std::optional<FreezePoint> freeze;
  // Wall clock (system_clock since the epoch) of the commit, nanoseconds.
  std::int64_t committed_wall_ns = 0;
  // From the producing phase's options (PhaseOptions::artifact_policies).
  ArtifactPolicy policy;
  // Ok, or what reloading the catalog found; `problem` then says what.
  ArtifactState state = ArtifactState::Ok;
  std::string problem;
  // A cached copy of another engine's artifact (see "Artifacts of other engines" above): the
  // original's handle ("artifact://<engine>/<id>"); empty for artifacts produced here.
  std::string origin;
};

// An artifact of the catalog with its references (ArtifactCatalog::entries()).
struct CatalogEntry {
  ArtifactInfo info;
  // User references (pin()); they persist with the catalog.
  std::uint32_t pins = 0;
  // References held by Runs (bindings, PreparedRunContext) and by exports to other engines
  // (leases, until their download token expires or its content was streamed).
  std::uint32_t retains = 0;
  // Recordings that recorded it and still hold it (see "Reference counting" above), by their
  // absolute directories; they persist with the catalog.
  std::vector<std::string> recordings;
};

// What Engine::create() found in the artifact directory (ArtifactCatalog::load_report()).
struct CatalogLoadReport {
  // An index was read.
  bool loaded = false;
  // File artifacts registered from the index, and how many of them are not Ok.
  std::size_t artifacts = 0;
  std::size_t missing = 0;
  std::size_t damaged = 0;
  // Temporary files of interrupted commits deleted.
  std::size_t orphans_removed = 0;
  // Artifacts the start-up retention sweep removed.
  std::size_t expired = 0;
};

// Engine ID of an engine whose EngineOptions::engine_id is empty.
inline constexpr std::string_view kDefaultEngineId = "local";

// An engine ID: 1 to 64 letters, digits, '.', '_' and '-'.
bool valid_engine_id(std::string_view engine) noexcept;

// The parts of an artifact handle.
struct ArtifactHandle {
  std::string engine;
  std::uint64_t id = 0;
};

// "artifact://<engine>/<id>". Precondition: valid_engine_id(engine).
std::string format_artifact_handle(std::string_view engine, std::uint64_t id);
// InvalidArgument unless `text` is "artifact://<engine>/<id>" with a valid engine ID and a
// decimal id >= 1 without leading zeros.
Result<ArtifactHandle> parse_artifact_handle(std::string_view text);

// How long a cached copy of another engine's artifact is kept after it was fetched
// (ArtifactPolicy::keep_for_ns of the copy): 24 hours.
inline constexpr std::int64_t kCachedArtifactKeepForNs = 86'400'000'000'000;

// Fetches the artifact `handle` names from its engine (another engine than the catalog's): asks
// that engine to export it, then calls `destination` with the artifact as that engine lists it
// (its id, name, type, schema version, producer, phase, storage, size, checksums, policy and
// state; `uri` empty). When `destination` returns a path, writes the content to that new file;
// when it returns an empty path (a cached copy is used), fetches nothing; when it fails, returns
// its error. Returns the listed artifact. Errors: Unavailable when the engine cannot be reached,
// NotFound when no engine of that ID is known or it has no such artifact, PermissionDenied when it
// does not export the artifact, DataLoss when the content ended early, DeadlineExceeded when the
// fetch took longer than the fetcher allows (it deletes nothing: the catalog deletes the file
// after any error). Called on a Run's driver thread; must be thread-safe.
using ArtifactFetcher = std::function<Result<ArtifactInfo>(
    const ArtifactHandle& handle,
    const std::function<Result<std::string>(const ArtifactInfo& listed)>& destination)>;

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
  // Current references (Run bindings, export leases and pins). NotFound for an unknown id.
  Result<std::uint32_t> references(std::uint64_t id) const;
  // Unregisters an unreferenced artifact and deletes its file. FailedPrecondition while
  // it is referenced; NotFound for an unknown id; the file deletion error otherwise (the
  // artifact stays registered then).
  Status remove(std::uint64_t id);

  // Every registered artifact with its references, by increasing id.
  std::vector<CatalogEntry> entries() const;
  // NotFound for an unknown id.
  Result<CatalogEntry> entry(std::uint64_t id) const;
  // Runs a retention sweep now (see "Retention" above); the ids it removed.
  std::vector<std::uint64_t> sweep();
  // The artifact directory (EngineOptions::artifact_directory, or the one the engine chose).
  const std::string& directory() const noexcept;
  // The engine ID of handles (see "Handles" above).
  const std::string& engine_id() const noexcept;
  // "artifact://<engine_id()>/<id>".
  std::string handle(std::uint64_t id) const;
  // A file artifact's path relative to directory(), with '/' separators
  // ("run-3/main/model"); a memory artifact's URI.
  std::string relative_uri(const ArtifactInfo& info) const;
  const CatalogLoadReport& load_report() const noexcept;
  // Resolves handles of other engines (see "Artifacts of other engines" above); an empty
  // function (the default) refuses them with FailedPrecondition. Calls in progress finish
  // with the fetcher they started with.
  void set_fetcher(ArtifactFetcher fetcher);

 private:
  friend struct detail::ArtifactAccess;
  explicit ArtifactCatalog(std::shared_ptr<detail::CatalogCore> core) noexcept;

  std::shared_ptr<detail::CatalogCore> core_;
};

}  // namespace fe
