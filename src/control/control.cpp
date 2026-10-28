// ControlPlane: repository, deployments, Run Plan runs, recording and events on one engine.
#include "flowengine/control/control.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/config.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/packet_tap.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"
#include "flowengine/text/diff.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"
#include "flowengine/text/validation.h"

#include "control/control_core.h"
#include "control/json_forms.h"
#include "control/redaction.h"
#include "control/test_access.h"
#include "internal/engine_access.h"
#include "internal/event_bus.h"
#include "internal/graph_data.h"

#ifdef FE_CONTROL_RECORDING
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#endif

namespace fe::control {

namespace detail {

namespace {

std::string kind_label(text::DocumentKind kind) {
  return std::string(kind_name(kind));
}

std::string target_of(text::DocumentKind kind, const std::string& name) {
  return kind_label(kind) + " " + name;
}

std::string deployment_target(std::uint64_t id) {
  return "deployment " + std::to_string(id);
}

std::string run_target(std::uint64_t id) {
  return "run " + std::to_string(id);
}

// "graph", "deployment", "recording", "artifact": a resource kind in an audit target.
std::string lower_kind(ResourceKind kind) {
  std::string out(resource_kind_name(kind));
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

// "set a.gain=2.0, reset b.offset; boundary NextPacket; expected epoch 3".
std::string transaction_summary(const ConfigTransaction& transaction) {
  std::string out;
  for (const auto& [node, params] : transaction.set) {
    for (const auto& [param, value] : params.entries()) {
      out += out.empty() ? "set " : ", set ";
      out.append(node).append(".").append(param).append("=").append(param_value_to_string(value));
    }
  }
  for (const auto& [node, params] : transaction.reset) {
    for (const std::string& param : params) {
      out += out.empty() ? "reset " : ", reset ";
      out.append(node).append(".").append(param);
    }
  }
  out += "; boundary " + std::string(effect_boundary_name(transaction.boundary)) +
         "; expected epoch " + std::to_string(transaction.expected_epoch);
  return out;
}

// Permission tags an operation sees: the caller's permission names on the deployment of
// graph `graph` (admin: also the operation's own tag).
std::vector<std::string> operation_permissions(const Principal& caller,
                                               const GraphInstance& instance,
                                               const OperationRequest& request,
                                               const std::string& graph) {
  std::vector<std::string> tags;
  for (std::size_t i = 0; i < kPermissionCount; ++i) {
    const auto permission = static_cast<Permission>(i);
    if (principal_allows(caller, permission, ResourceKind::Deployment, graph)) {
      tags.emplace_back(permission_name(permission));
    }
  }
  if (principal_allows(caller, Permission::Admin, ResourceKind::Deployment, graph)) {
    const GraphNode* node = instance.revision().find_node(request.node);
    if (node != nullptr) {
      for (const OperationDescriptor& operation : node->descriptor.operations) {
        if (operation.id == request.operation && !operation.permission.empty()) {
          tags.push_back(operation.permission);
        }
      }
    }
  }
  return tags;
}

}  // namespace

OutputCallback output_counter(Deployment& deployment) {
  Deployment* counted = &deployment;
  return [counted](std::string_view output, const PacketRef& /*packet*/) {
    const std::scoped_lock lock(counted->mutex);
    ++counted->outputs[std::string(output)];
  };
}

// ---- LogRing / RecordingTap ----

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void LogRing::write(const LogRecord& record) noexcept {
  const std::string message = secrets_.redact(record.message);
  LogRecord redacted = record;
  redacted.message = message;
  downstream_.write(redacted);
  const std::scoped_lock lock(mutex_);
  if (recording_ != nullptr) {
    recording_->write(redacted);
  }
  if (capacity_ == 0) {
    return;
  }
  if (records_.size() == capacity_) {
    records_.pop_front();
  }
  LoggedRecord kept;
  kept.wall_time_ns = wall_ns();
  kept.level = record.level;
  kept.component = std::string(record.component);
  kept.message = message;
  kept.code = record.code;
  kept.run_id = record.run_id;
  kept.plan_run_id = record.plan_run_id;
  kept.graph = std::string(record.graph);
  kept.node = std::string(record.node);
  records_.push_back(std::move(kept));
}

void LogRing::set_recording_sink(LogSink* sink) noexcept {
  const std::scoped_lock lock(mutex_);
  recording_ = sink;
}

std::vector<LoggedRecord> LogRing::records() const {
  const std::scoped_lock lock(mutex_);
  return {records_.begin(), records_.end()};
}

TapToken RecordingTap::wants(const TapPoint& point) {
  const std::scoped_lock lock(mutex_);
  if (current_ == nullptr) {
    return kNoTap;
  }
  const TapToken inner = current_->wants(point);
  if (inner == kNoTap || next_token_ == kNoTap) {
    return kNoTap;
  }
  const TapToken token = next_token_++;
  entries_[token] = Entry{current_, inner};
  return token;
}

void RecordingTap::on_packet(TapToken token, const PacketRef& packet) noexcept {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(token);
  if (it != entries_.end()) {
    it->second.tap->on_packet(it->second.token, packet);
  }
}

void RecordingTap::set(PacketTap* tap) {
  const std::scoped_lock lock(mutex_);
  current_ = tap;
  entries_.clear();
}

// ---- ControlCore ----

ControlCore::ControlCore(ControlOptions options)
    : options_(std::move(options)),
      logs_(options_.engine.hooks.log_sink_or_default(), secrets_, options_.log_history) {}

ControlCore::~ControlCore() {
#ifdef FE_CONTROL_RECORDING
  stop_reaper();
#endif
  {
    const std::scoped_lock lock(recording_mutex_);
    tap_.set(nullptr);
    logs_.set_recording_sink(nullptr);
#ifdef FE_CONTROL_RECORDING
    if (recorder_ != nullptr) {
      (void)recorder_->stop();
    }
#endif
  }
  std::map<std::uint64_t, ShadowEntry> shadows;
  {
    const std::scoped_lock lock(shadow_mutex_);
    shadows.swap(shadows_);
  }
  shadows.clear();  // shadow runs end before the deployments they are fed by
  std::map<std::uint64_t, std::shared_ptr<PlanRunEntry>> runs;
  std::map<std::uint64_t, std::shared_ptr<Deployment>> deployments;
  {
    const std::scoped_lock lock(mutex_);
    runs.swap(runs_);
    deployments.swap(deployments_);
  }
  runs.clear();
  deployments.clear();
  engine_.reset();
}

namespace {

// ControlOptions::allowed_remote_peers and ::gateway as create() checks them; the gateway
// networks.
Result<std::vector<IpNetwork>> check_access_options(const ControlOptions& options) {
  for (const std::string& pattern : options.allowed_remote_peers) {
    FE_RETURN_IF_ERROR(check_peer_pattern(pattern));
  }
  return gateway_networks(options.gateway);
}

}  // namespace

Status ControlCore::init() {
  if (options_.engine.hooks.packet_tap != nullptr) {
    return invalid_argument_error(
        "ControlOptions::engine.hooks.packet_tap must be null (the control plane taps for "
        "recordings)");
  }
  // The remote peer allow-list and the gateway addresses.
  FE_ASSIGN_OR_RETURN(gateway_networks_, check_access_options(options_));
  FE_RETURN_IF_ERROR(repository_.open(options_.repository_directory));
  FE_RETURN_IF_ERROR(audit_.open(options_.audit_log, options_.audit_history));
  FE_RETURN_IF_ERROR(tokens_.open(options_.token_file));
  for (std::string& token : tokens_.values()) {
    secrets_.add(std::move(token));
  }
  for (const std::string& secret : options_.known_secrets) {
    secrets_.add(secret);
  }
  EngineOptions engine = options_.engine;
  // Artifact handles name the engine by the repository's ID, which a repository directory
  // keeps across restarts (D8); one that is no engine ID leaves the default.
  if (engine.engine_id.empty() && valid_engine_id(repository_.id())) {
    engine.engine_id = repository_.id();
  }
  engine.hooks.log_sink = &logs_;
  engine.hooks.packet_tap = &tap_;
  if (engine.secret_resolver) {
    engine.secret_resolver = [resolver = engine.secret_resolver,
                              secrets = &secrets_](std::string_view name) -> Result<std::string> {
      Result<std::string> value = resolver(name);
      if (value.ok()) {
        secrets->add(*value);
      }
      return value;
    };
  }
  FE_ASSIGN_OR_RETURN(engine_, Engine::create(std::move(engine)));
  return {};
}

Status ControlCore::audit(const Principal& caller, AuditClass audit_class, std::string_view action,
                          std::string target, const Status& status, std::string detail) {
  AuditRecord record;
  record.audit_class = audit_class;
  record.action = std::string(action);
  record.principal = caller.name;
  record.role = caller.role;
  record.grants = grants_summary(caller.grants);
  record.groups = caller.groups;
  record.gateway = caller.gateway;
  record.target = std::move(target);
  record.outcome = status.code();
  if (!status.ok()) {
    detail += (detail.empty() ? "" : "; ") + status.message();
  }
  record.detail = secrets_.redact(detail);
  audit_.append(std::move(record), logs_);
  return status;
}

namespace {

// "role 'operate' lacks", or "the grants of 'alice' lack" for a caller whose grants decide.
std::string who_lacks(const Principal& caller) {
  return caller.grants.empty() ? "role '" + std::string(role_name(caller.role)) + "' lacks"
                               : "the grants of '" + caller.name + "' lack";
}

}  // namespace

bool ControlCore::plain_name(const Principal& caller, ResourceKind kind,
                             const std::string& name) const {
  // Without a recording root a recording is named by a path, which a prefix grant cannot bound
  // ("line3-x/../elsewhere"): a caller whose grants decide gets plain names only.
  return caller.grants.empty() || kind != ResourceKind::Recording ||
         !options_.recording_root.empty() || valid_name(name);
}

Status ControlCore::authorize(const Principal& caller, Permission permission,
                              std::string_view action) {
  if (principal_holds(caller, permission)) {
    return {};
  }
  const Status denied(StatusCode::PermissionDenied,
                      std::string(action) + ": " + who_lacks(caller) + " the '" +
                          std::string(permission_name(permission)) + "' permission");
  return audit(caller, AuditClass::Access, action, {}, denied);
}

Status ControlCore::authorize_engine(const Principal& caller, Permission permission,
                                     std::string_view action) {
  FE_RETURN_IF_ERROR(authorize(caller, permission, action));
  if (principal_allows(caller, permission)) {
    return {};
  }
  const Status denied(StatusCode::PermissionDenied,
                      std::string(action) + ": " + who_lacks(caller) + " the '" +
                          std::string(permission_name(permission)) +
                          "' permission on every resource, which this call needs");
  return audit(caller, AuditClass::Access, action, {}, denied);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): action, target, name.
Status ControlCore::check_resource(const Principal& caller, Permission permission,
                                   std::string_view action, const std::string& target,
                                   ResourceKind kind, const std::string& name,
                                   const Status& missing) {
  if (principal_allows(caller, permission, kind, name) && plain_name(caller, kind, name)) {
    return {};
  }
  const std::string why = who_lacks(caller) + " the '" + std::string(permission_name(permission)) +
                          "' permission on " + std::string(resource_kind_name(kind)) + " '" + name +
                          "'";
  if (!principal_allows(caller, Permission::Read, kind, name) || !plain_name(caller, kind, name)) {
    // Hidden: the caller gets what a missing resource answers; the audit keeps the reason.
    (void)audit(caller, AuditClass::Access, action, target, missing, why);
    return missing;
  }
  return audit(caller, AuditClass::Access, action, target,
               Status(StatusCode::PermissionDenied, std::string(action) + ": " + why));
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): action, kind, name.
Status ControlCore::check_new_resource(const Principal& caller, Permission permission,
                                       std::string_view action, ResourceKind kind,
                                       const std::string& name) {
  if (principal_allows(caller, permission, kind, name) && plain_name(caller, kind, name)) {
    return {};
  }
  return audit(caller, AuditClass::Access, action, lower_kind(kind) + " " + name,
               Status(StatusCode::PermissionDenied,
                      std::string(action) + ": " + who_lacks(caller) + " the '" +
                          std::string(permission_name(permission)) + "' permission on " +
                          std::string(resource_kind_name(kind)) + " '" + name + "'"));
}

Status ControlCore::check_document(const Principal& caller, Permission permission,
                                   std::string_view action, text::DocumentKind kind,
                                   const std::string& name) {
  return check_resource(caller, permission, action, target_of(kind, name), ResourceKind::Graph,
                        name, not_found_error("no " + kind_label(kind) + " '" + name + "'"));
}

Status ControlCore::check_readable(
    const Principal& caller, std::string_view action,
    std::initializer_list<std::pair<text::DocumentKind, const std::string*>> documents) {
  for (const auto& [kind, name] : documents) {
    if (!name->empty()) {
      FE_RETURN_IF_ERROR(check_document(caller, Permission::Read, action, kind, *name));
    }
  }
  return {};
}

Status ControlCore::check_subgraphs(const Principal& caller, std::string_view action,
                                    const GraphRevision& graph) {
  // The document a graph with instances was loaded from (empty for a flat graph); parsed here
  // so that a document that does not parse refuses rather than skips the check.
  const std::string& source = fe::detail::GraphAccess::data(graph).document;
  if (source.empty()) {
    return {};
  }
  FE_ASSIGN_OR_RETURN(const text::JsonValue document, text::parse_json(source));
  const text::JsonValue* instances = document.find("instances");
  if (instances == nullptr) {
    return {};
  }
  std::set<std::string> checked;
  for (const text::JsonValue& instance : instances->items()) {
    const text::JsonValue* name = instance.find("subgraph");
    if (name != nullptr && name->is_string() && checked.insert(name->as_string()).second) {
      FE_RETURN_IF_ERROR(check_document(caller, Permission::Read, action,
                                        text::DocumentKind::Subgraph, name->as_string()));
    }
  }
  return {};
}

Result<std::shared_ptr<Deployment>> ControlCore::deployment_for(const Principal& caller,
                                                                Permission permission,
                                                                std::string_view action,
                                                                std::uint64_t id) {
  FE_ASSIGN_OR_RETURN(std::shared_ptr<Deployment> deployment, find_deployment(id));
  FE_RETURN_IF_ERROR(check_resource(caller, permission, action, deployment_target(id),
                                    ResourceKind::Deployment, deployment->graph,
                                    not_found_error("no deployment " + std::to_string(id))));
  return deployment;
}

Result<std::shared_ptr<PlanRunEntry>> ControlCore::run_for(const Principal& caller,
                                                           Permission permission,
                                                           std::string_view action,
                                                           std::uint64_t id) {
  FE_ASSIGN_OR_RETURN(std::shared_ptr<PlanRunEntry> entry, find_run(id));
  FE_RETURN_IF_ERROR(check_resource(caller, permission, action, run_target(id),
                                    ResourceKind::Deployment, entry->plan_name,
                                    not_found_error("no run " + std::to_string(id))));
  return entry;
}

std::string new_session_id() {
  static std::atomic<std::uint64_t> planes{0};
  return std::to_string(wall_ns()) + "-" + std::to_string(planes.fetch_add(1) + 1);
}

void ControlCore::note_revision(const GraphInstance& instance, std::uint64_t revision) {
  const GraphRevision& graph = instance.revision();
  {
    const std::scoped_lock lock(mutex_);
    repository_revisions_[graph.revision()] = {graph.name(), revision};
  }
#ifdef FE_CONTROL_RECORDING
  recording::RecordedGraphSource source;
  source.graph = graph.name();
  source.graph_revision = graph.revision();
  source.source_revision = revision;
  source.membership_epoch = instance.membership_epoch();
  const std::scoped_lock lock(recording_mutex_);
  if (recording_active_ && recorder_ != nullptr) {
    (void)recorder_->describe_source(source);  // FailedPrecondition once it stopped
  }
#endif
}

Result<std::shared_ptr<Deployment>> ControlCore::find_deployment(std::uint64_t id) const {
  const std::scoped_lock lock(mutex_);
  const auto it = deployments_.find(id);
  if (it == deployments_.end()) {
    return not_found_error("no deployment " + std::to_string(id));
  }
  return it->second;
}

Result<std::shared_ptr<PlanRunEntry>> ControlCore::find_run(std::uint64_t id) const {
  const std::scoped_lock lock(mutex_);
  const auto it = runs_.find(id);
  if (it == runs_.end()) {
    return not_found_error("no run " + std::to_string(id));
  }
  return it->second;
}

void ControlCore::add_run(std::shared_ptr<PlanRunEntry> entry) {
  std::vector<std::shared_ptr<PlanRunEntry>> evicted;
  {
    const std::scoped_lock lock(mutex_);
    runs_[entry->id] = std::move(entry);
    // Forget the oldest finished Runs beyond the history bound.
    for (auto it = runs_.begin(); it != runs_.end() && runs_.size() > options_.run_history;) {
      if (it->second->run->done()) {
        evicted.push_back(std::move(it->second));
        it = runs_.erase(it);
      } else {
        ++it;
      }
    }
  }
}

DeploymentInfo ControlCore::describe(Deployment& deployment) {
  DeploymentInfo info;
  info.id = deployment.id;
  info.graph = deployment.graph;
  info.profile = deployment.profile;
  info.run_config = deployment.run_config;
  const std::shared_ptr<GraphInstance> instance = deployment.current();
  info.progress = instance->progress();
  if (is_terminal(info.progress.state)) {
    // Collects the ended run's result once (wait() hands it over to one caller).
    Result<RunResult> result = instance->wait(0);
    if (result.ok()) {
      const std::scoped_lock lock(deployment.mutex);
      deployment.has_result = true;
      deployment.result = result->status;
      deployment.result_run = result->stats.run_id;
    }
  }
  const std::scoped_lock lock(deployment.mutex);
  info.graph_revision = deployment.graph_revision;
  if (deployment.instance != instance) {
    info.progress = deployment.instance->progress();  // cut over meanwhile: the new run
  }
  // A result belongs to the run the progress shows (not to one a later start() replaced).
  info.has_result = deployment.has_result && deployment.result_run == info.progress.run_id;
  info.result = info.has_result ? deployment.result : Status();
  info.outputs = deployment.outputs;
  info.last_cutover = deployment.last_cutover;
  return info;
}

PlanRunInfo ControlCore::describe(const PlanRunEntry& entry) {
  PlanRunInfo info;
  info.id = entry.id;
  info.plan = entry.plan_name;
  info.plan_revision = entry.plan_revision;
  info.outcome = entry.run->outcome();
  info.current_phase = entry.run->current_phase();
  info.rerun_of = entry.rerun_of;
  info.rerun_phase = entry.rerun_phase;
  for (const PhaseKind kind : entry.plan.phases()) {
    const PhasePlan* phase = entry.plan.phase(kind);
    info.phases.push_back({kind, phase->graph.name(), phase->graph.revision()});
  }
  info.done = entry.run->done();
  if (info.done) {
    Result<PlanRunResult> result = entry.run->wait(0);
    if (result.ok()) {
      info.status = result->status;
      info.debug_tainted = result->debug_tainted;
    }
  }
  std::shared_ptr<DebugSession> debug;
  {
    const std::scoped_lock lock(entry.debug_mutex);
    debug = entry.debug;
  }
  info.debug_tainted = info.debug_tainted || (debug != nullptr && debug->tainted());
  return info;
}

Status ControlCore::connect_peers(const Principal* caller, std::string_view action,
                                  const text::DeploymentDocument& profile, std::string& detail) {
  if (profile.remote_peers.empty()) {
    return {};
  }
  std::string endpoints;
  for (const text::RemotePeerSpec& peer : profile.remote_peers) {
    endpoints += (endpoints.empty() ? "" : ", ") + peer.endpoint;
  }
  detail += "; remote peers " + endpoints;
  // The allow-list bounds which hosts a caller's profile makes this program connect to.
  for (const text::RemotePeerSpec& peer : profile.remote_peers) {
    const Status allowed = options_.restrict_remote_peers
                               ? remote_peer_allowed(peer.endpoint, options_.allowed_remote_peers)
                               : Status();
    if (!allowed.ok()) {
      return caller != nullptr && allowed.code() == StatusCode::PermissionDenied
                 ? audit(*caller, AuditClass::Access, action, "remote peer " + peer.endpoint,
                         allowed)
                 : allowed;
    }
  }
  if (!options_.connect_remote_peers) {
    return failed_precondition_error(
        "the profile lists remote peers (" + endpoints +
        "), but this program cannot connect them (no remote node support)");
  }
  return options_.connect_remote_peers(profile.remote_peers);
}

Status ControlCore::check_budget(const text::DeploymentDocument& profile) const {
  const std::vector<text::Diagnostic> issues = text::check_resource_budget(
      profile, options_.registry != nullptr ? *options_.registry : NodeRegistry::global());
  if (issues.empty()) {
    return {};
  }
  std::string message =
      "deployment profile '" + profile.profile.name + "' does not fit its resource budget";
  for (const text::Diagnostic& issue : issues) {
    message += "; " + issue.message;
  }
  return failed_precondition_error(name_libraries(std::move(message)));
}

std::string ControlCore::name_libraries(std::string text) const {
  const NodeRegistry& registry =
      options_.registry != nullptr ? *options_.registry : NodeRegistry::global();
  for (const std::string& type : registry.type_ids()) {
    const Result<NodeOrigin> origin = registry.origin(type);
    if (origin.ok() &&
        (origin->hosting == NodeHosting::Plugin || origin->hosting == NodeHosting::ProcessHost)) {
      const std::string name = std::filesystem::u8path(origin->location).filename().u8string();
      text = name_path(std::move(text), origin->location, name);
    }
  }
  return text;
}

Result<text::DeploymentDocument> ControlCore::load_profile(const std::string& name) const {
  if (name.empty()) {
    return text::DeploymentDocument{};
  }
  FE_ASSIGN_OR_RETURN(const std::string json,
                      repository_.get(text::DocumentKind::Deployment, name, 0));
  return text::load_deployment(json);
}

Result<text::RunConfigDocument> ControlCore::load_run_config(const std::string& name) const {
  if (name.empty()) {
    return text::RunConfigDocument{};
  }
  FE_ASSIGN_OR_RETURN(const std::string json,
                      repository_.get(text::DocumentKind::RunConfig, name, 0));
  return text::load_run_config(json);
}

text::LoadOptions ControlCore::load_options(const Principal* reader) const {
  text::LoadOptions options;
  options.registry = options_.registry;
  // A reference "dir/x.json" or "x" names graph "x" of the repository.
  options.read_file = [this, reader](std::string_view reference) -> Result<std::string> {
    std::string name(reference.substr(reference.find_last_of("/\\") + 1));
    constexpr std::string_view kExtension = ".json";
    if (name.size() > kExtension.size() &&
        name.compare(name.size() - kExtension.size(), kExtension.size(), kExtension) == 0) {
      name.resize(name.size() - kExtension.size());
    }
    const bool readable =
        reader == nullptr || principal_allows(*reader, Permission::Read, ResourceKind::Graph, name);
    if (!readable) {
      // Not passed on to ControlOptions::read_file either, which may map names to the same
      // documents.
      return not_found_error("no published graph for reference '" + std::string(reference) + "'");
    }
    if (valid_name(name)) {
      Result<std::string> graph = repository_.get(text::DocumentKind::Graph, name, 0);
      if (graph.ok()) {
        return graph;
      }
    }
    if (options_.read_file) {
      return options_.read_file(reference);
    }
    return not_found_error("no published graph for reference '" + std::string(reference) + "'");
  };
  // Subgraph versions are the published revisions of subgraph documents.
  options.resolve_subgraph = [this, reader](std::string_view name,
                                            std::uint64_t version) -> Result<std::string> {
    // kDraft would select the draft: only published revisions are versions. A reader that may
    // not read the subgraph finds no version of it.
    if (version == 0 || version == kDraft ||
        (reader != nullptr &&
         !principal_allows(*reader, Permission::Read, ResourceKind::Graph, name))) {
      return not_found_error("subgraph '" + std::string(name) + "' has no published version " +
                             std::to_string(version));
    }
    return repository_.get(text::DocumentKind::Subgraph, std::string(name), version);
  };
  return options;
}

text::ValidationOptions ControlCore::validation_options(const Principal* reader) const {
  text::ValidationOptions options;
  options.registry = options_.registry;
  const text::LoadOptions load = load_options(reader);
  options.read_file = load.read_file;
  options.resolve_subgraph = load.resolve_subgraph;
  options.capabilities = engine_->capabilities();
  return options;
}

Result<std::string> ControlCore::canonical(text::DocumentKind kind, const std::string& json,
                                           const Principal* reader) const {
  switch (kind) {
    case text::DocumentKind::Graph: {
      FE_ASSIGN_OR_RETURN(const GraphRevision graph, text::load_graph(json, load_options(reader)));
      return text::save_graph(graph);
    }
    case text::DocumentKind::RunPlan: {
      FE_ASSIGN_OR_RETURN(const RunPlan plan, text::load_run_plan(json, load_options(reader)));
      return text::save_run_plan(plan);
    }
    case text::DocumentKind::Deployment: {
      FE_ASSIGN_OR_RETURN(const text::DeploymentDocument document, text::load_deployment(json));
      return text::save_deployment(document);
    }
    case text::DocumentKind::RunConfig: {
      FE_ASSIGN_OR_RETURN(const text::RunConfigDocument document, text::load_run_config(json));
      return text::save_run_config(document);
    }
    case text::DocumentKind::Subgraph: {
      // The revision number is the version: a draft does not choose it.
      FE_ASSIGN_OR_RETURN(const text::JsonValue document, text::parse_json(json));
      if (document.find("version") != nullptr) {
        return invalid_argument_error(
            "$.version: the repository numbers subgraph versions (each published revision is "
            "one); remove \"version\" from the draft");
      }
      return text::canonical_subgraph(json, load_options(reader));
    }
  }
  return invalid_argument_error("unknown document kind");
}

}  // namespace detail

using detail::Deployment;
using detail::PlanRunEntry;

// ---- ControlPlane ----

ControlPlane::ControlPlane(std::unique_ptr<detail::ControlCore> core) noexcept
    : core_(std::move(core)) {}

ControlPlane::~ControlPlane() = default;

Result<std::unique_ptr<ControlPlane>> ControlPlane::create(ControlOptions options) {
  auto core = std::make_unique<detail::ControlCore>(std::move(options));
  FE_RETURN_IF_ERROR(core->init());
  if (core->options_.engine_ready) {
    FE_RETURN_IF_ERROR(core->options_.engine_ready(*core->engine_));
  }
  // The current deployment profiles of a stored repository connect their remote peers, as
  // when they were published, so that graphs using their node types load after a restart. A
  // peer that is not reachable now is logged; deploying the profile tries again.
  for (const DocumentInfo& document : core->repository_.list()) {
    if (document.kind != text::DocumentKind::Deployment || document.current == 0) {
      continue;
    }
    std::string detail;
    const Result<text::DeploymentDocument> profile = core->load_profile(document.name);
    const Status connected =
        profile.ok() ? core->connect_peers(nullptr, {}, *profile, detail) : profile.status();
    if (!connected.ok()) {
      const std::string message = "deployment profile '" + document.name +
                                  "': remote peers not connected at start: " + connected.message();
      LogRecord record;
      record.level = LogLevel::Warn;
      record.component = "control";
      record.message = message;
      record.code = connected.code();
      core->logs_.write(record);
    }
  }
  return std::unique_ptr<ControlPlane>(new ControlPlane(std::move(core)));
}

Status ControlPlane::authorize(const Principal& caller, Permission permission,
                               std::string_view action) {
  return core_->authorize(caller, permission, action);
}

// ---- Repository ----

Result<std::vector<DocumentInfo>> ControlPlane::list_documents(const Principal& caller) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "documents.list"));
  std::vector<DocumentInfo> documents = core_->repository_.list();
  documents.erase(std::remove_if(documents.begin(), documents.end(),
                                 [&caller](const DocumentInfo& document) {
                                   return !principal_allows(caller, Permission::Read,
                                                            ResourceKind::Graph, document.name);
                                 }),
                  documents.end());
  return documents;
}

Result<std::string> ControlPlane::get_document(const Principal& caller, text::DocumentKind kind,
                                               const std::string& name, std::uint64_t revision) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "documents.get"));
  FE_RETURN_IF_ERROR(core_->check_document(caller, Permission::Read, "documents.get", kind, name));
  FE_ASSIGN_OR_RETURN(std::string json, core_->repository_.get(kind, name, revision));
  // Without the bodies of the subgraphs (and plan graphs) it inlines that the caller may not
  // read.
  return detail::redact_document(caller, kind, std::move(json));
}

Status ControlPlane::put_draft(const Principal& caller, text::DocumentKind kind,
                               const std::string& name, const std::string& json) {
  constexpr std::string_view kAction = "documents.put";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Publish, kAction));
  // Whether the document exists or not: the answer must not tell.
  FE_RETURN_IF_ERROR(
      core_->check_new_resource(caller, Permission::Publish, kAction, ResourceKind::Graph, name));
  const std::string target = detail::target_of(kind, name);
  const auto fail = [&](const Status& status) {
    return core_->audit(caller, AuditClass::Publish, kAction, target, status, "draft");
  };
  if (!detail::valid_name(name)) {
    return fail(invalid_argument_error("bad document name '" + name + "'"));
  }
  Result<text::JsonValue> parsed = text::parse_json(json);
  if (!parsed.ok()) {
    return fail(parsed.status());
  }
  Result<text::DocumentKind> actual = text::document_kind(*parsed);
  if (!actual.ok()) {
    return fail(actual.status());
  }
  if (*actual != kind) {
    return fail(invalid_argument_error("the document is a " + detail::kind_label(*actual) +
                                       ", not a " + detail::kind_label(kind)));
  }
  const text::JsonValue* own_name = parsed->find("name");
  if (own_name != nullptr && own_name->is_string() && own_name->as_string() != name) {
    return fail(invalid_argument_error("the document is named '" + own_name->as_string() +
                                       "', not '" + name + "'"));
  }
  return fail(core_->repository_.put_draft(kind, name, json));
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters): name, then profile.
Result<text::ValidationReport> ControlPlane::validate_draft(const Principal& caller,
                                                            text::DocumentKind kind,
                                                            const std::string& name,
                                                            const std::string& profile) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  constexpr std::string_view kAction = "documents.validate";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, kAction));
  FE_RETURN_IF_ERROR(core_->check_document(caller, Permission::Read, kAction, kind, name));
  FE_RETURN_IF_ERROR(
      core_->check_readable(caller, kAction, {{text::DocumentKind::Deployment, &profile}}));
  FE_ASSIGN_OR_RETURN(std::string draft, core_->repository_.get(kind, name, kDraft));
  FE_ASSIGN_OR_RETURN(const text::DeploymentDocument deployment, core_->load_profile(profile));
  text::ValidationOptions options = core_->validation_options(&caller);
  options.deployment = profile.empty() ? nullptr : &deployment;
  // Inlined subgraphs and plan graphs the caller may not read resolve as if not inlined.
  draft = detail::strip_document(caller, kind, std::move(draft));
  options.read_file = detail::strip_reader(caller, std::move(options.read_file));
  text::ValidationReport report = text::validate_document(draft, options);
  for (text::Diagnostic& diagnostic : report.diagnostics) {
    diagnostic.message = core_->name_libraries(std::move(diagnostic.message));
  }
  return report;
}

Result<text::CompileReport> ControlPlane::compile_report(const Principal& caller,
                                                         text::DocumentKind kind,
                                                         const std::string& name,
                                                         std::uint64_t revision,
                                                         const std::string& profile) {
  constexpr std::string_view kAction = "documents.report";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, kAction));
  FE_RETURN_IF_ERROR(core_->check_document(caller, Permission::Read, kAction, kind, name));
  FE_RETURN_IF_ERROR(
      core_->check_readable(caller, kAction, {{text::DocumentKind::Deployment, &profile}}));
  FE_ASSIGN_OR_RETURN(std::string draft, core_->repository_.get(kind, name, revision));
  FE_ASSIGN_OR_RETURN(const text::DeploymentDocument deployment, core_->load_profile(profile));
  text::ValidationOptions options = core_->validation_options(&caller);
  options.deployment = profile.empty() ? nullptr : &deployment;
  // As documents.validate: what the caller may not read does not resolve.
  draft = detail::strip_document(caller, kind, std::move(draft));
  options.read_file = detail::strip_reader(caller, std::move(options.read_file));
  text::CompileReport report = text::compile_report(draft, options);
  for (text::Diagnostic& diagnostic : report.validation.diagnostics) {
    diagnostic.message = core_->name_libraries(std::move(diagnostic.message));
  }
  for (text::GraphReport& graph : report.graphs) {
    for (text::ReportBoundary& boundary : graph.boundaries) {
      boundary.location = core_->name_libraries(std::move(boundary.location));
    }
    for (text::ReportCopy& copy : graph.copies) {
      copy.detail = core_->name_libraries(std::move(copy.detail));
    }
  }
  return report;
}

Result<std::uint64_t> ControlPlane::publish(const Principal& caller, text::DocumentKind kind,
                                            const std::string& name) {
  constexpr std::string_view kAction = "documents.publish";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Publish, kAction));
  FE_RETURN_IF_ERROR(core_->check_document(caller, Permission::Publish, kAction, kind, name));
  const std::string target = detail::target_of(kind, name);
  std::uint64_t base = 0;
  Result<std::string> draft = core_->repository_.get_draft(kind, name, base);
  // Graph references and subgraphs the caller may not read do not resolve: publishing would
  // inline them into a document it may read.
  Result<std::string> canonical =
      draft.ok() ? core_->canonical(kind, *draft, &caller) : Result<std::string>(draft.status());
  // A profile's remote peers serve node types the graphs it deploys use: connected before the
  // profile is published, as --profile connects them before documents load.
  std::string peers;
  if (canonical.ok() && kind == text::DocumentKind::Deployment) {
    const Result<text::DeploymentDocument> profile = text::load_deployment(*canonical);
    const Status connected =
        profile.ok() ? core_->connect_peers(&caller, kAction, *profile, peers) : profile.status();
    if (!connected.ok()) {
      canonical = connected;
    }
  }
  Result<std::uint64_t> revision =
      canonical.ok() ? core_->repository_.publish_draft(kind, name, *canonical, caller.name, base)
                     : Result<std::uint64_t>(canonical.status());
  if (!revision.ok()) {
    return core_->audit(caller, AuditClass::Publish, kAction, target, revision.status(),
                        peers.empty() ? std::string() : peers.substr(2));
  }
  (void)core_->audit(caller, AuditClass::Publish, kAction, target, {},
                     "revision " + std::to_string(*revision) + peers);
  return revision;
}

Status ControlPlane::rollback(const Principal& caller, text::DocumentKind kind,
                              const std::string& name, std::uint64_t revision) {
  constexpr std::string_view kAction = "documents.rollback";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Publish, kAction));
  FE_RETURN_IF_ERROR(core_->check_document(caller, Permission::Publish, kAction, kind, name));
  return core_->audit(caller, AuditClass::Rollback, kAction, detail::target_of(kind, name),
                      core_->repository_.set_current(kind, name, revision),
                      "revision " + std::to_string(revision));
}

Result<std::vector<text::DiffEntry>> ControlPlane::diff(const Principal& caller,
                                                        text::DocumentKind kind,
                                                        const std::string& name, std::uint64_t from,
                                                        std::uint64_t to) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "documents.diff"));
  FE_RETURN_IF_ERROR(core_->check_document(caller, Permission::Read, "documents.diff", kind, name));
  FE_ASSIGN_OR_RETURN(const std::string before, core_->repository_.get(kind, name, from));
  FE_ASSIGN_OR_RETURN(const std::string after, core_->repository_.get(kind, name, to));
  text::DiffOptions options;
  options.registry = core_->options_.registry;
  const text::LoadOptions load = core_->load_options(&caller);
  // The entries of instances whose subgraph, and of plan graphs, the caller may not read fold
  // into one redacted entry each.
  detail::DiffRedaction redaction(caller);
  redaction.add_document(kind, before);
  redaction.add_document(kind, after);
  options.read_file = redaction.reader(load.read_file);
  options.resolve_subgraph = load.resolve_subgraph;
  FE_ASSIGN_OR_RETURN(std::vector<text::DiffEntry> entries,
                      text::diff_documents(before, after, options));
  return redaction.apply(kind, std::move(entries));
}

// ---- Deployments ----

Result<std::uint64_t> ControlPlane::deploy(const Principal& caller, const DeployRequest& request) {
  constexpr std::string_view kAction = "deployments.create";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Publish, kAction));
  FE_RETURN_IF_ERROR(core_->check_new_resource(caller, Permission::Publish, kAction,
                                               ResourceKind::Deployment, request.graph));
  // The documents it reads: the graph, and the profile and run config when named.
  FE_RETURN_IF_ERROR(core_->check_readable(caller, kAction,
                                           {{text::DocumentKind::Graph, &request.graph},
                                            {text::DocumentKind::Deployment, &request.profile},
                                            {text::DocumentKind::RunConfig, &request.run_config}}));
  std::string detail = "graph " + request.graph;
  const auto fail = [&](const Status& status) {
    return core_->audit(caller, AuditClass::Publish, kAction, {}, status, detail);
  };
  auto deployment = std::make_shared<Deployment>();
  Result<std::string> json = core_->repository_.get(text::DocumentKind::Graph, request.graph,
                                                    request.revision, &deployment->graph_revision);
  if (!json.ok()) {
    return fail(json.status());
  }
  detail += "@" + std::to_string(deployment->graph_revision);
  // The profile's remote peers first: they serve node types of the graph.
  Result<text::DeploymentDocument> profile = core_->load_profile(request.profile);
  if (!profile.ok()) {
    return fail(profile.status());
  }
  const Status fits = core_->check_budget(*profile);
  if (!fits.ok()) {
    return fail(fits);
  }
  const Status connected = core_->connect_peers(&caller, kAction, *profile, detail);
  if (!connected.ok()) {
    return fail(connected);
  }
  Result<GraphRevision> graph = text::load_graph(*json, core_->load_options());
  Result<text::RunConfigDocument> run_config = core_->load_run_config(request.run_config);
  for (const Status* status : {&graph.status(), &run_config.status()}) {
    if (!status->ok()) {
      return fail(*status);
    }
  }
  FE_RETURN_IF_ERROR(core_->check_subgraphs(caller, kAction, *graph));
  InstanceOptions options;
  options.deployment = profile->profile;
  options.run_config = run_config->params;
  Result<std::unique_ptr<GraphInstance>> instance =
      core_->engine_->instantiate(*graph, std::move(options));
  if (!instance.ok()) {
    return fail(instance.status());
  }
  core_->note_revision(**instance, deployment->graph_revision);
  deployment->graph = request.graph;
  deployment->profile = request.profile;
  deployment->run_config = request.run_config;
  const auto main_inputs = run_config->inputs.find(PhaseKind::Main);
  if (main_inputs != run_config->inputs.end()) {
    deployment->inputs = main_inputs->second;
  }
  deployment->instance = std::move(instance).value();
  {
    const std::scoped_lock lock(core_->mutex_);
    deployment->id = core_->next_deployment_++;
    core_->deployments_[deployment->id] = deployment;
  }
  (void)core_->audit(caller, AuditClass::Publish, kAction,
                     detail::deployment_target(deployment->id), {}, detail);
  return deployment->id;
}

Status ControlPlane::undeploy(const Principal& caller, std::uint64_t id) {
  constexpr std::string_view kAction = "deployments.delete";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Publish, kAction));
  Result<std::shared_ptr<Deployment>> found =
      core_->deployment_for(caller, Permission::Publish, kAction, id);
  std::shared_ptr<Deployment> removed = found.ok() ? *found : nullptr;
  Status status = found.status();
  if (removed != nullptr) {
    // Not while a cutover runs: it would complete into the removed deployment.
    const std::scoped_lock lock(removed->mutex);
    if (removed->removed) {
      status = not_found_error("no deployment " + std::to_string(id));
    } else if (removed->cutting_over) {
      status = failed_precondition_error("deployment " + std::to_string(id) +
                                         " is being cut over (delete it once that ended)");
    } else {
      removed->removed = true;
    }
  }
  if (status.ok()) {
    {
      const std::scoped_lock lock(core_->mutex_);
      core_->deployments_.erase(id);
    }
    core_->drop_shadow(id);
  }
  // The instance is destroyed (its run aborted) once no other call uses it.
  removed.reset();
  return core_->audit(caller, AuditClass::Publish, kAction, detail::deployment_target(id), status);
}

Result<std::vector<DeploymentInfo>> ControlPlane::deployments(const Principal& caller) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "deployments.list"));
  std::vector<std::shared_ptr<Deployment>> all;
  {
    const std::scoped_lock lock(core_->mutex_);
    for (const auto& [id, deployment] : core_->deployments_) {
      if (principal_allows(caller, Permission::Read, ResourceKind::Deployment, deployment->graph)) {
        all.push_back(deployment);
      }
    }
  }
  std::vector<DeploymentInfo> out;
  out.reserve(all.size());
  for (const auto& deployment : all) {
    out.push_back(detail::ControlCore::describe(*deployment));
  }
  return out;
}

Result<DeploymentInfo> ControlPlane::deployment(const Principal& caller, std::uint64_t id) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "deployments.get"));
  FE_ASSIGN_OR_RETURN(const std::shared_ptr<Deployment> deployment,
                      core_->deployment_for(caller, Permission::Read, "deployments.get", id));
  return detail::ControlCore::describe(*deployment);
}

Result<DeploymentMetrics> ControlPlane::deployment_metrics(const Principal& caller,
                                                           std::uint64_t id) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "deployments.metrics"));
  FE_ASSIGN_OR_RETURN(const std::shared_ptr<Deployment> deployment,
                      core_->deployment_for(caller, Permission::Read, "deployments.metrics", id));
  const std::shared_ptr<GraphInstance> instance = deployment->current();
  DeploymentMetrics metrics;
  metrics.nodes = instance->node_metrics();
  metrics.edges = instance->edge_metrics();
  return metrics;
}

Status ControlPlane::start(const Principal& caller, std::uint64_t id, RunMode mode) {
  constexpr std::string_view kAction = "deployments.start";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Operate, kAction));
  const std::string detail = "mode " + std::string(run_mode_name(mode));
  Result<std::shared_ptr<Deployment>> found =
      core_->deployment_for(caller, Permission::Operate, kAction, id);
  if (!found.ok()) {
    return core_->audit(caller, AuditClass::RunStart, kAction, detail::deployment_target(id),
                        found.status(), detail);
  }
  Deployment* deployment = found->get();
  RunOptions options;
  options.mode = mode;
  options.inputs = deployment->inputs;
  options.on_output = detail::output_counter(*deployment);
  std::shared_ptr<GraphInstance> instance;
  Status status;
  {
    // A run that ended uncollected is discarded by start().
    const std::scoped_lock lock(deployment->mutex);
    status = deployment->check_live_locked();
    if (status.ok()) {
      deployment->outputs.clear();
      deployment->has_result = false;
      deployment->consumed_inputs.clear();
      deployment->result = {};
      instance = deployment->instance;
    }
  }
  if (status.ok()) {
    status = instance->start(std::move(options));
  }
  return core_->audit(caller, AuditClass::RunStart, kAction, detail::deployment_target(id), status,
                      detail);
}

namespace {

// The instance of deployment `id` a call acts on (NotFound once deleted), when `caller` holds
// `permission` on it (ControlCore::deployment_for()); `graph` receives its graph's name.
Result<std::shared_ptr<GraphInstance>> live_instance(detail::ControlCore& core,
                                                     const Principal& caller, Permission permission,
                                                     std::string_view action, std::uint64_t id,
                                                     std::string* graph = nullptr) {
  FE_ASSIGN_OR_RETURN(const std::shared_ptr<Deployment> deployment,
                      core.deployment_for(caller, permission, action, id));
  if (graph != nullptr) {
    *graph = deployment->graph;
  }
  return deployment->live_instance();
}

// Runs `control` on deployment `id`'s instance and audits it.
template <typename Control>
Status control_deployment(detail::ControlCore& core, const Principal& caller, std::uint64_t id,
                          AuditClass audit_class, std::string_view action, const Control& control,
                          std::string detail = {}) {
  FE_RETURN_IF_ERROR(core.authorize(caller, Permission::Operate, action));
  Result<std::shared_ptr<GraphInstance>> instance =
      live_instance(core, caller, Permission::Operate, action, id);
  const Status status = instance.ok() ? control(**instance) : instance.status();
  return core.audit(caller, audit_class, action, detail::deployment_target(id), status,
                    std::move(detail));
}

}  // namespace

Status ControlPlane::pause(const Principal& caller, std::uint64_t id) {
  return control_deployment(*core_, caller, id, AuditClass::RunStop, "deployments.pause",
                            [](GraphInstance& instance) { return instance.pause(); });
}

Status ControlPlane::resume(const Principal& caller, std::uint64_t id) {
  return control_deployment(*core_, caller, id, AuditClass::RunStart, "deployments.resume",
                            [](GraphInstance& instance) { return instance.resume(); });
}

Status ControlPlane::drain(const Principal& caller, std::uint64_t id) {
  return control_deployment(*core_, caller, id, AuditClass::RunStop, "deployments.drain",
                            [](GraphInstance& instance) { return instance.drain(); });
}

Status ControlPlane::stop(const Principal& caller, std::uint64_t id, StopRequest request) {
  return control_deployment(
      *core_, caller, id, AuditClass::RunStop, "deployments.stop",
      [request](GraphInstance& instance) { return instance.stop(request); },
      "mode " + std::string(stop_mode_name(request.mode)));
}

Result<ConfigCommit> ControlPlane::commit_config(const Principal& caller, std::uint64_t id,
                                                 ConfigTransaction transaction) {
  constexpr std::string_view kAction = "deployments.config";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Configure, kAction));
  transaction.caller = caller.name;
  std::string detail = detail::transaction_summary(transaction);
  Result<std::shared_ptr<GraphInstance>> instance =
      live_instance(*core_, caller, Permission::Configure, kAction, id);
  Result<ConfigCommit> commit = instance.ok() ? (*instance)->commit_config(transaction)
                                              : Result<ConfigCommit>(instance.status());
  if (commit.ok()) {
    detail += "; committed epoch " + std::to_string(commit->epoch);
  }
  const Status status = commit.ok() ? Status() : commit.status();
  (void)core_->audit(caller, AuditClass::Config, kAction, detail::deployment_target(id), status,
                     std::move(detail));
  return commit;
}

Result<std::vector<ParamProvenance>> ControlPlane::config_provenance(const Principal& caller,
                                                                     std::uint64_t id,
                                                                     const std::string& node) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "deployments.provenance"));
  FE_ASSIGN_OR_RETURN(
      const std::shared_ptr<Deployment> deployment,
      core_->deployment_for(caller, Permission::Read, "deployments.provenance", id));
  return deployment->current()->config_provenance(node);
}

Result<OperationRecord> ControlPlane::invoke_operation(const Principal& caller, std::uint64_t id,
                                                       OperationRequest request) {
  constexpr std::string_view kAction = "deployments.operation";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Operate, kAction));
  std::string detail = request.node + "." + request.operation;
  std::string graph;
  Result<std::shared_ptr<GraphInstance>> instance =
      live_instance(*core_, caller, Permission::Operate, kAction, id, &graph);
  Result<OperationRecord> record = instance.status();
  if (instance.ok()) {
    request.caller = caller.name;
    request.permissions = detail::operation_permissions(caller, **instance, request, graph);
    record = (*instance)->invoke_operation(request);
  }
  if (record.ok()) {
    detail += " #" + std::to_string(record->id) + " (" + record->param_summary +
              "): " + std::string(operation_state_name(record->state));
  }
  const Status status = record.ok() ? Status() : record.status();
  (void)core_->audit(caller, AuditClass::Operation, kAction, detail::deployment_target(id), status,
                     std::move(detail));
  return record;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): IDs, then a timeout.
Result<OperationRecord> ControlPlane::watch_operation(const Principal& caller, std::uint64_t id,
                                                      std::uint64_t operation,
                                                      std::int64_t timeout_ns) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "deployments.watchOperation"));
  FE_ASSIGN_OR_RETURN(
      const std::shared_ptr<Deployment> deployment,
      core_->deployment_for(caller, Permission::Read, "deployments.watchOperation", id));
  return deployment->current()->watch_operation(operation, timeout_ns);
}

// ---- Runs ----

namespace {

// A Run runs every graph of its plan: `caller` needs read on each and on the subgraphs they use
// (a published plan inlines its graphs, and they their subgraphs, checked with the publisher's
// rights only). One it may not read answers as missing.
Status check_plan_graphs(detail::ControlCore& core, const Principal& caller,
                         std::string_view action, const RunPlan& plan) {
  const std::vector<PhaseKind> phases = plan.phases();
  for (const PhaseKind kind : phases) {
    const GraphRevision& graph = plan.phase(kind)->graph;
    FE_RETURN_IF_ERROR(core.check_document(caller, Permission::Read, action,
                                           text::DocumentKind::Graph, graph.name()));
    FE_RETURN_IF_ERROR(core.check_subgraphs(caller, action, graph));
  }
  return {};
}

}  // namespace

Result<std::uint64_t> ControlPlane::start_run(const Principal& caller,
                                              const PlanRunRequest& request) {
  constexpr std::string_view kAction = "runs.start";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Operate, kAction));
  FE_RETURN_IF_ERROR(core_->check_new_resource(caller, Permission::Operate, kAction,
                                               ResourceKind::Deployment, request.plan));
  // The documents it reads: the plan, and the profile and run config when named (a run config
  // given inline is no document).
  const std::string inline_run_config;
  FE_RETURN_IF_ERROR(core_->check_readable(
      caller, kAction,
      {{text::DocumentKind::RunPlan, &request.plan},
       {text::DocumentKind::Deployment, &request.profile},
       {text::DocumentKind::RunConfig,
        request.run_config_document.has_value() ? &inline_run_config : &request.run_config}}));
  std::string detail = "runplan " + request.plan;
  const auto fail = [&](const Status& status) {
    return core_->audit(caller, AuditClass::RunStart, kAction, {}, status, detail);
  };
  std::uint64_t revision = 0;
  Result<std::string> json = core_->repository_.get(text::DocumentKind::RunPlan, request.plan,
                                                    request.revision, &revision);
  if (!json.ok()) {
    return fail(json.status());
  }
  detail += "@" + std::to_string(revision);
  // The profile's remote peers first: they serve node types of the plan's graphs.
  Result<text::DeploymentDocument> profile = core_->load_profile(request.profile);
  if (!profile.ok()) {
    return fail(profile.status());
  }
  const Status fits = core_->check_budget(*profile);
  if (!fits.ok()) {
    return fail(fits);
  }
  const Status connected = core_->connect_peers(&caller, kAction, *profile, detail);
  if (!connected.ok()) {
    return fail(connected);
  }
  Result<RunPlan> plan = text::load_run_plan(*json, core_->load_options());
  Result<text::RunConfigDocument> run_config =
      request.run_config_document.has_value()
          ? Result<text::RunConfigDocument>(*request.run_config_document)
          : core_->load_run_config(request.run_config);
  for (const Status* status : {&plan.status(), &run_config.status()}) {
    if (!status->ok()) {
      return fail(*status);
    }
  }
  FE_RETURN_IF_ERROR(check_plan_graphs(*core_, caller, kAction, *plan));
  RunRequest run_request;
  run_request.inputs = run_config->inputs;
  run_request.deployment = profile->profile;
  run_request.run_config = run_config->params;
  {
#ifdef FE_CONTROL_RECORDING
    const std::scoped_lock lock(core_->recording_mutex_);
    if (core_->recording_active_ && core_->recorder_ != nullptr) {
      (void)core_->recorder_->describe(*plan);
    }
#endif
  }
  Result<std::unique_ptr<Run>> run = core_->engine_->start_run(*plan, std::move(run_request));
  if (!run.ok()) {
    return fail(run.status());
  }
  auto entry = std::make_shared<PlanRunEntry>(*plan);
  entry->id = (*run)->id();
  entry->plan_name = request.plan;
  entry->plan_revision = revision;
  entry->run = std::move(run).value();
  const std::uint64_t id = entry->id;
  core_->add_run(std::move(entry));
  (void)core_->audit(caller, AuditClass::RunStart, kAction, detail::run_target(id), {}, detail);
  return id;
}

Result<std::uint64_t> ControlPlane::rerun_phase(const Principal& caller, std::uint64_t id,
                                                PhaseKind phase) {
  constexpr std::string_view kAction = "runs.rerun";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Operate, kAction));
  const std::string detail =
      "rerun of run " + std::to_string(id) + " phase " + std::string(phase_kind_name(phase));
  const auto fail = [&](const Status& status) {
    return core_->audit(caller, AuditClass::RunStart, kAction, detail::run_target(id), status,
                        detail);
  };
  Result<std::shared_ptr<PlanRunEntry>> source =
      core_->run_for(caller, Permission::Operate, kAction, id);
  if (!source.ok()) {
    return fail(source.status());
  }
  FE_RETURN_IF_ERROR(check_plan_graphs(*core_, caller, kAction, (*source)->plan));
  Result<std::unique_ptr<Run>> run = core_->engine_->rerun_phase(*(*source)->run, phase, {});
  if (!run.ok()) {
    return fail(run.status());
  }
  auto entry = std::make_shared<PlanRunEntry>((*source)->plan);
  entry->id = (*run)->id();
  entry->plan_name = (*source)->plan_name;
  entry->plan_revision = (*source)->plan_revision;
  entry->rerun_of = id;
  entry->rerun_phase = phase;
  entry->run = std::move(run).value();
  const std::uint64_t new_id = entry->id;
  core_->add_run(std::move(entry));
  (void)core_->audit(caller, AuditClass::RunStart, kAction, detail::run_target(new_id), {}, detail);
  return new_id;
}

Status ControlPlane::cancel_run(const Principal& caller, std::uint64_t id) {
  constexpr std::string_view kAction = "runs.cancel";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Operate, kAction));
  Result<std::shared_ptr<PlanRunEntry>> entry =
      core_->run_for(caller, Permission::Operate, kAction, id);
  if (entry.ok()) {
    (*entry)->run->cancel();
  }
  return core_->audit(caller, AuditClass::RunStop, kAction, detail::run_target(id),
                      entry.ok() ? Status() : entry.status());
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): IDs, then a timeout.
Status ControlPlane::stop_phase(const Principal& caller, std::uint64_t id,
                                std::int64_t timeout_ns) {
  constexpr std::string_view kAction = "runs.stopPhase";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Operate, kAction));
  Result<std::shared_ptr<PlanRunEntry>> entry =
      core_->run_for(caller, Permission::Operate, kAction, id);
  const Status status = entry.ok() ? (*entry)->run->stop_phase(timeout_ns) : entry.status();
  return core_->audit(caller, AuditClass::RunStop, kAction, detail::run_target(id), status);
}

Result<std::vector<PlanRunInfo>> ControlPlane::runs(const Principal& caller) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "runs.list"));
  std::vector<std::shared_ptr<PlanRunEntry>> all;
  {
    const std::scoped_lock lock(core_->mutex_);
    for (const auto& [id, entry] : core_->runs_) {
      if (principal_allows(caller, Permission::Read, ResourceKind::Deployment, entry->plan_name)) {
        all.push_back(entry);
      }
    }
  }
  std::vector<PlanRunInfo> out;
  out.reserve(all.size());
  for (const auto& entry : all) {
    out.push_back(detail::ControlCore::describe(*entry));
  }
  return out;
}

Result<PlanRunInfo> ControlPlane::run(const Principal& caller, std::uint64_t id) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "runs.get"));
  FE_ASSIGN_OR_RETURN(const std::shared_ptr<PlanRunEntry> entry,
                      core_->run_for(caller, Permission::Read, "runs.get", id));
  return detail::ControlCore::describe(*entry);
}

Result<RunPhaseMetrics> ControlPlane::run_metrics(const Principal& caller, std::uint64_t id) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "runs.metrics"));
  FE_ASSIGN_OR_RETURN(const std::shared_ptr<PlanRunEntry> entry,
                      core_->run_for(caller, Permission::Read, "runs.metrics", id));
  return entry->run->phase_metrics();
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): IDs, then a timeout.
Result<PlanRunResult> ControlPlane::wait_run(const Principal& caller, std::uint64_t id,
                                             std::int64_t timeout_ns) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "runs.wait"));
  FE_ASSIGN_OR_RETURN(const std::shared_ptr<PlanRunEntry> entry,
                      core_->run_for(caller, Permission::Read, "runs.wait", id));
  return entry->run->wait(timeout_ns);
}

// ---- Events and state ----

Result<std::unique_ptr<EventSubscription>> ControlPlane::subscribe(const Principal& caller,
                                                                   SubscribeOptions options) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "events"));
  return core_->engine_->subscribe(std::move(options));
}

Result<Snapshot> ControlPlane::snapshot(const Principal& caller) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "snapshot"));
  Snapshot snapshot;
  // Taken first: events after it may already show in the state below, never the reverse.
  snapshot.event_sequence = fe::detail::EngineAccess::events(*core_->engine_)->last_sequence();
  FE_ASSIGN_OR_RETURN(snapshot.deployments, deployments(caller));
  FE_ASSIGN_OR_RETURN(snapshot.runs, runs(caller));
  snapshot.recording = core_->recording_info();
  if (!snapshot.recording.name.empty() &&
      !core_->allows(caller, Permission::Read, ResourceKind::Recording, snapshot.recording.name)) {
    snapshot.recording = RecordingInfo();  // as if there were none
  }
  return snapshot;
}

bool ControlPlane::event_visible(const Principal& caller, const Event& event) const {
  if (event.kind == EventKind::Gap || principal_allows(caller, Permission::Read)) {
    return true;
  }
  if (event.plan_run_id != 0) {
    std::string plan;
    {
      const std::scoped_lock lock(core_->mutex_);
      const auto it = core_->runs_.find(event.plan_run_id);
      if (it == core_->runs_.end()) {
        return false;  // forgotten: its plan is unknown
      }
      plan = it->second->plan_name;
    }
    return principal_allows(caller, Permission::Read, ResourceKind::Deployment, plan);
  }
  // A deployment's events name its graph, which is the deployment's resource name. The
  // engine's own events (no graph: recordings, domains) and disk pressure (which names a graph
  // a Run Plan author may have chosen, without the Run) need read on every resource.
  return !event.graph.empty() && event.kind != EventKind::DiskPressure &&
         principal_allows(caller, Permission::Read, ResourceKind::Deployment, event.graph);
}

Result<EngineInfo> ControlPlane::engine_info(const Principal& caller) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "engine.info"));
  EngineInfo info;
  info.engine_id = core_->engine_->artifacts().engine_id();
  info.capabilities = core_->engine_->capabilities();
  info.domains = core_->engine_->domain_metrics();
  info.topology = cpu_topology();
  const NodeRegistry& registry =
      core_->options_.registry != nullptr ? *core_->options_.registry : NodeRegistry::global();
  for (const std::string& id : registry.type_ids()) {
    Result<NodeDescriptor> descriptor = registry.descriptor(id);
    if (descriptor.ok()) {  // Unregistered since type_ids() (a plugin was unloaded).
      info.node_types.push_back(std::move(descriptor).value());
    }
  }
  return info;
}

std::string ControlPlane::redact(std::string_view text) const {
  return core_->secrets_.redact(text);
}

// ---- Access control ----

std::optional<Principal> ControlPlane::authenticate(std::string_view token) const {
  return core_->tokens_.authenticate(token);
}

void ControlPlane::audit_authentication_failure(std::string_view source, std::string_view reason) {
  (void)core_->audit(Principal{"(unauthenticated)", Role::ReadOnly}, AuditClass::Access,
                     "authenticate", std::string(source),
                     Status(StatusCode::PermissionDenied, std::string(reason)));
}

void ControlPlane::audit_proxy(const Principal& caller, std::string_view command,
                               std::string_view engine, const Status& outcome) {
  (void)core_->audit(caller, AuditClass::Proxy, command, "engine " + std::string(engine), outcome);
}

Result<std::string> ControlPlane::create_token(const Principal& caller, const std::string& name,
                                               Role role) {
  constexpr std::string_view kAction = "tokens.create";
  FE_RETURN_IF_ERROR(core_->authorize_engine(caller, Permission::Admin, kAction));
  Result<std::string> token = core_->tokens_.create(name, role);
  if (token.ok()) {
    core_->secrets_.add(*token);
  }
  (void)core_->audit(caller, AuditClass::Permission, kAction, "token " + name,
                     token.ok() ? Status() : token.status(),
                     "role " + std::string(role_name(role)));
  return token;
}

Status ControlPlane::revoke_token(const Principal& caller, const std::string& name) {
  constexpr std::string_view kAction = "tokens.revoke";
  FE_RETURN_IF_ERROR(core_->authorize_engine(caller, Permission::Admin, kAction));
  return core_->audit(caller, AuditClass::Permission, kAction, "token " + name,
                      core_->tokens_.revoke(name));
}

Result<std::vector<TokenInfo>> ControlPlane::tokens(const Principal& caller) {
  FE_RETURN_IF_ERROR(core_->authorize_engine(caller, Permission::Admin, "tokens.list"));
  return core_->tokens_.list();
}

Result<std::vector<AuditRecord>> ControlPlane::audit(const Principal& caller, std::uint64_t after,
                                                     std::size_t limit) {
  FE_RETURN_IF_ERROR(core_->authorize_engine(caller, Permission::Admin, "audit.list"));
  return core_->audit_.after(after, limit);
}

Status detail::ControlPlaneTestAccess::mark_removed(ControlPlane& plane, std::uint64_t id) {
  FE_ASSIGN_OR_RETURN(const std::shared_ptr<Deployment> deployment,
                      plane.core_->find_deployment(id));
  const std::scoped_lock lock(deployment->mutex);
  deployment->removed = true;
  return {};
}

}  // namespace fe::control
