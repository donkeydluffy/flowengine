// In-process Control API (PRD §13.7, §19, §20; FR-SEC-001/002/004/007, FR-OBS-014): the
// optional fe_control module, which the flowengine CLI and fe_service (flowengine/service/)
// call. fe_core never depends on it.
//
// A ControlPlane owns one Engine and offers the control plane of PRD §5.1 on top of it:
//   Repository   drafts and published, immutable revisions of graph, Run Plan, deployment
//                and run config documents (flowengine/text/documents.h); publish loads a
//                draft through the builders and stores its canonical form (a Run Plan with
//                its graphs inline, so a revision never changes under it); rollback makes
//                an earlier revision current again. Kept in memory, or under
//                ControlOptions::repository_directory so revisions survive restarts.
//   Deployments  a published graph revision instantiated on the engine (nodes created,
//                configured, prepared, warmed up) with a deployment profile and a run
//                config; runs start, pause, resume, drain and stop on it, runtime config
//                transactions commit to it and Operations are invoked on it; a cutover
//                switches its run to another revision of its graph (Engine::cutover()), and
//                a membership change to a revision with items added to or removed from a
//                device template.
//   Domains      the engine's execution domains: worker count, CPU placement and QoS
//                updated on the Warm path (Engine::update_domain()).
//   Runs       executions of published Run Plans (Engine::start_run).
//   Artifacts    the engine's Artifact Catalog (flowengine/artifact.h): listed, pinned,
//                unpinned and deleted; file locations are given relative to the artifact
//                directory, never as absolute paths.
//   Recording    one recording at a time (with fe_recording), of the graph instances and
//                Runs created while it is active (a tap is chosen per edge when an
//                instance is created, so instances created before it are not recorded),
//                with a policy of recording points, filters, trigger windows and limits;
//                recordings are listed and their timelines read page by page.
//   Shadows      a published graph revision run beside a deployment (with fe_recording),
//                fed the deployment's packets and its outputs compared online.
//   Events      subscriptions to the engine's event stream (flowengine/event.h), and the
//                last event sequence for resynchronization after a reconnect.
//   Diagnostics  a bundle of version, configuration, topology, metrics, logs and system
//                information with every known secret redacted.
//
// Access control. Every call names its caller (Principal) with one of six roles; each call
// needs one Permission and a role grants a fixed set of them:
//   read-only  read                          (documents, status, metrics, events)
//   operate    read, operate                 (run control, Operations, Run Plan runs,
//                                            artifact pin, unpin and delete)
//   configure  read, operate, configure      (+ runtime config transactions, execution
//                                            domain updates)
//   publish    read, operate, configure, publish (+ drafts, publish, rollback, deploy,
//                                            revision cutover, membership changes)
//   debug      read, debug, record           (debug: shadow runs, diagnostic bundle export,
//                                            debug sessions, packet intervention, artifact
//                                            downloads; record: recordings, version
//                                            comparison, repro bundles)
//   admin      every permission              (+ tokens, audit log)
// A call the role does not allow fails with PermissionDenied before its arguments are
// looked at. Tokens authenticate remote callers (authenticate()); a trusted gateway may
// assert the caller's identity instead (authenticate_gateway(), ControlOptions::gateway),
// whose mapped Grants limit permissions to resources (FR-SEC-002): Graph (repository
// documents by name), Deployment (deployments by their graph's name, Run Plan Runs by their
// plan's name), Recording (by name) and Artifact (by name). Such a caller's calls check the
// resource they act on: one it may not read answers as if it did not exist (NotFound), one
// it may read but not change PermissionDenied; lists leave out what it may not read; calls
// that act on no single resource (execution domains, diagnostics, tokens, audit) need the
// permission on every resource. In-process callers such as the CLI pass their principal
// directly (local trust mode, FR-SEC-001). Operations receive the caller's permission names
// on the deployment as OperationRequest::permissions, so an operation whose descriptor
// requires "configure" needs a role holding that permission (admin holds every tag).
//
// Audit (FR-SEC-007). Publish, rollback, deployments (created, cut over, membership changed,
// removed), run start and stop, config transactions and execution domain updates, Operations,
// artifact pins, unpins and deletions, debugging
// (recording, version comparison, shadow run start and stop, every debug session call except
// debug.status), data export (diagnostic and repro bundles, artifact downloads), permission
// changes (tokens) and the commands an engine manager forwards to peer engines (audit_proxy())
// are recorded with the caller, its role (or grants), its gateway identity (asserted groups,
// gateway address), the target, the outcome and a detail, whether they succeed or fail; calls
// refused for lack of permission (on a resource too) and failed authentications are recorded
// as Access.
// Records are appended to ControlOptions::audit_log (JSON lines, flushed per record) and the last
// ones kept in memory; audit() reads older ones (earlier lifetimes too) back from the file.
//
// Secrets (FR-SEC-004). Documents only hold SecretRefs. Values resolved through
// EngineOptions::secret_resolver and token values are remembered so redact() can remove
// them from diagnostic bundles, events and audit details.
//
// Thread-safety: every method may be called from any thread. Calls that wait (wait_run,
// watch_operation) hold no lock of the control plane while waiting.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/control/repro.h"
#include "flowengine/debug.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/metrics.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"
#include "flowengine/text/diff.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"
#include "flowengine/text/validation.h"

namespace fe::control {

enum class Role : std::uint8_t {
  ReadOnly = 0,
  Operate = 1,
  Configure = 2,
  Publish = 3,
  Debug = 4,
  Admin = 5,
};

inline constexpr std::size_t kRoleCount = 6;

// "read-only", "operate", "configure", "publish", "debug", "admin".
std::string_view role_name(Role role) noexcept;
// InvalidArgument for another name.
Result<Role> parse_role(std::string_view name);

enum class Permission : std::uint8_t {
  Read = 0,
  Operate = 1,
  Configure = 2,
  Publish = 3,
  // Debug sessions, shadow runs, diagnostic bundles, artifact downloads.
  Debug = 4,
  Admin = 5,
  // Recordings started and stopped, version comparison and repro bundles from recordings
  // (split from Debug; the debug role holds both).
  Record = 6,
};

inline constexpr std::size_t kPermissionCount = 7;

// "read", "operate", "configure", "publish", "debug", "admin", "record".
std::string_view permission_name(Permission permission) noexcept;
// InvalidArgument for another name.
Result<Permission> parse_permission(std::string_view name);
// Whether `role` grants `permission` (see the header comment).
bool role_allows(Role role, Permission permission) noexcept;

// Resource kinds a grant can be limited to (FR-SEC-002).
enum class ResourceKind : std::uint8_t {
  // Repository documents (every kind) by name.
  Graph = 0,
  // Deployments by the name of their graph, Run Plan Runs by the name of their plan.
  Deployment = 1,
  // Recordings (and repro bundles) by their name under the recording root.
  Recording = 2,
  // Artifacts of the catalog by name.
  Artifact = 3,
};

inline constexpr std::size_t kResourceKindCount = 4;

// "Graph", "Deployment", "Recording", "Artifact".
std::string_view resource_kind_name(ResourceKind kind) noexcept;
// InvalidArgument for another name.
Result<ResourceKind> parse_resource_kind(std::string_view name);

// Resources of one kind: `name` is a name, a prefix ending in '*' ("line3-*") or "*" (every
// resource of the kind). Names compare exactly, with case.
struct ResourcePattern {
  ResourceKind kind = ResourceKind::Graph;
  std::string name;
};

// Whether `pattern` covers resource `name` of kind `kind`.
bool resource_matches(const ResourcePattern& pattern, ResourceKind kind,
                      std::string_view name) noexcept;

// Permissions on resources.
struct Grant {
  std::vector<Permission> permissions;
  // The resources they apply to; empty = every resource, and the calls that act on no single
  // resource.
  std::vector<ResourcePattern> resources;
};

// The caller of a Control API method.
struct Principal {
  Principal() = default;
  // Principal{name, role}, as before the gateway members were added.
  Principal(std::string principal_name, Role principal_role)
      : name(std::move(principal_name)), role(principal_role) {}

  std::string name;
  Role role = Role::ReadOnly;
  // When not empty, these decide the caller's permissions instead of `role` (a gateway
  // identity's mapped grants; their union applies).
  std::vector<Grant> grants;
  // A gateway identity (authenticate_gateway()): the groups the gateway asserted and the
  // gateway's address ("<host>:<port>"). Empty for token and in-process callers.
  std::vector<std::string> groups;
  std::string gateway;
};

// Whether `caller` holds `permission` on resource `name` of `kind`.
bool principal_allows(const Principal& caller, Permission permission, ResourceKind kind,
                      std::string_view name) noexcept;
// Whether `caller` holds `permission` on every resource (what a call that acts on no single
// resource needs).
bool principal_allows(const Principal& caller, Permission permission) noexcept;
// Whether `caller` holds `permission` on at least one resource.
bool principal_holds(const Principal& caller, Permission permission) noexcept;

// Audit event classes (FR-SEC-007).
enum class AuditClass : std::uint8_t {
  // Drafts saved, revisions published, deployments created, cut over and removed.
  Publish = 0,
  Rollback = 1,
  // Runs started or resumed (deployments and Run Plans).
  RunStart = 2,
  // Runs paused, drained, stopped or canceled.
  RunStop = 3,
  // Runtime config transactions and execution domain updates.
  Config = 4,
  Operation = 5,
  // Recording started or stopped, versions compared, shadow runs started or stopped, debug
  // session calls (breakpoints, steps, inspection, packet intervention; refusals in safe
  // mode included).
  Debug = 6,
  // Data left the engine (diagnostic bundles, repro bundles, artifact downloads).
  Export = 7,
  // Tokens created or revoked.
  Permission = 8,
  // A call refused for lack of permission, or a failed authentication.
  Access = 9,
  // Artifacts pinned, unpinned or deleted.
  Artifact = 10,
  // Commands an engine manager forwarded to a peer service (flowengine-service --manage).
  Proxy = 11,
};

inline constexpr std::size_t kAuditClassCount = 12;

std::string_view audit_class_name(AuditClass audit_class) noexcept;

struct AuditRecord {
  // Increasing from 1; with ControlOptions::audit_log it continues across restarts.
  std::uint64_t sequence = 0;
  // Wall clock (system_clock since the epoch), nanoseconds.
  std::int64_t wall_time_ns = 0;
  AuditClass audit_class = AuditClass::Access;
  // The Control API call ("documents.publish", "deployments.config", ...).
  std::string action;
  std::string principal;
  Role role = Role::ReadOnly;
  // What it acted on ("graph basic", "deployment 3", "token alice").
  std::string target;
  StatusCode outcome = StatusCode::Ok;
  // Arguments summary or the error message, redacted.
  std::string detail;
  // The caller's grants when they decide instead of `role` ("read,operate on Deployment
  // line3-*; read"), else empty.
  std::string grants;
  // The caller's gateway identity: asserted groups and the gateway's address (for a refused
  // assertion, the peer that sent it); empty for token and in-process callers.
  std::vector<std::string> groups;
  std::string gateway;
};

// JSON form of an audit record (one line of the audit log).
text::JsonValue audit_record_to_json(const AuditRecord& record);

// ---- Repository ----

struct DocumentRevision {
  // From 1 per document.
  std::uint64_t revision = 0;
  std::int64_t published_ns = 0;
  std::string publisher;
};

struct DocumentInfo {
  text::DocumentKind kind = text::DocumentKind::Graph;
  std::string name;
  bool has_draft = false;
  // The current revision (0 = none published).
  std::uint64_t current = 0;
  std::vector<DocumentRevision> revisions;
};

// get_document() revision selecting the draft.
inline constexpr std::uint64_t kDraft = ~std::uint64_t{0};

// ---- Deployments and runs ----

struct DeployRequest {
  // Published graph and revision (0 = current).
  std::string graph;
  std::uint64_t revision = 0;
  // Optional current deployment profile and run config documents: their parameter layers,
  // and the run config's Main inputs as the input packets of every run.
  std::string profile;
  std::string run_config;
};

struct DeploymentInfo {
  std::uint64_t id = 0;
  std::string graph;
  std::uint64_t graph_revision = 0;
  std::string profile;
  std::string run_config;
  RunProgress progress;
  // The last run's outcome, once it ended.
  bool has_result = false;
  Status result;
  // Packets that reached each graph output in the current (or last) run; a cutover keeps
  // counting into them.
  std::map<std::string, std::uint64_t> outputs;
  // The last revision cutover (cutover()), whether it succeeded or not; its from_revision and
  // to_revision are repository revisions.
  std::optional<CutoverReport> last_cutover;
};

// A revision cutover of a deployment (Engine::cutover(); docs/control-api.md "Revision
// cutover"): its run switches to another published revision of its graph, instantiated with
// the deployment's profile and run config (their current revisions, as deploy() does).
struct CutoverRequest {
  std::uint64_t deployment = 0;
  // A published revision of the deployment's graph (0 = current).
  std::uint64_t revision = 0;
  // Downgrade to stop/start when the state cannot carry over (otherwise refused).
  bool allow_stop_start = false;
  // Bound on each step, 1..kMaxCutoverTimeoutNs nanoseconds.
  std::int64_t timeout_ns = kDefaultCutoverTimeoutNs;
};

// Bound on a cutover's or a Domain update's steps: the call holds the caller's thread (a
// service connection).
inline constexpr std::int64_t kMaxCutoverTimeoutNs = kDefaultCutoverTimeoutNs;

// An item (device or channel) joining a device template.
struct MembershipItem {
  std::string key;
  // Item parameters: override the template's and the subgraph's defaults.
  std::map<std::string, ParamValue> params;
};

// A membership change of a deployment (FR-GRAPH-009; docs/membership.md): items join and
// leave a device template ("instances" entry with "items") of the graph revision the
// deployment runs, which must be its graph's current revision. The edited document is
// expanded again; the deployment is cut over to it with the next Membership Epoch, the
// nodes of the leaving items dropped and those of the joining items starting fresh; once
// the cutover succeeded, the document is published as the graph's next revision.
struct MembershipRequest {
  std::uint64_t deployment = 0;
  // The template's instance ID.
  std::string instance;
  // Items to add (keys not in the template yet) and keys to remove; at least one, no key in
  // both.
  std::vector<MembershipItem> add;
  std::vector<std::string> remove;
  // Downgrade to stop/start when the state cannot carry over for other reasons.
  bool allow_stop_start = false;
  // Bound on each cutover step, 1..kMaxCutoverTimeoutNs nanoseconds.
  std::int64_t timeout_ns = kDefaultCutoverTimeoutNs;
};

struct MembershipReport {
  std::string instance;
  // Item keys that joined and left.
  std::vector<std::string> added;
  std::vector<std::string> removed;
  // Repository revisions: the one the deployment ran and the one published for the change.
  std::uint64_t from_revision = 0;
  std::uint64_t revision = 0;
  // The old and the new instance's Membership Epoch.
  std::uint64_t previous_membership_epoch = 0;
  std::uint64_t membership_epoch = 0;
  // The cutover (also DeploymentInfo::last_cutover).
  CutoverReport cutover;
};

struct DeploymentMetrics {
  std::vector<NodeMetrics> nodes;
  std::vector<EdgeMetrics> edges;
};

struct PlanRunRequest {
  // Published Run Plan and revision (0 = current); optional profile and run config.
  std::string plan;
  std::uint64_t revision = 0;
  std::string profile;
  std::string run_config;
  // A per-Run run config (scan IDs, devices, input packets) used instead of `run_config`.
  std::optional<text::RunConfigDocument> run_config_document;
};

// A phase of a Run's plan and the graph it executes. Each phase runs its own graph instance
// inside the Run (no deployment), so the graph is what identifies it.
struct PlanRunPhase {
  PhaseKind phase = PhaseKind::Main;
  // The graph as the plan defines it (a Main phase with a device list runs it expanded).
  std::string graph;
  // GraphRevision::revision(): the engine's process-unique number, not a repository revision.
  std::uint64_t graph_revision = 0;
};

struct PlanRunInfo {
  std::uint64_t id = 0;
  std::string plan;
  std::uint64_t plan_revision = 0;
  RunOutcome outcome = RunOutcome::Running;
  std::optional<PhaseKind> current_phase;
  bool done = false;
  // The root cause once done (PlanRunResult::status).
  Status status;
  // A debug breakpoint hit or step happened in the Run (PlanRunResult::debug_tainted, or
  // seen by its open debug session).
  bool debug_tainted = false;
  // A rerun (runs.rerun): the Run it reran a phase of, and the phase.
  std::optional<std::uint64_t> rerun_of;
  std::optional<PhaseKind> rerun_phase;
  // The planned phases, in execution order, with their graphs.
  std::vector<PlanRunPhase> phases;
};

// ---- Recording ----

struct RecordingRequest {
  // A directory that does not hold a recording yet. With ControlOptions::recording_root set,
  // a name (letters, digits, '_', '-', '.') of a directory under that root.
  std::string directory;
  // Packet level of the default policy: "header", "metadata" (default) or "payload".
  std::string level = "metadata";
  // The recording policy in its JSON form (docs/control-api.md "Recording policy": points,
  // filter, mode, trigger, limits, compression). Required: it must set the capacity
  // limits.maxTotalBytes (bytes or "unbounded", FR-REC-005); without points it records every
  // packet of every graph at `level`, plus the timeline and artifact manifests.
  text::JsonValue policy;
};

struct RecordingInfo {
  // The recording is running: false once it is stopped, or stopped by itself (stop_reason).
  bool active = false;
  // The name the recording was started with (RecordingRequest::directory) and the
  // directory it is written to.
  std::string name;
  std::string directory;
  // The policy in effect, in its canonical JSON form (every member present).
  text::JsonValue policy;
  std::uint64_t packets_recorded = 0;
  std::uint64_t packets_dropped = 0;
  std::uint64_t timeline_recorded = 0;
  std::uint64_t bytes_written = 0;
  // Why the last recording stopped (OK for a normal stop).
  Status stop_reason;
};

// A recording directory under ControlOptions::recording_root.
struct RecordingListing {
  std::string name;
  // The active recording.
  bool active = false;
  std::uint64_t segments = 0;
  std::uint64_t bytes = 0;
};

// Filters and page of artifacts.list (empty / 0 / nullopt = any).
struct ArtifactQuery {
  std::string name;
  std::string type;
  std::uint64_t run_id = 0;
  std::optional<StorageDomain> storage;
  std::optional<ArtifactState> state;
  // Only pinned artifacts.
  bool pinned = false;
  // Artifacts with an id greater than this one, at most `limit` (1..kMaxArtifactPage).
  std::uint64_t after = 0;
  std::size_t limit = 100;
};

inline constexpr std::size_t kMaxArtifactPage = 1000;

// An artifact as the Control API shows it.
struct ArtifactListing {
  // info.uri is the absolute path of a file artifact: never sent to callers.
  ArtifactInfo info;
  // File artifacts: the path relative to the artifact directory ("run-3/main/model");
  // memory artifacts: info.uri.
  std::string location;
  // "artifact://<engine>/<id>" (flowengine/artifact.h "Handles").
  std::string handle;
  std::uint32_t pins = 0;
  // References held by running Runs and exports to other engines (leases).
  std::uint32_t retains = 0;
  // Recordings that recorded it and hold it: by name under the recording root, others by the
  // last component of their directory.
  std::vector<std::string> recordings;
};

struct ArtifactPage {
  std::vector<ArtifactListing> artifacts;
  // The id to pass as ArtifactQuery::after for the next page; 0 = this is the last one.
  std::uint64_t next = 0;
};

// A short-lived, single-use download of an artifact's content (artifacts.download, FR-ART-005,
// FR-DATA-024): the content is fetched with GET /v1/artifacts/download/<token> from the data
// endpoint of flowengine-service, not through the JSON API.
struct ArtifactDownload {
  // The credential of the download: hex of 24 random bytes, kept by the control plane only
  // until it is used, expires, or the artifact is deleted.
  std::string token;
  // "/v1/artifacts/download/<token>".
  std::string path;
  // Time left until the token expires.
  std::int64_t expires_in_ns = 0;
  ArtifactListing artifact;
};

// A download token redeemed for the service to stream (ControlPlane::redeem_download()).
struct RedeemedDownload {
  Artifact artifact;
  // The token came from export_artifact(): the artifact stays referenced until the stream
  // ended and the service called release_download() with its id.
  bool held = false;
};

inline constexpr std::int64_t kDefaultDownloadTtlNs = 60'000'000'000;
inline constexpr std::int64_t kMaxDownloadTtlNs = 600'000'000'000;
// Download tokens issued and not used or expired yet, at most.
inline constexpr std::size_t kMaxDownloads = 1024;

// Timeline query over a recording (FR-WEB-061): its header, a page of entries and an
// overview, read through flowengine/recording/reader.h. Packets appear with their header
// and metadata only, never their payloads.
struct TimelineQuery {
  // A recording name under ControlOptions::recording_root (a path when the root is empty);
  // empty = the active or last recording.
  std::string recording;
  // Entry kinds: "packet", "barrier", "error", "config", "phase", "operation", "event",
  // "marker"; empty = all. "error" also matches errored entries of the other kinds.
  std::vector<std::string> kinds;
  // Entries with a recording sequence above `after` (the previous page's `next`).
  std::uint64_t after = 0;
  // Page size, 1..kMaxTimelinePage.
  std::size_t limit = 200;
  // Record time window (recorder clock, inclusive).
  std::int64_t from_time_ns = std::numeric_limits<std::int64_t>::min();
  std::int64_t to_time_ns = std::numeric_limits<std::int64_t>::max();
  // Overview bins over the window (0 = none, at most kMaxTimelineBuckets), estimated from
  // the chunk index without reading chunks.
  std::size_t buckets = 0;
};

inline constexpr std::size_t kMaxTimelinePage = 1000;
inline constexpr std::size_t kMaxTimelineBuckets = 2000;
// Entries and raw chunk bytes a timeline query decodes before it returns an incomplete page
// (whole chunks; at least one).
inline constexpr std::size_t kTimelineScanLimit = 100000;
inline constexpr std::uint64_t kTimelineScanBytes = std::uint64_t{64} << 20U;

// ---- Version comparison ----

// A published graph revision (0 = current).
struct RevisionRef {
  std::string graph;
  std::uint64_t revision = 0;
};

// How one graph output is compared (flowengine/recording/compare.h); outputs without a spec
// are compared by their digests ("exact").
struct ComparatorSpec {
  std::string output;
  // "exact", "float" or "pointcloud".
  std::string kind = "exact";
  // float: tolerances, and the element type ("" = from the data type, "f32", "f64").
  double abs_tolerance = 0.0;
  double rel_tolerance = 0.0;
  std::string element;
  // pointcloud: thresholds, and whether outputs of any data type hold xyz float32 points.
  double max_chamfer = 0.0;
  double max_hausdorff = 0.0;
  bool declared_layout = false;
};

// Bound on a comparison's duration: it runs on the caller's thread (a service connection).
inline constexpr std::int64_t kMaxCompareTimeoutNs = 30'000'000'000;
// Bounds on the packets a comparison keeps for packet comparators (the service's memory):
// CompareOptions::max_compared_packets and max_compared_bytes (256 MiB).
inline constexpr std::size_t kMaxComparePackets = 100000;
inline constexpr std::uint64_t kMaxCompareBytes = std::uint64_t{256} << 20U;

// Replays one recording into a base and candidate revisions of the repository's graphs and
// compares their outputs (FR-REPLAY-004; docs/control-api.md "Version comparison").
struct CompareRequest {
  // A recording name under ControlOptions::recording_root (a path when the root is empty);
  // empty = the active or last recording.
  std::string recording;
  RevisionRef base;
  // 1..kMaxCompareCandidates.
  std::vector<RevisionRef> candidates;
  // At most kMaxCompareComparators.
  std::vector<ComparatorSpec> comparators;
  // "order" or "frame" (by stream key and frame).
  std::string pairing = "order";
  // "deterministic", "original" or "virtual".
  std::string time_mode = "deterministic";
  // Replay channels recorded below FullPayload (ReplayOptions::allow_partial_packets).
  bool allow_partial_packets = false;
  // Bound on the whole comparison, 1..kMaxCompareTimeoutNs nanoseconds.
  std::int64_t timeout_ns = kMaxCompareTimeoutNs;
  // Packets kept per output and replay, 1..kMaxComparePackets, and bytes kept by the whole
  // comparison, 1..kMaxCompareBytes; outputs beyond are compared by digest.
  std::size_t max_compared_packets = kMaxComparePackets;
  std::uint64_t max_compared_bytes = kMaxCompareBytes;
};

inline constexpr std::size_t kMaxCompareCandidates = 8;
inline constexpr std::size_t kMaxCompareComparators = 64;
// Outputs reported per candidate (the rest is counted in "truncatedOutputs") and the length
// of a reported detail.
inline constexpr std::size_t kMaxCompareOutputs = 256;
inline constexpr std::size_t kMaxCompareDetail = 512;

// ---- Shadow runs (flowengine/recording/shadow.h; docs/control-api.md "Shadow runs") ----

// Where the packets of one production output port enter the shadow graph
// (recording::ShadowInjection).
struct ShadowInjectionSpec {
  std::string from_node;
  std::string from_port;
  // Empty: the consumers of the same port in the shadow graph.
  std::string node;
  std::string port;
};

// Bounds of a shadow run started through the Control API.
inline constexpr std::size_t kMaxShadows = 4;
inline constexpr std::size_t kMaxShadowInjections = 64;
inline constexpr std::size_t kMaxShadowQueue = 4096;
inline constexpr std::uint64_t kMaxShadowHeldBytes = std::uint64_t{1} << 30U;
inline constexpr std::uint32_t kMaxShadowWorkers = 16;

// A shadow run of a published graph revision beside a deployment.
struct ShadowRequest {
  std::uint64_t deployment = 0;
  // A published revision of a repository graph (0 = current).
  RevisionRef graph;
  // At most kMaxShadowInjections; empty = the deployment graph's sources.
  std::vector<ShadowInjectionSpec> injections;
  // At most kMaxCompareComparators; outputs without a spec are compared exactly.
  std::vector<ComparatorSpec> comparators;
  // "frame" (by stream key and frame) or "order".
  std::string pairing = "frame";
  // recording::ShadowOptions bounds: queue_packets and max_pending 1..kMaxShadowQueue,
  // max_held_bytes 1..kMaxShadowHeldBytes.
  std::size_t queue_packets = 16;
  std::size_t max_pending = 64;
  std::uint64_t max_held_bytes = std::uint64_t{256} << 20U;
  // Workers of the shadow's own engine, 1..kMaxShadowWorkers.
  std::uint32_t workers = 1;
};

// ---- Debugging (flowengine/debug.h; docs/control-api.md "Debugging") ----

// What a debug call acts on: deployment `deployment` or Run `run` (exactly one non-zero).
struct DebugTarget {
  std::uint64_t deployment = 0;
  std::uint64_t run = 0;
};

struct DebugSessionInfo {
  DebugTarget target;
  bool open = false;
  // Breakpoints and steps are allowed (not production safe mode).
  bool intrusive = false;
  bool tainted = false;
  std::vector<BreakpointInfo> breakpoints;
  std::vector<DebugStop> stops;
};

// Bound on debug_wait(): it holds the caller's thread (a service connection).
inline constexpr std::int64_t kMaxDebugWaitNs = 30'000'000'000;

// A packet intervention (DebugSession::inject, replace, drop, duplicate).
enum class InterventionKind : std::uint8_t {
  Inject = 0,
  Replace = 1,
  Drop = 2,
  Duplicate = 3,
};

// "Inject", "Replace", "Drop", "Duplicate".
std::string_view intervention_kind_name(InterventionKind kind) noexcept;

struct InterventionRequest {
  InterventionKind kind = InterventionKind::Inject;
  // The stop (0 = the oldest).
  std::uint64_t stop = 0;
  // Inject: the held node's input edge.
  std::string edge;
  // Inject, Replace: the packet (Replace takes its metadata and payloads).
  Packet packet;
};

// Payload bytes of a packet written through the Control API (debug.inject, debug.replace).
inline constexpr std::size_t kMaxDebugPacketBytes = std::size_t{1} << 20U;

// Bounds of ReproRequest::history and ::lookahead through the Control API (packets per port
// held in memory while a bundle is made).
inline constexpr std::size_t kMaxReproHistory = 65536;
inline constexpr std::size_t kMaxReproLookahead = 4096;

// A minimal repro bundle (debug_repro(); flowengine/control/repro.h).
struct ReproBundleRequest {
  // A recording name under ControlOptions::recording_root (a path when the root is empty);
  // empty = the active or last recording.
  std::string recording;
  // The bundle directory: a name under ControlOptions::recording_root (a path when the root
  // is empty) that does not exist yet.
  std::string directory;
  // The graph the recording was made with: a repository graph (empty = the only graph the
  // recording holds) and its published revision (0 = the one a deployment of this control
  // plane ran while recording; FailedPrecondition for a recording made by another process,
  // InvalidArgument when it holds several revisions of the graph).
  std::string graph;
  std::uint64_t revision = 0;
  // The deployment profile and run config documents (current revisions; empty = none) the
  // recorded instance ran with: their parameter layers fill repro.deployment and
  // repro.run_config, as `flowengine repro create --deployment --run-config` does.
  std::string profile;
  std::string run_config;
  ReproRequest repro;
};

// ---- Snapshot (resynchronization) ----

struct Snapshot {
  // Highest event sequence published when the snapshot was taken: subscribe with
  // SubscribeOptions::replay and replay_after = event_sequence to receive what follows.
  std::uint64_t event_sequence = 0;
  std::vector<DeploymentInfo> deployments;
  std::vector<PlanRunInfo> runs;
  RecordingInfo recording;
};

struct EngineInfo {
  // The engine's ID in artifact handles (EngineOptions::engine_id; the repository's ID
  // when the plane assigned it).
  std::string engine_id;
  EngineCapabilities capabilities;
  std::vector<DomainMetrics> domains;
  // This machine's CPUs as the process sees them (cpu_topology()).
  CpuTopology topology;
  // The node types documents may use (ControlOptions::registry), by type ID.
  std::vector<NodeDescriptor> node_types;
};

// ---- Diagnostics ----

struct DiagnosticOptions {
  // The current revision of every document.
  bool include_documents = true;
  // The last log records (ControlOptions::log_history) and retained events.
  bool include_logs = true;
};

struct TokenInfo {
  std::string name;
  Role role = Role::ReadOnly;
};

// ---- Gateway identity (FR-SEC-001; docs/control-api.md "Gateway identity") ----
//
// A trusted gateway (a reverse proxy that terminates TLS and authenticates users) asserts the
// caller's user name and groups in request headers. The service trusts those headers only on
// connections whose peer address is one of `addresses`; there is no cryptography.

// Maps gateway users or groups to a grant: exactly one of `user` ("*" = every user) and
// `group` is set.
struct GatewayGrant {
  std::string user;
  std::string group;
  Grant grant;
};

struct GatewayOptions {
  // Trusted gateway addresses: IPv4 or IPv6 addresses or CIDR blocks ("10.0.0.5",
  // "10.0.0.0/8", "::1", "fd00::/8"); no host names. Loopback is trusted only when listed.
  // Empty = no gateway: identity headers are refused from every peer.
  std::vector<std::string> addresses;
  // Header names (any case): the user, and the groups as a comma-separated list.
  std::string user_header = "X-Forwarded-User";
  std::string groups_header = "X-Forwarded-Groups";
  // Applied in union to a user that matches by name or by one of its groups.
  std::vector<GatewayGrant> grants;
};

// Bounds on asserted identities: a user name or group of 1..kMaxIdentityName characters
// (letters, digits and . _ - @ + : /), at most kMaxIdentityGroups groups.
inline constexpr std::size_t kMaxIdentityName = 256;
inline constexpr std::size_t kMaxIdentityGroups = 64;

// Parses a gateway configuration (flowengine-service --gateway):
//   {"addresses": ["127.0.0.1", "fd00::/8"],
//    "userHeader": "X-Forwarded-User", "groupsHeader": "X-Forwarded-Groups",
//    "grants": [{"user": "alice", "role": "admin"},
//               {"group": "line3", "permissions": ["read", "operate"],
//                "resources": [{"kind": "Deployment", "name": "line3-*"}]}]}
// A grant names a role (its permissions) or permissions, and optionally resources. Only
// "addresses" is required. InvalidArgument names the first problem (unknown members too).
Result<GatewayOptions> parse_gateway_options(std::string_view json);
// Ok when `options` are valid (what ControlPlane::create() would accept), InvalidArgument
// naming the first problem otherwise.
Status check_gateway_options(const GatewayOptions& options);

// The outcome of ControlPlane::authenticate_gateway().
enum class GatewayVerdict : std::uint8_t {
  // The peer is not a trusted gateway and sent no identity header: authenticate with a token.
  NotGateway = 0,
  // A trusted gateway asserted a valid identity that maps to at least one grant.
  Accepted = 1,
  // A trusted gateway sent no user header (401).
  Unauthenticated = 2,
  // Identity headers from a peer that is not a trusted gateway, a duplicate, malformed or
  // oversized header, or a user that maps to no grant (403).
  Refused = 3,
};

struct GatewayAuthentication {
  GatewayVerdict verdict = GatewayVerdict::NotGateway;
  // Accepted: the caller (name, groups, gateway and grants).
  Principal principal;
  // Unauthenticated, Refused: why.
  std::string reason;
};

struct ControlOptions {
  // Node types of documents; nullptr = NodeRegistry::global(). Must outlive the plane.
  const NodeRegistry* registry = nullptr;
  // The engine's options. hooks.packet_tap must be null (the control plane taps for
  // recordings); hooks.log_sink still receives every record. secret_resolver's results
  // are redacted from diagnostics.
  EngineOptions engine;
  // Directory of the repository (created if missing); empty = in memory only.
  std::string repository_directory;
  // Audit log file (JSON lines, appended); empty = in memory only.
  std::string audit_log;
  // Token file ("<name> <role> <token>" per line, owner read/write only); empty = tokens
  // live in memory only. Created when missing.
  std::string token_file;
  // Where recordings go: recording.start then takes a directory name under it, never a
  // path (remote callers cannot write elsewhere). Empty = any path (local trust, the CLI).
  std::string recording_root;
  // Further secret values to redact like resolved secrets and tokens (diagnostics, events,
  // logs, audit details), e.g. the tokens an engine manager holds for its peer services.
  std::vector<std::string> known_secrets;
  // Resolves {"file": ...} graph references of Run Plan drafts that name no graph of the
  // repository (a reference "x.json" or "x" names the current revision of graph "x").
  text::FileReader read_file;
  // Connects the remote peers of a deployment profile (flowengine/remote_node.h) so that the
  // node types they serve are registered in `registry`; peers connected already stay as they
  // are. Set by the programs that link fe_remote (flowengine, flowengine-service), as their
  // --profile does. Called when a deployment document is published and when a profile is
  // deployed or used for a Run, before any graph is loaded; its failure fails that call (and
  // is audited with it). Empty: a profile with remotePeers fails there with
  // FailedPrecondition.
  std::function<Status(const std::vector<text::RemotePeerSpec>& peers)> connect_remote_peers;
  // Called by create() once the engine exists, before the stored deployment profiles connect
  // their remote peers; its error fails create(). A program creates there what needs the
  // engine before a peer connects (flowengine-service: its RemoteNodeLoader, so that remote
  // peers read the engine's artifacts). The engine belongs to the plane and lives as long as
  // it.
  std::function<Status(Engine& engine)> engine_ready;
  // The remote peer allow-list (flowengine-service sets it; docs/remote-nodes.md). With
  // restrict_remote_peers, a profile's peers are connected only if each endpoint is loopback
  // or matches an entry of allowed_remote_peers: "<host>" (any port), "<host>:<port>",
  // "[<IPv6 address>]" or "[<IPv6 address>]:<port>". Hosts compare as text, ignoring case
  // (no wildcards, no name resolution). Otherwise the call fails with PermissionDenied before
  // anything is connected, and an Access audit record names the endpoint. trustedNetwork is
  // still required for a non-loopback peer. create() refuses a malformed entry
  // (InvalidArgument). Off by default: in a program whose caller is its operator (the
  // flowengine CLI), the profile decides.
  bool restrict_remote_peers = false;
  std::vector<std::string> allowed_remote_peers;
  // Log records, audit records and finished Runs kept in memory.
  std::size_t log_history = 1000;
  std::size_t audit_history = 1000;
  std::size_t run_history = 64;
  // Trusted gateways and the grants of their asserted identities (authenticate_gateway());
  // create() refuses invalid options (check_gateway_options()).
  GatewayOptions gateway;
};

// Ok when `pattern` is a valid ControlOptions::allowed_remote_peers entry, InvalidArgument
// otherwise (what create() would refuse); lets a program check its arguments first.
Status check_remote_peer_pattern(const std::string& pattern);

namespace detail {
class ControlCore;
struct ControlPlaneTestAccess;
}  // namespace detail

class ControlPlane {
 public:
  // Creates the engine and loads the repository and the token file. The engine's status,
  // InvalidArgument when hooks.packet_tap is set, the file system's error otherwise.
  static Result<std::unique_ptr<ControlPlane>> create(ControlOptions options);

  ControlPlane(const ControlPlane&) = delete;
  ControlPlane& operator=(const ControlPlane&) = delete;
  ControlPlane(ControlPlane&&) = delete;
  ControlPlane& operator=(ControlPlane&&) = delete;
  // Cancels the Runs, stops the deployments' runs, stops the recording, then the engine.
  ~ControlPlane();

  // PermissionDenied (audited as Access) unless `caller` holds `permission`.
  Status authorize(const Principal& caller, Permission permission, std::string_view action);

  // ---- Repository (read: list, get, validate, diff; publish: put, publish, rollback) ----

  Result<std::vector<DocumentInfo>> list_documents(const Principal& caller);
  // The text of revision `revision` (0 = current, kDraft = the draft).
  Result<std::string> get_document(const Principal& caller, text::DocumentKind kind,
                                   const std::string& name, std::uint64_t revision = 0);
  // Saves the draft of document `name` (letters, digits, '_', '-', '.'; not starting with
  // '.'). The text must be a JSON object of `kind` whose "name", if present, is `name`; it
  // need not be valid otherwise.
  Status put_draft(const Principal& caller, text::DocumentKind kind, const std::string& name,
                   const std::string& json);
  // Static validation of the draft (text/validation.h), with the current revision of
  // deployment profile `profile` when it is not empty (its parameters, domains and remote
  // peers are checked against the graphs).
  Result<text::ValidationReport> validate_draft(const Principal& caller, text::DocumentKind kind,
                                                const std::string& name,
                                                const std::string& profile = {});
  // Compile report (text/validation.h: execution boundaries, copies, budgets, bandwidth) of
  // revision `revision` (kDraft = the draft, 0 = current), with `profile` as for
  // validate_draft(). Both name a plugin library by its file name, not its path (a
  // boundary's location, copies, diagnostics).
  Result<text::CompileReport> compile_report(const Principal& caller, text::DocumentKind kind,
                                             const std::string& name,
                                             std::uint64_t revision = kDraft,
                                             const std::string& profile = {});
  // Loads the draft through the builders and stores it as the next revision, which becomes
  // current. The loader's error otherwise (InvalidArgument, NotFound, ...). A deployment
  // document's remote peers are connected first (ControlOptions::connect_remote_peers).
  Result<std::uint64_t> publish(const Principal& caller, text::DocumentKind kind,
                                const std::string& name);
  // Makes published revision `revision` current again.
  Status rollback(const Principal& caller, text::DocumentKind kind, const std::string& name,
                  std::uint64_t revision);
  // Semantic diff of two revisions (kDraft for the draft).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): from, then to.
  Result<std::vector<text::DiffEntry>> diff(const Principal& caller, text::DocumentKind kind,
                                            const std::string& name, std::uint64_t from,
                                            std::uint64_t to);

  // ---- Deployments (publish: deploy, undeploy; operate: run control, Operations;
  // configure: config transactions; read: the rest) ----

  // Connects the profile's remote peers, then instantiates the graph with it.
  Result<std::uint64_t> deploy(const Principal& caller, const DeployRequest& request);
  // Stops its run (Abort) and destroys the instance.
  Status undeploy(const Principal& caller, std::uint64_t id);
  Result<std::vector<DeploymentInfo>> deployments(const Principal& caller);
  Result<DeploymentInfo> deployment(const Principal& caller, std::uint64_t id);
  Result<DeploymentMetrics> deployment_metrics(const Principal& caller, std::uint64_t id);
  // Starts a FiniteBatch or ContinuousStream run (GraphInstance::start); graph outputs are
  // counted, not collected.
  Status start(const Principal& caller, std::uint64_t id, RunMode mode);
  Status pause(const Principal& caller, std::uint64_t id);
  Status resume(const Principal& caller, std::uint64_t id);
  Status drain(const Principal& caller, std::uint64_t id);
  Status stop(const Principal& caller, std::uint64_t id, StopRequest request);
  // GraphInstance::commit_config; the caller is recorded as the transaction's caller.
  Result<ConfigCommit> commit_config(const Principal& caller, std::uint64_t id,
                                     ConfigTransaction transaction);
  Result<std::vector<ParamProvenance>> config_provenance(const Principal& caller, std::uint64_t id,
                                                         const std::string& node);
  // GraphInstance::invoke_operation with the caller's name and permissions.
  Result<OperationRecord> invoke_operation(const Principal& caller, std::uint64_t id,
                                           OperationRequest request);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): deployment, then operation.
  Result<OperationRecord> watch_operation(const Principal& caller, std::uint64_t id,
                                          std::uint64_t operation,
                                          std::int64_t timeout_ns = kWaitForever);
  // Switches the deployment's active run to another revision of its graph (publish; audited
  // as Publish) and returns the report (also kept as DeploymentInfo::last_cutover). The
  // deployment's profile's remote peers are connected first. Engine::cutover()'s errors;
  // NotFound for an unknown deployment or revision; InvalidArgument for a timeout outside
  // 1..kMaxCutoverTimeoutNs; FailedPrecondition while a debug session is open on the
  // deployment or another cutover runs. A shadow run of the deployment ends with the cutover
  // (its last report says so).
  Result<CutoverReport> cutover(const Principal& caller, const CutoverRequest& request);
  // Adds and removes items of a device template of the deployment's graph and cuts the
  // deployment over to the result (MembershipRequest; publish; audited as Publish). Nothing
  // is published unless the cutover succeeds: otherwise the old run continues (or was
  // restarted, see CutoverStep::RestartOld) and DeploymentInfo::last_cutover says why.
  // InvalidArgument for an empty change, a key in both lists or twice, an instance that is
  // not a template or an edited document that does not load; NotFound for an unknown
  // deployment, instance or removed key; AlreadyExists for an added key the template has;
  // FailedPrecondition when the deployment does not run its graph's current revision, and
  // as cutover().
  Result<MembershipReport> change_membership(const Principal& caller,
                                             const MembershipRequest& request);

  // ---- Execution domains (configure; audited as Config) ----

  // Engine::update_domain() (worker count, CPU placement, QoS of a domain on the Warm
  // path); `timeout_ns` 1..kMaxCutoverTimeoutNs.
  Result<DomainUpdateReport> update_domain(const Principal& caller,
                                           const ExecutionDomainOptions& options,
                                           std::int64_t timeout_ns = kMaxCutoverTimeoutNs);

  // ---- Run Plan runs (operate: start, cancel, stop_phase; read: the rest) ----

  Result<std::uint64_t> start_run(const Principal& caller, const PlanRunRequest& request);
  Status cancel_run(const Principal& caller, std::uint64_t id);
  Status stop_phase(const Principal& caller, std::uint64_t id, std::int64_t timeout_ns = 0);
  // Starts a Run that executes only `phase` (Finalize or Cleanup) of the finished Run `id`
  // (Engine::rerun_phase) and returns its ID. NotFound for an unknown or forgotten Run or a plan
  // without the phase; FailedPrecondition when the Run has not finished, Main did not succeed
  // (Finalize), an input artifact was removed or is not Ok, or Main's State Snapshot was
  // released; InvalidArgument for another phase. Audited as RunStart.
  Result<std::uint64_t> rerun_phase(const Principal& caller, std::uint64_t id, PhaseKind phase);
  Result<std::vector<PlanRunInfo>> runs(const Principal& caller);
  Result<PlanRunInfo> run(const Principal& caller, std::uint64_t id);
  // Run::phase_metrics: the node and edge metrics of the Run's current phase graph instance
  // (`phase` unset, lists empty, when no phase instance is live).
  Result<RunPhaseMetrics> run_metrics(const Principal& caller, std::uint64_t id);
  // Run::wait; DeadlineExceeded on timeout.
  Result<PlanRunResult> wait_run(const Principal& caller, std::uint64_t id,
                                 std::int64_t timeout_ns = kWaitForever);

  // ---- Artifacts (read: list, get; operate: pin, unpin, delete; audited as Artifact) ----
  //
  // Errors name artifacts by id and name; paths in them are relative to the artifact
  // directory.

  // InvalidArgument for a limit outside 1..kMaxArtifactPage.
  Result<ArtifactPage> artifacts(const Principal& caller, const ArtifactQuery& query);
  // NotFound for an unknown id.
  Result<ArtifactListing> artifact(const Principal& caller, std::uint64_t id);
  // ArtifactCatalog::pin / unpin / remove (delete: FailedPrecondition while referenced).
  Status pin_artifact(const Principal& caller, std::uint64_t id);
  Status unpin_artifact(const Principal& caller, std::uint64_t id);
  Status delete_artifact(const Principal& caller, std::uint64_t id);

  // ---- Artifact downloads (debug: data export, audited as Export) ----

  // Issues a download token for artifact `id` that expires after `ttl_ns`. InvalidArgument
  // for a ttl outside 1 ns..kMaxDownloadTtlNs, NotFound for an unknown id,
  // FailedPrecondition for an artifact that is not ArtifactState::Ok, ResourceExhausted with
  // kMaxDownloads tokens outstanding.
  Result<ArtifactDownload> download_artifact(const Principal& caller, std::uint64_t id,
                                             std::int64_t ttl_ns = kDefaultDownloadTtlNs);
  // Takes a download token (single use) for `caller`, which must be the principal it was
  // issued to, and returns its artifact to stream; `peer` names the client in the audit
  // record. NotFound for an unknown, used, expired or revoked token (deleting the artifact
  // revokes its tokens), for another principal's token (which stays valid) and for an
  // artifact removed since; FailedPrecondition for one that is no longer Ok.
  Result<RedeemedDownload> redeem_download(const Principal& caller, std::string_view token,
                                           std::string_view peer);
  // Exports artifact `id` to another engine (artifacts.export, D11; docs/control-api.md
  // "Cross-engine artifacts"): as download_artifact(), and also PermissionDenied unless its
  // policy says remote_readable and shareable_across_runs. The artifact is leased: it counts
  // as referenced (no retention sweep or delete removes it) until the token expires, and
  // while its content streams.
  Result<ArtifactDownload> export_artifact(const Principal& caller, std::uint64_t id,
                                           std::int64_t ttl_ns = kDefaultDownloadTtlNs);
  // Ends the reference a held download (RedeemedDownload::held) keeps on artifact `id`.
  void release_download(std::uint64_t id);
  // Resolves the artifact handles of other engines in cross-Run bindings
  // (ArtifactCatalog::set_fetcher(); an engine manager sets it, an empty function removes it).
  void set_artifact_fetcher(ArtifactFetcher fetcher);

  // ---- Recording (debug; read: recording) ----

  // FailedPrecondition while one is active, Unimplemented without fe_recording, the
  // recorder's error otherwise. A recording that stopped by itself is ended first.
  Status start_recording(const Principal& caller, const RecordingRequest& request);
  // Stops the active recording, or one that stopped by itself, and returns its final state
  // (FailedPrecondition when none).
  Result<RecordingInfo> stop_recording(const Principal& caller);
  Result<RecordingInfo> recording(const Principal& caller);
  // The canonical form of a policy (RecordingRequest::policy; null = the default at
  // `level`) after the recorder's checks, creating nothing (read). InvalidArgument naming
  // the problem, Unimplemented without fe_recording.
  Result<text::JsonValue> validate_recording_policy(const Principal& caller,
                                                    const text::JsonValue& policy,
                                                    const std::string& level = "metadata");
  // The recordings under ControlOptions::recording_root, by name (read; empty without a
  // root).
  Result<std::vector<RecordingListing>> recordings(const Principal& caller);
  // A page of a recording's timeline (read; docs/control-api.md "Recording timeline"):
  // {recording, entries, next, complete, scanned, overview}. Strings are redacted.
  Result<text::JsonValue> recording_timeline(const Principal& caller, const TimelineQuery& query);
  // Replays a recording into published graph revisions, each on an engine of its own created
  // with ControlOptions::engine, and compares the candidates' outputs with the base's (debug;
  // audited as Debug): {recording, timeMode, pairing, pass, base, candidates}
  // (docs/control-api.md "Version comparison"). Runs on the calling thread, bounded by
  // `timeout_ns`. InvalidArgument for bad requests or an output a comparator refuses,
  // NotFound for unknown graphs or recordings, DeadlineExceeded, Unimplemented without
  // fe_recording.
  Result<text::JsonValue> compare_revisions(const Principal& caller, const CompareRequest& request);

  // ---- Shadow runs (docs/control-api.md "Shadow runs") ----
  //
  // At most one per deployment and kMaxShadows at once; each runs on an engine of its own
  // (ControlOptions::engine without its execution domains, `workers` workers, its own state
  // store and artifact directory), with side-effect nodes stubbed. Undeploying a deployment
  // ends its shadow.

  // Starts a shadow run of a published graph revision fed by deployment `deployment` (debug;
  // audited as Debug) and returns its report (shadow_status()). NotFound for an unknown
  // deployment, graph or port; InvalidArgument for bad requests or an output a comparator
  // refuses; FailedPrecondition when the deployment already has one, ResourceExhausted
  // beyond kMaxShadows; Unimplemented without fe_recording.
  Result<text::JsonValue> shadow_start(const Principal& caller, const ShadowRequest& request);
  // Stops the deployment's shadow run and returns its final report (debug; audited as
  // Debug); FailedPrecondition when none is active.
  Result<text::JsonValue> shadow_stop(const Principal& caller, std::uint64_t deployment);
  // The report of the deployment's active or last shadow run (read): {deployment, active,
  // graph, revision, state, counters, outputs, recentDifferences, ...}; NotFound when it never
  // had one.
  Result<text::JsonValue> shadow_status(const Principal& caller, std::uint64_t deployment);

  // ---- Debugging (debug, audited as Debug; status: read) ----
  //
  // One session per deployment or Run, opened by debug_open() and kept until debug_close(),
  // undeploy or the plane's end; the other calls need it open (FailedPrecondition
  // otherwise). With ControlOptions::engine.debug.safe_mode, breakpoints, steps and resumes
  // fail with FailedPrecondition (audited); inspect with a node (read-only, never pausing)
  // stays allowed unless engine.debug.inspect_in_safe_mode is false. NotFound for an unknown
  // deployment, Run, breakpoint or stop; InvalidArgument for a bad target or condition.

  // Opens the session (an open one is returned as it is).
  Result<DebugSessionInfo> debug_open(const Principal& caller, const DebugTarget& target);
  // Removes the session's breakpoints and resumes its stops.
  Status debug_close(const Principal& caller, const DebugTarget& target);
  // The session's breakpoints, stops and taint (open false when none is open).
  Result<DebugSessionInfo> debug_status(const Principal& caller, const DebugTarget& target);
  Result<std::uint64_t> debug_add_breakpoint(const Principal& caller, const DebugTarget& target,
                                             const BreakpointSpec& spec);
  Status debug_remove_breakpoint(const Principal& caller, const DebugTarget& target,
                                 std::uint64_t id);
  // Resumes stop `stop` (0 = every stop).
  Status debug_resume(const Principal& caller, const DebugTarget& target, std::uint64_t stop);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): target, kind, then the stop.
  Status debug_step(const Principal& caller, const DebugTarget& target, StepKind kind,
                    std::uint64_t stop);
  // Inspects stop `stop` (0 = the oldest) or, when `node` is not empty, node `node` as it is
  // now. Metadata and payload bytes are redacted (redact()) besides the session's own
  // metadata key redaction.
  Result<Inspection> debug_inspect(const Principal& caller, const DebugTarget& target,
                                   std::uint64_t stop, const std::string& node,
                                   const PreviewOptions& options);
  // The oldest open stop, waiting up to `timeout_ns` (0..kMaxDebugWaitNs); nullopt when none
  // opened meanwhile.
  Result<std::optional<DebugStop>> debug_wait(const Principal& caller, const DebugTarget& target,
                                              std::int64_t timeout_ns);
  // Packet intervention at a stop (DebugSession::inject, replace, drop, duplicate; refused in
  // safe mode like breakpoints). The detail of its audit record names the kind, stop, edge
  // and packet ID.
  Status debug_intervene(const Principal& caller, const DebugTarget& target,
                         const InterventionRequest& request);
  // Writes a minimal repro bundle of a problem packet (create_repro_bundle()) with strings
  // redacted (redact()); data leaves the engine, so it is audited as Export. InvalidArgument
  // for a directory that is not a name under the recording root or history / lookahead beyond
  // kMaxReproHistory / kMaxReproLookahead; FailedPrecondition for the active recording (stop
  // it first); NotFound for an unknown recording or graph; Unimplemented without
  // fe_recording.
  Result<ReproBundleInfo> debug_repro(const Principal& caller, const ReproBundleRequest& request);

  // ---- Events and state (read) ----

  // Delivers every event: a consumer serving a caller whose read is limited to resources
  // must skip the events event_visible() refuses (the JSON commands and fe_service do).
  Result<std::unique_ptr<EventSubscription>> subscribe(const Principal& caller,
                                                       SubscribeOptions options);
  Result<Snapshot> snapshot(const Principal& caller);
  Result<EngineInfo> engine_info(const Principal& caller);

  // ---- Diagnostics (debug) ----

  // The bundle (docs/control-api.md): version, system, configuration, topology, metrics,
  // logs and events, with every known secret replaced by "[REDACTED]".
  Result<text::JsonValue> export_diagnostics(const Principal& caller,
                                             const DiagnosticOptions& options = {});
  // `text` with every known secret (resolved secrets, tokens) replaced by "[REDACTED]".
  std::string redact(std::string_view text) const;

  // ---- Access control (admin, except authenticate) ----

  // The principal a token belongs to (constant-time comparison); nullopt otherwise.
  std::optional<Principal> authenticate(std::string_view token) const;
  // The caller a request from `peer` ("<host>:<port>", "[<IPv6>]:<port>") asserts through
  // ControlOptions::gateway, from its `headers` (lowercase names, in order, every occurrence).
  // Unauthenticated and Refused verdicts are audited (Access) with the asserted user and
  // groups, as far as they are valid, and the peer.
  GatewayAuthentication authenticate_gateway(
      std::string_view peer, const std::vector<std::pair<std::string, std::string>>& headers);
  // ControlOptions::gateway as given to create().
  const GatewayOptions& gateway_options() const noexcept;
  // Whether `peer` ("<host>:<port>", "[<IPv6>]:<port>") is one of ControlOptions::gateway's
  // addresses.
  bool trusted_gateway(std::string_view peer) const;
  // Whether `caller` may see `event`: every event with read on every resource; otherwise the
  // events of the deployments and Run Plan Runs it may read, and Gap markers.
  bool event_visible(const Principal& caller, const Event& event) const;
  // Records a failed authentication (Access) from `source` (e.g. a peer address).
  void audit_authentication_failure(std::string_view source, std::string_view reason);
  // Records `command` that an engine manager forwarded for `caller` to peer engine `engine`
  // (Proxy), with the outcome the peer answered or the reason it could not be reached.
  void audit_proxy(const Principal& caller, std::string_view command, std::string_view engine,
                   const Status& outcome);
  // Creates a token for `name` (unique; letters, digits, '_', '-', '.') and returns it;
  // only its holder sees it again.
  Result<std::string> create_token(const Principal& caller, const std::string& name, Role role);
  Status revoke_token(const Principal& caller, const std::string& name);
  Result<std::vector<TokenInfo>> tokens(const Principal& caller);
  // Audit records with a sequence greater than `after`, at most `limit`, oldest first. Those
  // no longer in memory (from before a restart, or past audit_history) come from audit_log.
  Result<std::vector<AuditRecord>> audit(const Principal& caller, std::uint64_t after = 0,
                                         std::size_t limit = 100);

 private:
  // White-box tests only (src/control/test_access.h).
  friend struct detail::ControlPlaneTestAccess;

  explicit ControlPlane(std::unique_ptr<detail::ControlCore> core) noexcept;

  std::unique_ptr<detail::ControlCore> core_;
};

}  // namespace fe::control
