// Internals of the Control API (flowengine/control/control.h).
//
// Locking: each component below has its own mutex and never calls out while holding it,
// except LogRing and RecordingTap, which forward to the active recorder under their mutex
// (so stop_recording() cannot destroy it mid-call; a recorder never calls back).
// ControlCore::mutex_ guards the deployment and Run tables only; engine, instance and Run
// calls (which may wait or publish events) are made on shared_ptr copies taken under it,
// with no control plane lock held.
#pragma once

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/control/control.h"
#include "flowengine/debug.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/packet.h"
#include "flowengine/packet_tap.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#ifdef FE_CONTROL_RECORDING
#include "flowengine/recording/compare.h"
#include "flowengine/recording/recording.h"
#include "flowengine/recording/shadow.h"
#endif

namespace fe::control::detail {

// Wall clock (system_clock since the epoch), nanoseconds.
std::int64_t wall_ns() noexcept;

// The recording metadata key that names the control plane which started a recording
// (ControlCore::session_).
inline constexpr std::string_view kSessionMetadataKey = "control.session";
// A new value for ControlCore::session_, unique per control plane and process run.
std::string new_session_id();
// Hex text of 24 bytes from the platform's random device (API and download tokens), and a
// comparison of two tokens in time independent of where they differ (access.cpp).
std::string random_token();
bool tokens_equal(std::string_view a, std::string_view b) noexcept;
// The recording metadata key that names the repository whose revisions the recording's
// graph sources name (Repository::id(); format 1.5).
inline constexpr std::string_view kRepositoryMetadataKey = "control.repository";

// Short document kind names, also the repository's directory names: "graph", "runplan",
// "deployment", "runconfig". parse_kind() also accepts the documents' "kind" values.
std::string_view kind_name(text::DocumentKind kind) noexcept;
Result<text::DocumentKind> parse_kind(std::string_view name);

// Letters, digits, '_', '-' and '.', 1..128 characters, not starting with '.'.
bool valid_name(std::string_view name) noexcept;

// The grants of a caller as an audit record shows them: "read,operate on Deployment line3-*;
// read" (access.cpp).
std::string grants_summary(const std::vector<Grant>& grants);

// Gateway identity (gateway.cpp). Addresses are kept as IPv6 (IPv4 as ::ffff:a.b.c.d, so a
// dotted IPv4 entry matches a peer seen through a dual-stack socket); `v4` tells a dotted
// address. A network is an address and a prefix length (128 = one address).
using IpAddress = std::array<std::uint8_t, 16>;
struct IpNetwork {
  IpAddress address{};
  unsigned prefix = 128;
};
bool parse_ip_address(std::string_view text, IpAddress& out, bool& v4);
// "<address>" or "<address>/<prefix>"; InvalidArgument for host names, zones, bad prefixes and
// address bits set beyond the prefix.
Result<IpNetwork> parse_ip_network(const std::string& text);
bool network_contains(const IpNetwork& network, const IpAddress& address) noexcept;
// ControlOptions::gateway's addresses (check_gateway_options() first).
Result<std::vector<IpNetwork>> gateway_networks(const GatewayOptions& options);
// Whether `peer` ("<host>:<port>", "[<IPv6>]:<port>") is an address of `networks`.
bool peer_in(std::string_view peer, const std::vector<IpNetwork>& networks);
// An asserted user or group name: 1..kMaxIdentityName letters, digits and . _ - @ + : /.
bool valid_identity_name(std::string_view name) noexcept;
// The groups of a groups header: comma-separated, blanks around each trimmed, duplicates
// dropped; InvalidArgument for an empty item, a bad name or more than kMaxIdentityGroups.
Status split_identity_groups(std::string_view value, std::vector<std::string>& groups);

// The remote peer allow-list (ControlOptions::allowed_remote_peers). check_peer_pattern():
// InvalidArgument unless `pattern` is "<host>", "<host>:<port>", "[<IPv6>]" or
// "[<IPv6>]:<port>". remote_peer_allowed(): Ok for a loopback endpoint or one an entry
// matches (the host as text, ignoring case; the port if the entry has one), PermissionDenied
// otherwise, InvalidArgument for an endpoint that is not "<host>:<port>".
Status check_peer_pattern(const std::string& pattern);
Status remote_peer_allowed(const std::string& endpoint, const std::vector<std::string>& allowed);

// Values to redact: resolved secrets and tokens (at least kMinSecretLength characters;
// shorter values would mangle unrelated text and are not redacted).
class Secrets {
 public:
  static constexpr std::size_t kMinSecretLength = 4;

  void add(std::string value);
  std::string redact(std::string_view text) const;

 private:
  mutable std::mutex mutex_;
  // Distinct values, longest first, so a secret containing a shorter one is replaced whole.
  std::vector<std::string> values_;
};

// Audit records: appended to the file (if any) and the last `history` kept in memory; older
// ones are read back from the file.
class AuditLog {
 public:
  AuditLog() = default;
  AuditLog(const AuditLog&) = delete;
  AuditLog& operator=(const AuditLog&) = delete;
  AuditLog(AuditLog&&) = delete;
  AuditLog& operator=(AuditLog&&) = delete;
  ~AuditLog();

  Status open(const std::string& path, std::size_t history);
  // Assigns the sequence and time; a write failure is reported to `sink`.
  void append(AuditRecord record, LogSink& sink);
  std::vector<AuditRecord> after(std::uint64_t after, std::size_t limit) const;

 private:
  mutable std::mutex mutex_;
  std::FILE* file_ = nullptr;
  std::string path_;
  std::size_t history_ = 0;
  std::deque<AuditRecord> records_;
  std::uint64_t next_sequence_ = 1;
};

// Tokens by principal name, persisted to the token file (if any).
class TokenStore {
 public:
  Status open(const std::string& path);
  std::optional<Principal> authenticate(std::string_view token) const;
  // Returns the new token (AlreadyExists for a name in use).
  Result<std::string> create(const std::string& name, Role role);
  Status revoke(const std::string& name);
  std::vector<TokenInfo> list() const;
  // Every token (for redaction).
  std::vector<std::string> values() const;

 private:
  struct Entry {
    std::string name;
    Role role = Role::ReadOnly;
    std::string token;
  };
  Status save_locked() const;

  mutable std::mutex mutex_;
  std::string path_;
  std::vector<Entry> entries_;
};

// Drafts and revisions of documents, optionally mirrored in a directory:
//   <dir>/<kind>/<name>/draft.json, r<N>.json, index.json ({"current", "draftBase", "revisions"}),
//   <dir>/repository.json ({"id"}).
class Repository {
 public:
  Status open(const std::string& directory);
  // Names this repository: kept in repository.json (written when missing), so it survives
  // restarts; an in-memory repository gets a new one per open(). Recordings carry it
  // (kRepositoryMetadataKey) to show which repository's revisions their sources name.
  const std::string& id() const noexcept { return id_; }
  std::vector<DocumentInfo> list() const;
  // The text of `revision` (0 = current, kDraft); `resolved` receives the revision number.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): kind, name, revision.
  Result<std::string> get(text::DocumentKind kind, const std::string& name, std::uint64_t revision,
                          std::uint64_t* resolved = nullptr) const;
  // A draft is based on the revisions that exist when it is put (or published).
  Status put_draft(text::DocumentKind kind, const std::string& name, const std::string& json);
  // The draft and its base (the number of revisions it was put after); FailedPrecondition when
  // a revision was added since (by a membership change): publishing the draft would undo it.
  Result<std::string> get_draft(text::DocumentKind kind, const std::string& name,
                                std::uint64_t& base) const;
  // Publishes the draft read with `base` (get_draft()) as `canonical`: the next revision,
  // made current, which the draft is then based on. FailedPrecondition as for get_draft().
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): kind, name, text, publisher.
  Result<std::uint64_t> publish_draft(text::DocumentKind kind, const std::string& name,
                                      const std::string& canonical, const std::string& publisher,
                                      std::uint64_t base);
  // Stores `canonical`, an edit of revision `edited` that is not the draft, as the next
  // revision; it is made current only while `edited` still is (a revision published or rolled
  // back to meanwhile stays current). `current` receives the current revision afterwards.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): kind, name, text, publisher.
  Result<std::uint64_t> add_revision(text::DocumentKind kind, const std::string& name,
                                     const std::string& canonical, const std::string& publisher,
                                     std::uint64_t edited, std::uint64_t& current);
  Status set_current(text::DocumentKind kind, const std::string& name, std::uint64_t revision);

 private:
  struct Revision {
    DocumentRevision info;
    std::string text;
  };
  struct Document {
    std::optional<std::string> draft;
    // The number of revisions the draft was put (or last published) after; index.json's
    // "draftBase".
    std::uint64_t draft_base = 0;
    std::vector<Revision> revisions;
    std::uint64_t current = 0;
  };
  using Key = std::pair<text::DocumentKind, std::string>;

  // FailedPrecondition when `document`'s draft read with `base` predates a revision.
  static Status check_draft_base(const Key& key, const Document& document, std::uint64_t base);
  // Appends `canonical` to the document `key` (current when `make_current`, the draft's base
  // when `rebase_draft`) and saves it.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): text, publisher; current, draft base.
  Result<std::uint64_t> append_locked(const Key& key, const std::string& canonical,
                                      const std::string& publisher, bool make_current,
                                      bool rebase_draft);
  Status load_document(text::DocumentKind kind, const std::string& name);
  // Reads repository.json, writing it first when missing (open(), lock held).
  Status open_id();
  Status save_index_locked(const Key& key, const Document& document) const;
  std::string document_directory(const Key& key) const;

  mutable std::mutex mutex_;
  std::string directory_;
  // Set by open() only.
  std::string id_;
  std::map<Key, Document> documents_;
};

// Kept log records (diagnostics), forwarded to the configured sink and the recording.
struct LoggedRecord {
  std::int64_t wall_time_ns = 0;
  LogLevel level = LogLevel::Info;
  std::string component;
  std::string message;
  StatusCode code = StatusCode::Ok;
  std::uint64_t run_id = 0;
  std::uint64_t plan_run_id = 0;
  std::string graph;
  std::string node;
};

// Every record's message is redacted before it is forwarded or kept.
// Discards records: the recorder's forward target, as LogRing already forwards them.
class NullSink final : public LogSink {
 public:
  void write(const LogRecord& /*record*/) noexcept override {}
};

class LogRing final : public LogSink {
 public:
  LogRing(LogSink& downstream, const Secrets& secrets, std::size_t capacity)
      : downstream_(downstream), secrets_(secrets), capacity_(capacity) {}

  void write(const LogRecord& record) noexcept override;
  // The recording's sink (null = none).
  void set_recording_sink(LogSink* sink) noexcept;
  std::vector<LoggedRecord> records() const;

 private:
  LogSink& downstream_;
  const Secrets& secrets_;
  const std::size_t capacity_;
  mutable std::mutex mutex_;
  std::deque<LoggedRecord> records_;
  LogSink* recording_ = nullptr;
};

// The engine's packet tap: forwards the edges of instances created while a recording is
// active to its recorder.
class RecordingTap final : public PacketTap {
 public:
  TapToken wants(const TapPoint& point) override;
  void on_packet(TapToken token, const PacketRef& packet) noexcept override;
  // The tap of the active recording (null = none); edges of other taps are forgotten.
  void set(PacketTap* tap);

 private:
  struct Entry {
    PacketTap* tap = nullptr;
    TapToken token = kNoTap;
  };
  std::mutex mutex_;
  PacketTap* current_ = nullptr;
  std::map<TapToken, Entry> entries_;
  TapToken next_token_ = 1;
};

struct Deployment {
  std::uint64_t id = 0;
  std::string graph;
  std::string profile;
  std::string run_config;
  std::map<std::string, std::vector<Packet>> inputs;

  std::mutex mutex;
  // The revision `instance` runs (a cutover replaces both).
  std::uint64_t graph_revision = 0;
  std::map<std::string, std::uint64_t> outputs;
  bool has_result = false;
  Status result;
  // The graph run `result` belongs to.
  std::uint64_t result_run = 0;
  // The open debug session (debug_control.cpp), if any.
  std::shared_ptr<DebugSession> debug;
  // A cutover is running (no other, and no debug session or shadow run may start), and the
  // last cutover's report.
  bool cutting_over = false;
  std::optional<CutoverReport> last_cutover;
  // Deleted (deployments.delete; refused while cutting_over): no cutover may start.
  bool removed = false;
  // Packets of `inputs` per graph input that runs before the current one consumed (Warm
  // cutovers); a new run (start) starts over.
  std::map<std::string, std::uint64_t> consumed_inputs;
  // Last: destroyed first, so its output callback never sees the members above gone. Calls
  // use it through current(), with the Deployment held: an instance never outlives it.
  std::shared_ptr<GraphInstance> instance;

  std::shared_ptr<GraphInstance> current() {
    const std::scoped_lock lock(mutex);
    return instance;
  }
  // NotFound once deleted: a call that found the deployment just before a concurrent
  // deployments.delete must not act on it. Requires `mutex`.
  Status check_live_locked() const {
    return removed ? not_found_error("no deployment " + std::to_string(id)) : Status();
  }
  // The instance a call acts on (check_live_locked()).
  Result<std::shared_ptr<GraphInstance>> live_instance() {
    const std::scoped_lock lock(mutex);
    FE_RETURN_IF_ERROR(check_live_locked());
    return instance;
  }
};

// Counts the packets a run of the deployment hands to each graph output (RunOptions::on_output;
// the Deployment outlives its instances).
OutputCallback output_counter(Deployment& deployment);

#ifdef FE_CONTROL_RECORDING
// The comparator rule of a ComparatorSpec (version comparison, shadow runs).
Result<recording::ComparatorRule> comparator_rule(const ComparatorSpec& spec);
#endif

// The shadow run of a deployment (shadow_control.cpp).
struct ShadowEntry {
  std::string graph;
  std::uint64_t revision = 0;
  // The deployment instance it is fed by (identity only).
  const GraphInstance* production = nullptr;
#ifdef FE_CONTROL_RECORDING
  // Null once stopped.
  std::shared_ptr<recording::ShadowRun> run;
#endif
  // shadow_stop() is waiting for it.
  bool stopping = false;
  // The final report once stopped.
  text::JsonValue last;
};

// Revision cutovers of deployments (cutover_control.cpp), shared by ControlPlane::cutover()
// and membership changes (membership_control.cpp).
// The audit detail of a cutover: revisions, mode, steps and gap.
std::string cutover_summary(const CutoverReport& report);
// 1..kMaxCutoverTimeoutNs.
bool valid_cutover_timeout(std::int64_t timeout_ns);
// Marks the deployment as being cut over and returns the instance it replaces (`revision` =
// the repository revision it runs); FailedPrecondition while a debug session is open on it
// or another cutover runs, NotFound once it was deleted. release_cutover() undoes it when no
// cutover ran.
Result<std::shared_ptr<GraphInstance>> claim_cutover(Deployment& deployment,
                                                     std::uint64_t& revision);
void release_cutover(Deployment& deployment);
// The current profile and run config of a deployment.
struct CutoverDocuments {
  text::DeploymentDocument profile;
  text::RunConfigDocument run_config;
};
// The cutover options of a deployment: its profile, run config, inputs (minus those earlier
// cutovers consumed) and output counting.
CutoverOptions cutover_options(Deployment& deployment, const GraphInstance& from,
                               const CutoverDocuments& documents, const CutoverRequest& request);

struct PlanRunEntry {
  explicit PlanRunEntry(RunPlan run_plan) : plan(std::move(run_plan)) {}

  std::uint64_t id = 0;
  std::string plan_name;
  // Repository revision.
  std::uint64_t plan_revision = 0;
  RunPlan plan;
  // A rerun (ControlPlane::rerun_phase): the Run it reran a phase of, and the phase.
  std::optional<std::uint64_t> rerun_of;
  std::optional<PhaseKind> rerun_phase;
  // The open debug session (debug_control.cpp), if any.
  mutable std::mutex debug_mutex;
  std::shared_ptr<DebugSession> debug;
  std::unique_ptr<Run> run;
};

class ControlCore {
 public:
  explicit ControlCore(ControlOptions options);
  ControlCore(const ControlCore&) = delete;
  ControlCore& operator=(const ControlCore&) = delete;
  ControlCore(ControlCore&&) = delete;
  ControlCore& operator=(ControlCore&&) = delete;
  ~ControlCore();

  Status init();

  // Connects the remote peers of `profile` (ControlOptions::connect_remote_peers) and adds
  // them to `detail` (audit). With ControlOptions::restrict_remote_peers, a peer the
  // allow-list refuses fails it first (nothing is connected) and, when `caller` is given, is
  // audited as an Access refusal of `action`.
  Status connect_peers(const Principal* caller, std::string_view action,
                       const text::DeploymentDocument& profile, std::string& detail);
  // The profile's resource budget against the plugin hosts and its remote peers (D12):
  // FailedPrecondition with every problem (text::check_resource_budget()) before anything is
  // connected or deployed.
  Status check_budget(const text::DeploymentDocument& profile) const;
  // `text` with the path of every plugin library in the registry (NodeOrigin::location of a
  // Plugin or ProcessHost type) replaced by its file name: Control API results carry no
  // absolute paths (docs/control-api.md).
  std::string name_libraries(std::string text) const;
  // Records an audited action with `status` as its outcome; returns `status`.
  Status audit(const Principal& caller, AuditClass audit_class, std::string_view action,
               std::string target, const Status& status, std::string detail = {});
  // Whether `name` is usable as a resource name of `kind` by `caller` (a caller whose grants
  // decide needs a plain recording name when there is no recording root).
  bool plain_name(const Principal& caller, ResourceKind kind, const std::string& name) const;
  // principal_allows() for a name that is also plain_name().
  bool allows(const Principal& caller, Permission permission, ResourceKind kind,
              const std::string& name) const {
    return principal_allows(caller, permission, kind, name) && plain_name(caller, kind, name);
  }
  // PermissionDenied (audited as Access) unless `caller` holds `permission` on some resource:
  // the check before a command's arguments are read.
  Status authorize(const Principal& caller, Permission permission, std::string_view action);
  // As authorize(), for a call that acts on no single resource: `permission` on every resource.
  Status authorize_engine(const Principal& caller, Permission permission, std::string_view action);
  // Access to the existing resource `name` of `kind`, which `target` names in the audit: Ok
  // when `caller` holds `permission` on it; otherwise `missing` (the status of a resource that
  // does not exist, so nothing tells it does) when the caller may not read it, PermissionDenied
  // when it may. Refusals are audited as Access.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): action, target, name.
  Status check_resource(const Principal& caller, Permission permission, std::string_view action,
                        const std::string& target, ResourceKind kind, const std::string& name,
                        const Status& missing);
  // A resource named to be created (or replaced): PermissionDenied (audited) unless `caller`
  // holds `permission` on it, whether it exists or not.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): action, kind, name.
  Status check_new_resource(const Principal& caller, Permission permission, std::string_view action,
                            ResourceKind kind, const std::string& name);
  // A repository document by name (ResourceKind::Graph); `missing` is "no <kind> '<name>'".
  Status check_document(const Principal& caller, Permission permission, std::string_view action,
                        text::DocumentKind kind, const std::string& name);
  // check_document() for read on each named document (empty names are skipped): what a call
  // that reads other documents (a profile, a run config) needs.
  Status check_readable(
      const Principal& caller, std::string_view action,
      std::initializer_list<std::pair<text::DocumentKind, const std::string*>> documents);
  // check_document() for read on each subgraph document `graph` uses, once per name: what a
  // call that runs, deploys or hands out a loaded graph needs. A published graph inlines the
  // subgraphs its instances name (checked with the publisher's rights only); a subgraph holds
  // no instances itself, so these are all it uses.
  Status check_subgraphs(const Principal& caller, std::string_view action,
                         const GraphRevision& graph);
  // find_deployment() / find_run() and check_resource() on the deployment's graph / the Run's
  // plan.
  Result<std::shared_ptr<Deployment>> deployment_for(const Principal& caller, Permission permission,
                                                     std::string_view action, std::uint64_t id);
  Result<std::shared_ptr<PlanRunEntry>> run_for(const Principal& caller, Permission permission,
                                                std::string_view action, std::uint64_t id);

  Result<std::shared_ptr<Deployment>> find_deployment(std::uint64_t id) const;
  Result<std::shared_ptr<PlanRunEntry>> find_run(std::uint64_t id) const;
  // Keeps `entry` and forgets the oldest finished Runs beyond ControlOptions::run_history.
  void add_run(std::shared_ptr<PlanRunEntry> entry);
  static DeploymentInfo describe(Deployment& deployment);
  static PlanRunInfo describe(const PlanRunEntry& entry);
  RecordingInfo recording_info() const;

  // The current revision of a profile / run config document (empty name = none).
  Result<text::DeploymentDocument> load_profile(const std::string& name) const;
  Result<text::RunConfigDocument> load_run_config(const std::string& name) const;
  // With `reader`, a graph reference or subgraph version the reader may not read resolves as
  // if it did not exist (a draft must not inline documents its author cannot read). `reader`
  // must outlive the options.
  text::LoadOptions load_options(const Principal* reader = nullptr) const;
  // Validation options of the repository's documents (registry, graph references).
  text::ValidationOptions validation_options(const Principal* reader = nullptr) const;
  // Loads `json` of `kind` and returns its canonical text (publish).
  Result<std::string> canonical(text::DocumentKind kind, const std::string& json,
                                const Principal* reader = nullptr) const;

  ControlOptions options_;
  // ControlOptions::gateway's addresses, parsed by init().
  std::vector<IpNetwork> gateway_networks_;
  Secrets secrets_;
  AuditLog audit_;
  TokenStore tokens_;
  Repository repository_;
  // Declared before the engine: the engine's hooks point at them.
  LogRing logs_;
  RecordingTap tap_;
  NullSink null_sink_;
  std::unique_ptr<Engine> engine_;

  mutable std::mutex mutex_;
  std::map<std::uint64_t, std::shared_ptr<Deployment>> deployments_;
  std::map<std::uint64_t, std::shared_ptr<PlanRunEntry>> runs_;
  std::uint64_t next_deployment_ = 1;

  // The repository graph revisions deployments ran (deploy, cutover, membership change), by
  // the engine's GraphRevision::revision() number, which is what a recording names: graph
  // name and repository revision (mutex_). Only the numbers of this process's recordings
  // map; recordings this plane started carry session_ (kSessionMetadataKey). note_revision()
  // also tells the active recording (a Source record, format 1.5), which keeps the revision
  // after a restart: an instance created after the recording started (the only ones it taps)
  // is noted while it records.
  void note_revision(const GraphInstance& instance, std::uint64_t revision);
  std::map<std::uint64_t, std::pair<std::string, std::uint64_t>> repository_revisions_;
  const std::string session_ = new_session_id();
#ifdef FE_CONTROL_RECORDING
  // The repository revision of graph `graph` that recording `recording` was made with
  // (repro.cpp), from its Source records when it was made against this repository, else from
  // repository_revisions_ when this plane started it: FailedPrecondition when neither holds
  // (another repository, or a 1.4 recording made before a restart) or no deployment ran the
  // recorded revision (a Run Plan's graph), InvalidArgument when it holds several revisions
  // of the graph, NotFound when none.
  Result<std::uint64_t> recorded_revision(const std::string& recording,
                                          const std::string& graph) const;
#endif

  // Artifact download tokens (artifact_control.cpp): what each grants, until it is used,
  // expires (monotonic clock) or its artifact is deleted.
  struct DownloadGrant {
    std::string token;
    std::uint64_t artifact = 0;
    std::int64_t expires_ns = 0;
    std::string principal;
    // An export (export_artifact()): the artifact is held while its content streams.
    bool held = false;
  };
  // Issues a download token (artifacts.download and artifacts.export, audited as `action`).
  Result<ArtifactDownload> issue_download(const Principal& caller, std::string_view action,
                                          std::uint64_t id, std::int64_t ttl_ns, bool held);
  std::mutex downloads_mutex_;
  std::vector<DownloadGrant> downloads_;

  // Shadow runs by deployment ID (active or last); ended with their deployment. Lock order:
  // shadow_mutex_ -> mutex_ (shadow_start checks the deployment still exists).
  mutable std::mutex shadow_mutex_;
  std::map<std::uint64_t, ShadowEntry> shadows_;
  // A revision cutover of a deployment (ControlPlane::cutover(); cutover_control.cpp),
  // audited as `action`.
  Result<CutoverReport> cutover_deployment(const ControlPlane& plane, const Principal& caller,
                                           std::string_view action, const CutoverRequest& request);
  // Loads the deployment's current profile (connecting its remote peers, named in `detail`)
  // and run config.
  Status load_cutover_documents(const Principal& caller, std::string_view action,
                                const Deployment& deployment, CutoverDocuments& documents,
                                std::string& detail);
  // Ends a claimed cutover: on success the deployment runs result.instance at repository
  // revision `revision` and its shadow run (fed by the replaced instance) ends. Returns the
  // audit detail.
  std::string finish_cutover(const ControlPlane& plane, Deployment& deployment,
                             CutoverResult& result, std::uint64_t revision);
  // A membership change of a deployment (ControlPlane::change_membership();
  // membership_control.cpp), audited as `action`.
  Result<MembershipReport> change_membership(const ControlPlane& plane, const Principal& caller,
                                             std::string_view action,
                                             const MembershipRequest& request);

  // Ends the shadow run of deployment `id`, if any, and forgets it (undeploy).
  void drop_shadow(std::uint64_t id);
  // Ends the active shadow run of deployment `id` fed by `production` (a cutover replaced
  // it), keeping its final report with `reason` (shadow_status()). Returns whether one ended.
  bool end_shadow(const ControlPlane& plane, std::uint64_t id, const GraphInstance* production,
                  const std::string& reason);

#ifdef FE_CONTROL_RECORDING
  // Releases a recording that stopped by itself (recording_control.cpp): the recorder's
  // on_stopped() names its generation, the reaper thread (started with the first recording,
  // joined by stop_reaper()) finishes it if it is still the held one. Declared before the
  // recorder, which may call on_stopped() until it is destroyed.
  void start_reaper_locked();
  void stop_reaper();
  void reap_recordings();
  std::mutex reaper_mutex_;
  std::condition_variable reaper_cv_;
  std::uint64_t reaper_pending_ = 0;  // a generation to release (0 = none)
  bool reaper_exit_ = false;
  std::thread reaper_;
#endif

  // The active (or last) recording.
  mutable std::mutex recording_mutex_;
#ifdef FE_CONTROL_RECORDING
  std::unique_ptr<recording::Recorder> recorder_;
  // Counts the recorders created (recording_mutex_).
  std::uint64_t recording_generation_ = 0;
#endif
  bool recording_active_ = false;
  // The last recording stopped by itself and was released; recording.stop still returns its
  // final state, once.
  bool recording_released_ = false;
  // Name and canonical policy of the active recording.
  std::string recording_name_;
  text::JsonValue recording_policy_;
  RecordingInfo last_recording_;
};

}  // namespace fe::control::detail
