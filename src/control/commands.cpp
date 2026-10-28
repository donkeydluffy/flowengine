// JSON commands of the Control API (flowengine/control/commands.h, docs/control-api.md).
#include "flowengine/control/commands.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/config.h"
#include "flowengine/control/control.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/operation.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"
#include "flowengine/text/diff.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"
#include "flowengine/text/validation.h"
#include "flowengine/version.h"

#include "control/control_core.h"
#include "control/json_forms.h"

namespace fe::control {

namespace {

using text::JsonValue;

constexpr std::size_t kMaxEventsPerCall = 1000;
// Bound on the waits of runs.wait, deployments.watchOperation and events.list, so a
// request never holds its connection (and a service stop) longer; clients wait again.
constexpr std::int64_t kMaxWaitNs = 30'000'000'000;
constexpr std::size_t kStatusCodes =
    static_cast<std::size_t>(StatusCode::RequiresNewGraphRevision) + 1;

// Reads the members of a command's argument object; the first problem is kept and
// finish() rejects members nobody read.
class Args {
 public:
  Args(const JsonValue& value, std::string_view command) : value_(&value), command_(command) {
    if (!value.is_null() && !value.is_object()) {
      fail("arguments must be a JSON object");
    }
  }

  const JsonValue* member(std::string_view key) {
    read_.insert(std::string(key));
    const JsonValue* found = value_->find(key);
    return found != nullptr && !found->is_null() ? found : nullptr;
  }

  std::string string(std::string_view key, bool required, std::string fallback = {}) {
    const JsonValue* found = member(key);
    if (found == nullptr) {
      if (required) {
        fail("missing \"" + std::string(key) + "\"");
      }
      return fallback;
    }
    if (!found->is_string()) {
      fail("\"" + std::string(key) + "\" must be a string");
      return fallback;
    }
    return found->as_string();
  }

  std::uint64_t u64(std::string_view key, bool required, std::uint64_t fallback = 0) {
    const JsonValue* found = member(key);
    if (found == nullptr) {
      if (required) {
        fail("missing \"" + std::string(key) + "\"");
      }
      return fallback;
    }
    const bool non_negative = found->type() == text::JsonType::UInt ||
                              (found->type() == text::JsonType::Int && found->as_int() >= 0);
    if (!non_negative) {
      fail("\"" + std::string(key) + "\" must be a non-negative integer");
      return fallback;
    }
    return found->as_uint();
  }

  std::int64_t i64(std::string_view key, std::int64_t fallback) {
    const JsonValue* found = member(key);
    if (found == nullptr) {
      return fallback;
    }
    if (found->type() != text::JsonType::Int) {
      fail("\"" + std::string(key) + "\" must be an integer");
      return fallback;
    }
    return found->as_int();
  }

  // An array of strings (absent = empty).
  std::vector<std::string> strings(std::string_view key) {
    std::vector<std::string> out;
    const JsonValue* found = member(key);
    if (found == nullptr) {
      return out;
    }
    if (!found->is_array()) {
      fail("\"" + std::string(key) + "\" must be an array of strings");
      return out;
    }
    for (const JsonValue& item : found->items()) {
      if (!item.is_string()) {
        fail("\"" + std::string(key) + "\" must be an array of strings");
        return {};
      }
      out.push_back(item.as_string());
    }
    return out;
  }

  double number(std::string_view key, double fallback) {
    const JsonValue* found = member(key);
    if (found == nullptr) {
      return fallback;
    }
    if (!found->is_number()) {
      fail("\"" + std::string(key) + "\" must be a number");
      return fallback;
    }
    return found->as_double();
  }

  // The items of an array of objects (absent = none).
  std::vector<const JsonValue*> objects(std::string_view key) {
    std::vector<const JsonValue*> out;
    const JsonValue* found = member(key);
    if (found == nullptr) {
      return out;
    }
    if (!found->is_array()) {
      fail("\"" + std::string(key) + "\" must be an array of objects");
      return out;
    }
    for (const JsonValue& item : found->items()) {
      if (!item.is_object()) {
        fail("\"" + std::string(key) + "\" must be an array of objects");
        return {};
      }
      out.push_back(&item);
    }
    return out;
  }

  bool boolean(std::string_view key, bool fallback) {
    const JsonValue* found = member(key);
    if (found == nullptr) {
      return fallback;
    }
    if (!found->is_bool()) {
      fail("\"" + std::string(key) + "\" must be true or false");
      return fallback;
    }
    return found->as_bool();
  }

  // A wait in nanoseconds, 0..kMaxWaitNs (absent = 0; negative = the maximum).
  std::int64_t wait(std::string_view key) {
    const std::int64_t value = i64(key, 0);
    return value < 0 ? kMaxWaitNs : std::min(value, kMaxWaitNs);
  }

  // A document revision: a number, "draft", or absent (0 = current).
  std::uint64_t revision(std::string_view key) {
    const JsonValue* found = member(key);
    if (found != nullptr && found->is_string()) {
      if (found->as_string() != "draft") {
        fail("\"" + std::string(key) + R"(" must be a revision number or "draft")");
      }
      return kDraft;
    }
    return u64(key, false, 0);
  }

  text::DocumentKind kind() {
    const std::string name = string("kind", true);
    if (!status_.ok()) {
      return text::DocumentKind::Graph;
    }
    Result<text::DocumentKind> kind = detail::parse_kind(name);
    if (!kind.ok()) {
      fail(kind.status().message());
      return text::DocumentKind::Graph;
    }
    return *kind;
  }

  // An enumerator named by `name_of` over [0, count).
  template <typename E, typename NameOf>
  E enumeration(std::string_view key, E fallback, std::size_t count, NameOf name_of) {
    const std::string name = string(key, false);
    if (name.empty()) {
      return fallback;
    }
    for (std::size_t i = 0; i < count; ++i) {
      if (name_of(static_cast<E>(i)) == name) {
        return static_cast<E>(i);
      }
    }
    fail("unknown \"" + std::string(key) + "\" value '" + name + "'");
    return fallback;
  }

  void fail(std::string message) {
    if (status_.ok()) {
      status_ = invalid_argument_error(std::string(command_) + ": " + std::move(message));
    }
  }

  // The first problem, or InvalidArgument naming a member nobody read.
  Status finish() {
    if (status_.ok() && value_->is_object()) {
      for (const auto& [key, member] : value_->members()) {
        if (read_.count(key) == 0) {
          fail("unknown argument \"" + key + "\"");
          break;
        }
      }
    }
    return status_;
  }

 private:
  const JsonValue* value_;
  std::string_view command_;
  std::set<std::string, std::less<>> read_;
  Status status_;
};

JsonValue empty_result() {
  return JsonValue::object();
}

JsonValue id_result(std::uint64_t id) {
  JsonValue out = JsonValue::object();
  out.set("id", JsonValue::unsigned_integer(id));
  return out;
}

template <typename T, typename ToJson>
JsonValue list_json(const std::vector<T>& items, ToJson to_json) {
  JsonValue out = JsonValue::array();
  for (const T& item : items) {
    out.push_back(to_json(item));
  }
  return out;
}

Result<JsonValue> done(const Status& status, JsonValue result = empty_result()) {
  if (!status.ok()) {
    return status;
  }
  return result;
}

Result<ParamSet> param_set(const JsonValue& value, const std::string& where) {
  if (!value.is_object()) {
    return invalid_argument_error(where + " must be an object of parameter values");
  }
  ParamSet params;
  for (const auto& [id, item] : value.members()) {
    Result<ParamValue> parsed = text::param_value_from_json(item);
    if (!parsed.ok()) {
      std::string message = where;
      message += "." + id + ": " + parsed.status().message();
      return invalid_argument_error(std::move(message));
    }
    params.set(id, std::move(parsed).value());
  }
  return params;
}

// ---- Handlers ----

using Handler = Result<JsonValue> (*)(ControlPlane& plane, const Principal& caller, Args& args);

Result<JsonValue> engine_info(ControlPlane& plane, const Principal& caller, Args& args) {
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const EngineInfo info, plane.engine_info(caller));
  JsonValue out = JsonValue::object();
  out.set("apiVersion", JsonValue::string(std::to_string(kApiVersionMajor) + "." +
                                          std::to_string(kApiVersionMinor) + "." +
                                          std::to_string(kApiVersionPatch)));
  out.set("engineId", JsonValue::string(info.engine_id));
  out.set("capabilities", detail::capabilities_json(info.capabilities));
  out.set("domains", list_json(info.domains, detail::domain_metrics_json));
  out.set("topology", detail::topology_json(info.topology));
  out.set("nodeTypes", list_json(info.node_types, detail::node_type_json));
  return out;
}

JsonValue strings_json(const std::vector<std::string>& items) {
  JsonValue out = JsonValue::array();
  for (const std::string& item : items) {
    out.push_back(JsonValue::string(item));
  }
  return out;
}

// The caller's principal and the permissions it holds on at least one resource (clients gate
// their controls; the server still checks each resource), with a gateway identity's groups,
// gateway and grants.
Result<JsonValue> session(ControlPlane& /*plane*/, const Principal& caller, Args& args) {
  FE_RETURN_IF_ERROR(args.finish());
  JsonValue permissions = JsonValue::array();
  for (std::size_t i = 0; i < kPermissionCount; ++i) {
    const auto permission = static_cast<Permission>(i);
    if (principal_holds(caller, permission)) {
      permissions.push_back(JsonValue::string(std::string(permission_name(permission))));
    }
  }
  JsonValue grants = JsonValue::array();
  for (const Grant& grant : caller.grants) {
    JsonValue names = JsonValue::array();
    for (const Permission permission : grant.permissions) {
      names.push_back(JsonValue::string(std::string(permission_name(permission))));
    }
    JsonValue resources = JsonValue::array();
    for (const ResourcePattern& pattern : grant.resources) {
      JsonValue resource = JsonValue::object();
      resource.set("kind", JsonValue::string(std::string(resource_kind_name(pattern.kind))));
      resource.set("name", JsonValue::string(pattern.name));
      resources.push_back(std::move(resource));
    }
    JsonValue item = JsonValue::object();
    item.set("permissions", std::move(names));
    item.set("resources", std::move(resources));
    grants.push_back(std::move(item));
  }
  JsonValue out = JsonValue::object();
  out.set("name", JsonValue::string(caller.name));
  // A gateway identity's grants decide: it has no single role.
  out.set("role", JsonValue::string(caller.grants.empty() ? std::string(role_name(caller.role))
                                                          : std::string("grants")));
  out.set("permissions", std::move(permissions));
  out.set("grants", std::move(grants));
  out.set("groups", strings_json(caller.groups));
  out.set("gateway",
          caller.gateway.empty() ? JsonValue::null() : JsonValue::string(caller.gateway));
  return out;
}

Result<JsonValue> snapshot(ControlPlane& plane, const Principal& caller, Args& args) {
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const Snapshot snapshot, plane.snapshot(caller));
  JsonValue out = JsonValue::object();
  out.set("eventSequence", JsonValue::unsigned_integer(snapshot.event_sequence));
  out.set("deployments", list_json(snapshot.deployments, detail::deployment_json));
  out.set("runs", list_json(snapshot.runs, detail::plan_run_json));
  out.set("recording", detail::recording_json(snapshot.recording));
  return out;
}

Result<EventKindMask> event_kinds(const JsonValue* kinds) {
  if (kinds == nullptr) {
    return kAllEventKinds;
  }
  if (!kinds->is_array()) {
    return invalid_argument_error("\"kinds\" must be an array of event kind names");
  }
  EventKindMask mask = 0;
  for (const JsonValue& item : kinds->items()) {
    bool known = false;
    for (std::size_t i = 0; i < kEventKindCount; ++i) {
      const auto kind = static_cast<EventKind>(i);
      if (item.is_string() && item.as_string() == event_kind_name(kind)) {
        mask |= event_kind_bit(kind);
        known = true;
      }
    }
    if (!known) {
      return invalid_argument_error("unknown event kind " + text::write_json(item, {0}));
    }
  }
  return mask;
}

// Events after "after" (retained history first), waiting up to "timeoutNs" for the first.
Result<JsonValue> events_list(ControlPlane& plane, const Principal& caller, Args& args) {
  SubscribeOptions options;
  options.replay = true;
  const std::uint64_t after = args.u64("after", false, 0);
  options.replay_after = after;
  const std::uint64_t limit =
      std::min<std::uint64_t>(args.u64("limit", false, 100), kMaxEventsPerCall);
  const std::int64_t timeout_ns = args.wait("timeoutNs");
  Result<EventKindMask> kinds = event_kinds(args.member("kinds"));
  FE_RETURN_IF_ERROR(args.finish());
  FE_RETURN_IF_ERROR(kinds.status());
  options.kinds = *kinds;
  options.capacity = kMaxEventsPerCall;
  FE_ASSIGN_OR_RETURN(const std::unique_ptr<EventSubscription> subscription,
                      plane.subscribe(caller, std::move(options)));
  JsonValue events = JsonValue::array();
  std::uint64_t last = after;
  // Events the caller may not see are skipped without ending the wait for the first one it
  // may see; `lastSequence` still moves past them.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeout_ns);
  while (events.size() < limit) {
    const std::int64_t wait =
        events.size() > 0
            ? 0
            : std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            deadline - std::chrono::steady_clock::now())
                                            .count());
    Result<Event> event = subscription->poll(wait);
    if (!event.ok()) {
      break;
    }
    last = std::max(last, event->sequence);
    if (plane.event_visible(caller, *event)) {
      events.push_back(event_to_json(plane, *event));
    }
  }
  JsonValue out = JsonValue::object();
  out.set("events", std::move(events));
  out.set("lastSequence", JsonValue::unsigned_integer(last));
  return out;
}

Result<JsonValue> documents_list(ControlPlane& plane, const Principal& caller, Args& args) {
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const std::vector<DocumentInfo> documents, plane.list_documents(caller));
  return list_json(documents, detail::document_info_json);
}

Result<JsonValue> documents_get(ControlPlane& plane, const Principal& caller, Args& args) {
  const text::DocumentKind kind = args.kind();
  const std::string name = args.string("name", true);
  const std::uint64_t revision = args.revision("revision");
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const std::string json, plane.get_document(caller, kind, name, revision));
  JsonValue out = JsonValue::object();
  out.set("kind", detail::string_json(detail::kind_name(kind)));
  out.set("name", JsonValue::string(name));
  Result<JsonValue> parsed = text::parse_json(json);
  // A draft need not be valid JSON for its document form; return it as text then.
  out.set("document", parsed.ok() ? std::move(parsed).value() : JsonValue::string(json));
  return out;
}

Result<JsonValue> documents_put(ControlPlane& plane, const Principal& caller, Args& args) {
  const text::DocumentKind kind = args.kind();
  const std::string name = args.string("name", true);
  const JsonValue* document = args.member("document");
  FE_RETURN_IF_ERROR(args.finish());
  if (document == nullptr || !(document->is_object() || document->is_string())) {
    return invalid_argument_error("documents.put: \"document\" must be an object or its text");
  }
  const std::string json =
      document->is_string() ? document->as_string() : text::write_json(*document);
  return done(plane.put_draft(caller, kind, name, json));
}

Result<JsonValue> documents_validate(ControlPlane& plane, const Principal& caller, Args& args) {
  const text::DocumentKind kind = args.kind();
  const std::string name = args.string("name", true);
  const std::string profile = args.string("profile", false);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const text::ValidationReport report,
                      plane.validate_draft(caller, kind, name, profile));
  return text::diagnostics_to_json(report);
}

Result<JsonValue> documents_report(ControlPlane& plane, const Principal& caller, Args& args) {
  const text::DocumentKind kind = args.kind();
  const std::string name = args.string("name", true);
  // The draft unless a revision is named (0 = current).
  const std::uint64_t revision =
      args.member("revision") != nullptr ? args.revision("revision") : kDraft;
  const std::string profile = args.string("profile", false);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const text::CompileReport report,
                      plane.compile_report(caller, kind, name, revision, profile));
  return text::report_to_json(report);
}

Result<JsonValue> documents_publish(ControlPlane& plane, const Principal& caller, Args& args) {
  const text::DocumentKind kind = args.kind();
  const std::string name = args.string("name", true);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const std::uint64_t revision, plane.publish(caller, kind, name));
  JsonValue out = JsonValue::object();
  out.set("revision", JsonValue::unsigned_integer(revision));
  return out;
}

Result<JsonValue> documents_rollback(ControlPlane& plane, const Principal& caller, Args& args) {
  const text::DocumentKind kind = args.kind();
  const std::string name = args.string("name", true);
  const std::uint64_t revision = args.u64("revision", true);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.rollback(caller, kind, name, revision));
}

Result<JsonValue> documents_diff(ControlPlane& plane, const Principal& caller, Args& args) {
  const text::DocumentKind kind = args.kind();
  const std::string name = args.string("name", true);
  const std::uint64_t from = args.revision("from");
  const std::uint64_t to = args.revision("to");
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const std::vector<text::DiffEntry> entries,
                      plane.diff(caller, kind, name, from, to));
  return text::diff_to_json(entries);
}

Result<JsonValue> deployments_create(ControlPlane& plane, const Principal& caller, Args& args) {
  DeployRequest request;
  request.graph = args.string("graph", true);
  request.revision = args.u64("revision", false, 0);
  request.profile = args.string("profile", false);
  request.run_config = args.string("runConfig", false);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const std::uint64_t id, plane.deploy(caller, request));
  return id_result(id);
}

Result<JsonValue> deployments_delete(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.undeploy(caller, id));
}

Result<JsonValue> deployments_list(ControlPlane& plane, const Principal& caller, Args& args) {
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const std::vector<DeploymentInfo> deployments, plane.deployments(caller));
  return list_json(deployments, detail::deployment_json);
}

Result<JsonValue> deployments_get(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const DeploymentInfo info, plane.deployment(caller, id));
  return detail::deployment_json(info);
}

Result<JsonValue> deployments_metrics(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const DeploymentMetrics metrics, plane.deployment_metrics(caller, id));
  JsonValue out = JsonValue::object();
  out.set("nodes", list_json(metrics.nodes, detail::node_metrics_json));
  out.set("edges", list_json(metrics.edges, detail::edge_metrics_json));
  return out;
}

Result<JsonValue> deployments_start(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  const RunMode mode = args.enumeration("mode", RunMode::ContinuousStream, 3, run_mode_name);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.start(caller, id, mode));
}

Result<JsonValue> deployments_pause(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.pause(caller, id));
}

Result<JsonValue> deployments_resume(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.resume(caller, id));
}

Result<JsonValue> deployments_drain(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.drain(caller, id));
}

Result<JsonValue> deployments_stop(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  StopRequest request;
  request.mode = args.enumeration("mode", StopMode::Graceful, 3, stop_mode_name);
  request.timeout_ns = args.i64("timeoutNs", 0);
  request.escalate_to = args.enumeration("escalateTo", StopMode::Immediate, 3, stop_mode_name);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.stop(caller, id, request));
}

Result<JsonValue> deployments_cutover(ControlPlane& plane, const Principal& caller, Args& args) {
  CutoverRequest request;
  request.deployment = args.u64("id", true);
  request.revision = args.u64("revision", false, 0);
  request.allow_stop_start = args.boolean("allowStopStart", false);
  request.timeout_ns = args.i64("timeoutNs", kMaxCutoverTimeoutNs);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const CutoverReport report, plane.cutover(caller, request));
  return detail::cutover_report_json(report);
}

// An item to add to a device template: {"key", "params"}.
Result<MembershipItem> membership_item(const JsonValue& value) {
  MembershipItem item;
  for (const auto& [name, member] : value.members()) {
    if (name == "key" && member.is_string()) {
      item.key = member.as_string();
    } else if (name == "params" && member.is_object()) {
      for (const auto& [param, json] : member.members()) {
        Result<ParamValue> parsed = text::param_value_from_json(json);
        if (!parsed.ok()) {
          return invalid_argument_error("deployments.membership: \"add\" item parameter '" + param +
                                        "': " + parsed.status().message());
        }
        item.params.emplace(param, std::move(parsed).value());
      }
    } else {
      return invalid_argument_error(
          "deployments.membership: \"add\" items are {\"key\": "
          "string, \"params\": object}; unexpected \"" +
          name + "\"");
    }
  }
  if (item.key.empty()) {
    return invalid_argument_error(R"(deployments.membership: an "add" item has no "key")");
  }
  return item;
}

Result<JsonValue> deployments_membership(ControlPlane& plane, const Principal& caller, Args& args) {
  MembershipRequest request;
  request.deployment = args.u64("id", true);
  request.instance = args.string("instance", true);
  const std::vector<const JsonValue*> add = args.objects("add");
  request.remove = args.strings("remove");
  request.allow_stop_start = args.boolean("allowStopStart", false);
  request.timeout_ns = args.i64("timeoutNs", kMaxCutoverTimeoutNs);
  FE_RETURN_IF_ERROR(args.finish());
  for (const JsonValue* value : add) {
    FE_ASSIGN_OR_RETURN(MembershipItem item, membership_item(*value));
    request.add.push_back(std::move(item));
  }
  FE_ASSIGN_OR_RETURN(const MembershipReport report, plane.change_membership(caller, request));
  return detail::membership_report_json(report);
}

// An execution domain in its deployment document form ("executionDomains" items).
Result<ExecutionDomainOptions> domain_options(const JsonValue* domain) {
  if (domain == nullptr || !domain->is_object()) {
    return invalid_argument_error("domains.update: \"domain\" must be an object");
  }
  JsonValue document = JsonValue::object();
  document.set("schemaVersion", JsonValue::integer(1));
  document.set("kind", JsonValue::string("flowengine.deployment"));
  JsonValue domains = JsonValue::array();
  domains.push_back(*domain);
  document.set("executionDomains", std::move(domains));
  Result<text::DeploymentDocument> loaded = text::load_deployment(document);
  if (!loaded.ok()) {
    std::string message = loaded.status().message();
    const std::string path = "$.executionDomains[0]";
    for (std::size_t at = message.find(path); at != std::string::npos; at = message.find(path)) {
      message.replace(at, path.size(), "domain");
    }
    return Status(loaded.status().code(), "domains.update: " + message);
  }
  return std::move(loaded->domains.front());
}

Result<JsonValue> domains_update(ControlPlane& plane, const Principal& caller, Args& args) {
  Result<ExecutionDomainOptions> options = domain_options(args.member("domain"));
  const std::int64_t timeout_ns = args.i64("timeoutNs", kMaxCutoverTimeoutNs);
  FE_RETURN_IF_ERROR(args.finish());
  FE_RETURN_IF_ERROR(options.status());
  FE_ASSIGN_OR_RETURN(const DomainUpdateReport report,
                      plane.update_domain(caller, *options, timeout_ns));
  return detail::domain_update_json(report);
}

Result<ConfigTransaction> transaction(Args& args) {
  ConfigTransaction transaction;
  transaction.expected_epoch = args.u64("expectedEpoch", true);
  transaction.boundary =
      args.enumeration("boundary", EffectBoundary::NextFrameBarrier, 6, effect_boundary_name);
  transaction.barrier_name = args.string("barrierName", false);
  transaction.timestamp_ns = args.i64("timestampNs", 0);
  // Bounded like the waits: a Warm drain never holds a request longer (0 = the maximum).
  const std::int64_t warm = args.i64("warmTimeoutNs", 0);
  transaction.warm_timeout_ns = warm <= 0 ? kMaxWaitNs : std::min(warm, kMaxWaitNs);
  const JsonValue* set = args.member("set");
  const JsonValue* reset = args.member("reset");
  FE_RETURN_IF_ERROR(args.finish());
  if (set != nullptr) {
    if (!set->is_object()) {
      return invalid_argument_error("deployments.config: \"set\" must be an object by node ID");
    }
    for (const auto& [node, params] : set->members()) {
      FE_ASSIGN_OR_RETURN(transaction.set[node], param_set(params, "set." + node));
    }
  }
  if (reset != nullptr) {
    if (!reset->is_object()) {
      return invalid_argument_error("deployments.config: \"reset\" must be an object by node ID");
    }
    for (const auto& [node, params] : reset->members()) {
      for (const JsonValue& param : params.items()) {
        transaction.reset[node].push_back(param.as_string());
      }
      if (!params.is_array() || std::any_of(params.items().begin(), params.items().end(),
                                            [](const JsonValue& p) { return !p.is_string(); })) {
        return invalid_argument_error("deployments.config: \"reset." + node +
                                      "\" must be an array of parameter IDs");
      }
    }
  }
  return transaction;
}

Result<JsonValue> deployments_config(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  FE_ASSIGN_OR_RETURN(ConfigTransaction request, transaction(args));
  FE_ASSIGN_OR_RETURN(const ConfigCommit commit,
                      plane.commit_config(caller, id, std::move(request)));
  return detail::config_commit_json(commit);
}

Result<JsonValue> deployments_provenance(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  const std::string node = args.string("node", true);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const std::vector<ParamProvenance> params,
                      plane.config_provenance(caller, id, node));
  return list_json(params, detail::provenance_json);
}

Result<JsonValue> deployments_operation(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  OperationRequest request;
  request.node = args.string("node", true);
  request.operation = args.string("operation", true);
  request.idempotency_key = args.string("idempotencyKey", false);
  const JsonValue* operation_args = args.member("args");
  FE_RETURN_IF_ERROR(args.finish());
  if (operation_args != nullptr) {
    FE_ASSIGN_OR_RETURN(request.args, param_set(*operation_args, "args"));
  }
  FE_ASSIGN_OR_RETURN(const OperationRecord record,
                      plane.invoke_operation(caller, id, std::move(request)));
  return detail::operation_record_json(record);
}

Result<JsonValue> deployments_watch(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  const std::uint64_t operation = args.u64("operation", true);
  const std::int64_t timeout_ns = args.wait("timeoutNs");
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const OperationRecord record,
                      plane.watch_operation(caller, id, operation, timeout_ns));
  return detail::operation_record_json(record);
}

Result<JsonValue> runs_start(ControlPlane& plane, const Principal& caller, Args& args) {
  PlanRunRequest request;
  request.plan = args.string("plan", true);
  request.revision = args.u64("revision", false, 0);
  request.profile = args.string("profile", false);
  // A run config name, or a run config document for this Run only.
  const JsonValue* run_config = args.member("runConfig");
  FE_RETURN_IF_ERROR(args.finish());
  if (run_config != nullptr && run_config->is_object()) {
    FE_ASSIGN_OR_RETURN(request.run_config_document, text::load_run_config(*run_config));
  } else if (run_config != nullptr && run_config->is_string()) {
    request.run_config = run_config->as_string();
  } else if (run_config != nullptr) {
    return invalid_argument_error("runs.start: \"runConfig\" must be a name or a document");
  }
  FE_ASSIGN_OR_RETURN(const std::uint64_t id, plane.start_run(caller, request));
  return id_result(id);
}

Result<JsonValue> runs_cancel(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.cancel_run(caller, id));
}

Result<JsonValue> runs_stop_phase(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  const std::int64_t timeout_ns = args.i64("timeoutNs", 0);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.stop_phase(caller, id, timeout_ns));
}

Result<JsonValue> runs_rerun(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t run = args.u64("run", true);
  const PhaseKind phase =
      args.enumeration("phase", PhaseKind::Finalize, kPhaseCount, phase_kind_name);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const std::uint64_t id, plane.rerun_phase(caller, run, phase));
  return id_result(id);
}

Result<JsonValue> runs_list(ControlPlane& plane, const Principal& caller, Args& args) {
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const std::vector<PlanRunInfo> runs, plane.runs(caller));
  return list_json(runs, detail::plan_run_json);
}

Result<JsonValue> runs_get(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const PlanRunInfo info, plane.run(caller, id));
  return detail::plan_run_json(info);
}

Result<JsonValue> runs_metrics(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const RunPhaseMetrics metrics, plane.run_metrics(caller, id));
  JsonValue out = JsonValue::object();
  const bool live = metrics.phase.has_value();
  out.set("phase", live ? detail::string_json(phase_kind_name(*metrics.phase)) : JsonValue::null());
  out.set("attempt", live ? JsonValue::unsigned_integer(metrics.attempt) : JsonValue::null());
  out.set("graph", live ? JsonValue::string(metrics.graph) : JsonValue::null());
  out.set("graphRevision",
          live ? JsonValue::unsigned_integer(metrics.graph_revision) : JsonValue::null());
  out.set("nodes", list_json(metrics.nodes, detail::node_metrics_json));
  out.set("edges", list_json(metrics.edges, detail::edge_metrics_json));
  return out;
}

Result<JsonValue> runs_wait(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  const std::int64_t timeout_ns = args.wait("timeoutNs");
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const PlanRunResult result, plane.wait_run(caller, id, timeout_ns));
  return detail::plan_run_result_json(result);
}

Result<JsonValue> recording_start(ControlPlane& plane, const Principal& caller, Args& args) {
  RecordingRequest request;
  request.directory = args.string("directory", true);
  request.level = args.string("level", false, "metadata");
  if (const JsonValue* policy = args.member("policy")) {
    request.policy = *policy;
  }
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.start_recording(caller, request));
}

Result<JsonValue> recording_validate(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::string level = args.string("level", false, "metadata");
  const JsonValue* policy = args.member("policy");
  FE_RETURN_IF_ERROR(args.finish());
  return plane.validate_recording_policy(caller, policy != nullptr ? *policy : JsonValue(), level);
}

// An artifact as the Control API shows it: the location relative to the artifact directory,
// never info.uri (an absolute path for file artifacts).
JsonValue artifact_json(const ArtifactListing& listing) {
  const ArtifactInfo& info = listing.info;
  JsonValue out = JsonValue::object();
  out.set("id", JsonValue::unsigned_integer(info.id));
  out.set("name", JsonValue::string(info.name));
  out.set("type", JsonValue::string(info.type));
  out.set("schemaVersion", JsonValue::unsigned_integer(info.schema_version));
  out.set("runId", JsonValue::unsigned_integer(info.run_id));
  out.set("phase", detail::string_json(phase_kind_name(info.phase)));
  out.set("attempt", JsonValue::unsigned_integer(info.attempt));
  out.set("producer", JsonValue::string(info.producer_node));
  out.set("storage", detail::string_json(storage_domain_name(info.storage)));
  out.set("location", JsonValue::string(listing.location));
  out.set("handle", JsonValue::string(listing.handle));
  out.set("size", JsonValue::unsigned_integer(info.size));
  out.set("checksum", JsonValue::unsigned_integer(info.checksum));
  out.set("sha256", JsonValue::string(info.sha256));
  out.set("configEpoch", JsonValue::unsigned_integer(info.config_epoch));
  out.set("committedWallNs", JsonValue::integer(info.committed_wall_ns));
  out.set("state", detail::string_json(artifact_state_name(info.state)));
  out.set("problem", JsonValue::string(info.problem));
  out.set("origin", info.origin.empty() ? JsonValue::null() : JsonValue::string(info.origin));
  out.set("pins", JsonValue::unsigned_integer(listing.pins));
  out.set("retains", JsonValue::unsigned_integer(listing.retains));
  JsonValue recordings = JsonValue::array();
  for (const std::string& recording : listing.recordings) {
    recordings.push_back(JsonValue::string(recording));
  }
  out.set("recordings", std::move(recordings));
  const ArtifactPolicy& policy = info.policy;
  JsonValue policy_json = JsonValue::object();
  policy_json.set("keepForNs", JsonValue::integer(policy.keep_for_ns));
  policy_json.set("keepLast", JsonValue::unsigned_integer(policy.keep_last));
  policy_json.set("shareableAcrossRuns", JsonValue::boolean(policy.shareable_across_runs));
  policy_json.set("remoteReadable", JsonValue::boolean(policy.remote_readable));
  policy_json.set("failureCleanup",
                  detail::string_json(failure_cleanup_name(policy.failure_cleanup)));
  policy_json.set("encryption", JsonValue::string(policy.encryption));
  out.set("policy", std::move(policy_json));
  if (info.freeze.has_value()) {
    JsonValue freeze = JsonValue::object();
    freeze.set("barrierId", JsonValue::unsigned_integer(info.freeze->barrier_id));
    freeze.set("graph", JsonValue::string(info.freeze->graph));
    freeze.set("graphRevision", JsonValue::unsigned_integer(info.freeze->graph_revision));
    freeze.set("configEpoch", JsonValue::unsigned_integer(info.freeze->config_epoch));
    freeze.set("membershipEpoch", JsonValue::unsigned_integer(info.freeze->membership_epoch));
    out.set("freeze", std::move(freeze));
  } else {
    out.set("freeze", JsonValue::null());
  }
  return out;
}

Result<JsonValue> artifacts_list(ControlPlane& plane, const Principal& caller, Args& args) {
  ArtifactQuery query;
  query.name = args.string("name", false);
  query.type = args.string("type", false);
  query.run_id = args.u64("runId", false, 0);
  if (args.member("storage") != nullptr) {
    query.storage = args.enumeration("storage", StorageDomain::Memory, 2, storage_domain_name);
  }
  if (args.member("state") != nullptr) {
    query.state = args.enumeration("state", ArtifactState::Ok, 3, artifact_state_name);
  }
  query.pinned = args.boolean("pinned", false);
  query.after = args.u64("after", false, 0);
  query.limit = static_cast<std::size_t>(
      std::min<std::uint64_t>(args.u64("limit", false, query.limit), kMaxArtifactPage + 1));
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const ArtifactPage page, plane.artifacts(caller, query));
  JsonValue out = JsonValue::object();
  out.set("artifacts", list_json(page.artifacts, artifact_json));
  out.set("next", JsonValue::unsigned_integer(page.next));
  return out;
}

Result<JsonValue> artifacts_get(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const ArtifactListing listing, plane.artifact(caller, id));
  return artifact_json(listing);
}

Result<JsonValue> artifacts_pin(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.pin_artifact(caller, id));
}

Result<JsonValue> artifacts_unpin(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.unpin_artifact(caller, id));
}

Result<JsonValue> artifacts_delete(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.delete_artifact(caller, id));
}

JsonValue download_json(const ArtifactDownload& download) {
  JsonValue out = JsonValue::object();
  out.set("token", JsonValue::string(download.token));
  out.set("path", JsonValue::string(download.path));
  out.set("expiresInNs", JsonValue::integer(download.expires_in_ns));
  out.set("artifact", artifact_json(download.artifact));
  return out;
}

Result<JsonValue> artifacts_download(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  const std::int64_t ttl_ns = args.i64("ttlNs", kDefaultDownloadTtlNs);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const ArtifactDownload download, plane.download_artifact(caller, id, ttl_ns));
  return download_json(download);
}

Result<JsonValue> artifacts_export(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t id = args.u64("id", true);
  const std::int64_t ttl_ns = args.i64("ttlNs", kDefaultDownloadTtlNs);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const ArtifactDownload download, plane.export_artifact(caller, id, ttl_ns));
  return download_json(download);
}

Result<JsonValue> recordings_list(ControlPlane& plane, const Principal& caller, Args& args) {
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const std::vector<RecordingListing> list, plane.recordings(caller));
  return list_json(list, [](const RecordingListing& listing) {
    JsonValue out = JsonValue::object();
    out.set("name", JsonValue::string(listing.name));
    out.set("active", JsonValue::boolean(listing.active));
    out.set("segments", JsonValue::unsigned_integer(listing.segments));
    out.set("bytes", JsonValue::unsigned_integer(listing.bytes));
    return out;
  });
}

Result<JsonValue> recording_timeline(ControlPlane& plane, const Principal& caller, Args& args) {
  TimelineQuery query;
  query.recording = args.string("recording", false);
  query.kinds = args.strings("kinds");
  query.after = args.u64("after", false, 0);
  query.limit = static_cast<std::size_t>(
      std::min<std::uint64_t>(args.u64("limit", false, query.limit), kMaxTimelinePage + 1));
  query.from_time_ns = args.i64("fromTimeNs", query.from_time_ns);
  query.to_time_ns = args.i64("toTimeNs", query.to_time_ns);
  query.buckets = static_cast<std::size_t>(
      std::min<std::uint64_t>(args.u64("buckets", false, 0), kMaxTimelineBuckets + 1));
  FE_RETURN_IF_ERROR(args.finish());
  return plane.recording_timeline(caller, query);
}

// {"graph": name, "revision": n} read into `out`; problems go to `args`.
void revision_ref(Args& args, const JsonValue* value, const std::string& where, RevisionRef& out) {
  if (value == nullptr || !value->is_object()) {
    args.fail("\"" + where + "\" must be an object {graph, revision}");
    return;
  }
  Args nested(*value, where);
  out.graph = nested.string("graph", true);
  out.revision = nested.revision("revision");
  const Status status = nested.finish();
  if (!status.ok()) {
    args.fail(status.message());
  }
}

// The "comparators" array: [{output, kind, absTolerance, ...}]; problems go to `args`.
std::vector<ComparatorSpec> comparator_specs(Args& args) {
  std::vector<ComparatorSpec> specs;
  const std::vector<const JsonValue*> comparators = args.objects("comparators");
  for (std::size_t i = 0; i < comparators.size(); ++i) {
    const std::string where = "comparators[" + std::to_string(i) + "]";
    Args nested(*comparators[i], where);
    ComparatorSpec spec;
    spec.output = nested.string("output", true);
    spec.kind = nested.string("kind", false, spec.kind);
    spec.abs_tolerance = nested.number("absTolerance", 0.0);
    spec.rel_tolerance = nested.number("relTolerance", 0.0);
    spec.element = nested.string("element", false);
    spec.max_chamfer = nested.number("maxChamfer", 0.0);
    spec.max_hausdorff = nested.number("maxHausdorff", 0.0);
    spec.declared_layout = nested.boolean("declaredLayout", false);
    const Status status = nested.finish();
    if (!status.ok()) {
      args.fail(status.message());
    }
    specs.push_back(std::move(spec));
  }
  return specs;
}

Result<JsonValue> replay_compare(ControlPlane& plane, const Principal& caller, Args& args) {
  CompareRequest request;
  request.recording = args.string("recording", false);
  revision_ref(args, args.member("base"), "base", request.base);
  const std::vector<const JsonValue*> candidates = args.objects("candidates");
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    RevisionRef ref;
    revision_ref(args, candidates[i], "candidates[" + std::to_string(i) + "]", ref);
    request.candidates.push_back(std::move(ref));
  }
  request.comparators = comparator_specs(args);
  request.pairing = args.string("pairing", false, request.pairing);
  request.time_mode = args.string("timeMode", false, request.time_mode);
  request.allow_partial_packets = args.boolean("allowPartialPackets", false);
  const std::int64_t timeout = args.i64("timeoutNs", 0);
  request.timeout_ns = timeout == 0 ? kMaxCompareTimeoutNs : timeout;
  const std::uint64_t packets = args.u64("maxComparedPackets", false, 0);
  request.max_compared_packets = packets == 0
                                     ? kMaxComparePackets
                                     : static_cast<std::size_t>(std::min<std::uint64_t>(
                                           packets, std::numeric_limits<std::size_t>::max()));
  const std::uint64_t bytes = args.u64("maxComparedBytes", false, 0);
  request.max_compared_bytes = bytes == 0 ? kMaxCompareBytes : bytes;
  FE_RETURN_IF_ERROR(args.finish());
  return plane.compare_revisions(caller, request);
}

// A count member of at most `limit` (bigger values are passed on as limit + 1, so the
// Control API refuses them).
std::size_t bounded_count(Args& args, std::string_view key, std::size_t fallback,
                          std::size_t limit) {
  return static_cast<std::size_t>(
      std::min<std::uint64_t>(args.u64(key, false, fallback), std::uint64_t{limit} + 1));
}

Result<JsonValue> shadow_start(ControlPlane& plane, const Principal& caller, Args& args) {
  ShadowRequest request;
  request.deployment = args.u64("deployment", true);
  revision_ref(args, args.member("graph"), "graph", request.graph);
  const std::vector<const JsonValue*> injections = args.objects("injections");
  for (std::size_t i = 0; i < injections.size(); ++i) {
    Args nested(*injections[i], "injections[" + std::to_string(i) + "]");
    ShadowInjectionSpec spec;
    spec.from_node = nested.string("fromNode", true);
    spec.from_port = nested.string("fromPort", true);
    spec.node = nested.string("node", false);
    spec.port = nested.string("port", false);
    const Status status = nested.finish();
    if (!status.ok()) {
      args.fail(status.message());
    }
    request.injections.push_back(std::move(spec));
  }
  request.comparators = comparator_specs(args);
  request.pairing = args.string("pairing", false, request.pairing);
  request.queue_packets =
      bounded_count(args, "queuePackets", request.queue_packets, kMaxShadowQueue);
  request.max_pending = bounded_count(args, "maxPending", request.max_pending, kMaxShadowQueue);
  request.max_held_bytes = args.u64("maxHeldBytes", false, request.max_held_bytes);
  request.workers = static_cast<std::uint32_t>(
      bounded_count(args, "workers", request.workers, kMaxShadowWorkers));
  FE_RETURN_IF_ERROR(args.finish());
  return plane.shadow_start(caller, request);
}

Result<JsonValue> shadow_stop(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t deployment = args.u64("deployment", true);
  FE_RETURN_IF_ERROR(args.finish());
  return plane.shadow_stop(caller, deployment);
}

Result<JsonValue> shadow_status(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t deployment = args.u64("deployment", true);
  FE_RETURN_IF_ERROR(args.finish());
  return plane.shadow_status(caller, deployment);
}

Result<JsonValue> recording_stop(ControlPlane& plane, const Principal& caller, Args& args) {
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const RecordingInfo info, plane.stop_recording(caller));
  return detail::recording_json(info);
}

Result<JsonValue> recording_status(ControlPlane& plane, const Principal& caller, Args& args) {
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const RecordingInfo info, plane.recording(caller));
  return detail::recording_json(info);
}

Result<JsonValue> diagnostics_export(ControlPlane& plane, const Principal& caller, Args& args) {
  DiagnosticOptions options;
  options.include_documents = args.boolean("includeDocuments", true);
  options.include_logs = args.boolean("includeLogs", true);
  FE_RETURN_IF_ERROR(args.finish());
  return plane.export_diagnostics(caller, options);
}

// ---- Debugging ----

// {"deployment": id} or {"run": id}.
DebugTarget debug_target(Args& args) {
  DebugTarget target;
  target.deployment = args.u64("deployment", false, 0);
  target.run = args.u64("run", false, 0);
  return target;
}

Result<JsonValue> debug_open(ControlPlane& plane, const Principal& caller, Args& args) {
  const DebugTarget target = debug_target(args);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const DebugSessionInfo info, plane.debug_open(caller, target));
  return detail::debug_session_json(info);
}

Result<JsonValue> debug_close(ControlPlane& plane, const Principal& caller, Args& args) {
  const DebugTarget target = debug_target(args);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.debug_close(caller, target));
}

Result<JsonValue> debug_status(ControlPlane& plane, const Principal& caller, Args& args) {
  const DebugTarget target = debug_target(args);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const DebugSessionInfo info, plane.debug_status(caller, target));
  return detail::debug_session_json(info);
}

Result<JsonValue> debug_break(ControlPlane& plane, const Principal& caller, Args& args) {
  const DebugTarget target = debug_target(args);
  BreakpointSpec spec;
  spec.kind = args.enumeration("kind", BreakpointKind::BeforeActivation, kBreakpointKindCount,
                               breakpoint_kind_name);
  spec.node = args.string("node", false);
  spec.edge = args.string("edge", false);
  spec.packet_id = args.u64("packetId", false, 0);
  if (args.member("phase") != nullptr) {
    spec.phase = args.enumeration("phase", PhaseKind::Main, kPhaseCount, phase_kind_name);
  }
  spec.condition = args.string("condition", false);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const std::uint64_t id, plane.debug_add_breakpoint(caller, target, spec));
  return id_result(id);
}

Result<JsonValue> debug_unbreak(ControlPlane& plane, const Principal& caller, Args& args) {
  const DebugTarget target = debug_target(args);
  const std::uint64_t id = args.u64("id", true);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.debug_remove_breakpoint(caller, target, id));
}

Result<JsonValue> debug_resume(ControlPlane& plane, const Principal& caller, Args& args) {
  const DebugTarget target = debug_target(args);
  const std::uint64_t stop = args.u64("stop", false, 0);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.debug_resume(caller, target, stop));
}

Result<JsonValue> debug_step(ControlPlane& plane, const Principal& caller, Args& args) {
  const DebugTarget target = debug_target(args);
  if (args.member("kind") == nullptr) {
    args.fail("missing \"kind\"");
  }
  const StepKind kind =
      args.enumeration("kind", StepKind::Activation, kStepKindCount, step_kind_name);
  const std::uint64_t stop = args.u64("stop", false, 0);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.debug_step(caller, target, kind, stop));
}

Result<JsonValue> debug_inspect(ControlPlane& plane, const Principal& caller, Args& args) {
  const DebugTarget target = debug_target(args);
  const std::uint64_t stop = args.u64("stop", false, 0);
  const std::string node = args.string("node", false);
  PreviewOptions options;
  options.max_packets = args.u64("maxPackets", false, options.max_packets);
  options.max_bytes = args.u64("maxBytes", false, options.max_bytes);
  options.sample = args.boolean("sample", false);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const Inspection inspection,
                      plane.debug_inspect(caller, target, stop, node, options));
  return detail::redact_json(plane, detail::inspection_json(inspection));
}

Result<JsonValue> debug_wait(ControlPlane& plane, const Principal& caller, Args& args) {
  const DebugTarget target = debug_target(args);
  const std::int64_t timeout_ns = std::min(args.wait("timeoutNs"), kMaxDebugWaitNs);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const std::optional<DebugStop> stop,
                      plane.debug_wait(caller, target, timeout_ns));
  JsonValue out = JsonValue::object();
  out.set("stop", stop.has_value() ? detail::debug_stop_json(*stop) : JsonValue::null());
  return out;
}

// debug.inject, debug.replace, debug.drop, debug.duplicate.
Result<JsonValue> debug_intervention(ControlPlane& plane, const Principal& caller, Args& args,
                                     InterventionKind kind) {
  const DebugTarget target = debug_target(args);
  InterventionRequest request;
  request.kind = kind;
  request.stop = args.u64("stop", false, 0);
  if (kind == InterventionKind::Inject) {
    request.edge = args.string("edge", true);
  }
  if (kind == InterventionKind::Inject || kind == InterventionKind::Replace) {
    const JsonValue* packet = args.member("packet");
    if (packet == nullptr) {
      args.fail("missing \"packet\"");
    } else {
      Result<Packet> parsed = detail::packet_from_json(*packet);
      if (!parsed.ok()) {
        args.fail(parsed.status().message());
      } else {
        request.packet = std::move(parsed).value();
      }
    }
  }
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.debug_intervene(caller, target, request));
}

Result<JsonValue> debug_inject(ControlPlane& plane, const Principal& caller, Args& args) {
  return debug_intervention(plane, caller, args, InterventionKind::Inject);
}

Result<JsonValue> debug_replace(ControlPlane& plane, const Principal& caller, Args& args) {
  return debug_intervention(plane, caller, args, InterventionKind::Replace);
}

Result<JsonValue> debug_drop(ControlPlane& plane, const Principal& caller, Args& args) {
  return debug_intervention(plane, caller, args, InterventionKind::Drop);
}

Result<JsonValue> debug_duplicate(ControlPlane& plane, const Principal& caller, Args& args) {
  return debug_intervention(plane, caller, args, InterventionKind::Duplicate);
}

Result<JsonValue> debug_repro(ControlPlane& plane, const Principal& caller, Args& args) {
  ReproBundleRequest request;
  request.recording = args.string("recording", false);
  request.directory = args.string("directory", true);
  request.graph = args.string("graph", false);
  request.revision = args.u64("revision", false, 0);
  request.profile = args.string("profile", false);
  request.run_config = args.string("runConfig", false);
  ReproRequest& repro = request.repro;
  repro.packet_id = args.u64("packetId", false, 0);
  if (args.member("sequence") != nullptr) {
    repro.sequence = args.u64("sequence", false, 0);
  }
  repro.node = args.string("node", false);
  repro.history = args.u64("history", false, repro.history);
  repro.lookahead = args.u64("lookahead", false, repro.lookahead);
  repro.allow_partial_packets = args.boolean("allowPartialPackets", false);
  if (args.member("expectCode") != nullptr) {
    const StatusCode code =
        args.enumeration("expectCode", StatusCode::Ok, kStatusCodes, status_code_name);
    repro.expected = Status(code, args.string("expectMessage", false));
  }
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const ReproBundleInfo info, plane.debug_repro(caller, request));
  return detail::redact_json(plane, detail::repro_bundle_json(info));
}

Result<JsonValue> tokens_list(ControlPlane& plane, const Principal& caller, Args& args) {
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const std::vector<TokenInfo> tokens, plane.tokens(caller));
  return list_json(tokens, [](const TokenInfo& token) {
    JsonValue out = JsonValue::object();
    out.set("name", JsonValue::string(token.name));
    out.set("role", detail::string_json(role_name(token.role)));
    return out;
  });
}

Result<JsonValue> tokens_create(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::string name = args.string("name", true);
  const std::string role_text = args.string("role", true);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const Role role, parse_role(role_text));
  FE_ASSIGN_OR_RETURN(std::string token, plane.create_token(caller, name, role));
  JsonValue out = JsonValue::object();
  out.set("name", JsonValue::string(name));
  out.set("role", detail::string_json(role_name(role)));
  out.set("token", JsonValue::string(std::move(token)));
  return out;
}

Result<JsonValue> tokens_revoke(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::string name = args.string("name", true);
  FE_RETURN_IF_ERROR(args.finish());
  return done(plane.revoke_token(caller, name));
}

Result<JsonValue> audit_list(ControlPlane& plane, const Principal& caller, Args& args) {
  const std::uint64_t after = args.u64("after", false, 0);
  const std::uint64_t limit =
      std::min<std::uint64_t>(args.u64("limit", false, 100), kMaxEventsPerCall);
  FE_RETURN_IF_ERROR(args.finish());
  FE_ASSIGN_OR_RETURN(const std::vector<AuditRecord> records,
                      plane.audit(caller, after, static_cast<std::size_t>(limit)));
  return list_json(records, audit_record_to_json);
}

struct Command {
  CommandInfo info;
  Handler handler = nullptr;
};

const std::vector<Command>& command_table() {
  using P = Permission;
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): built once, read-only.
  static const std::vector<Command> kCommands = {
      {{"engine.info", P::Read, "API version, capabilities, domains, CPU topology, node types"},
       engine_info},
      {{"session", P::Read, "the caller's name, role and permissions"}, session},
      {{"snapshot", P::Read, "deployments, runs and recording with the event sequence"}, snapshot},
      {{"events.list", P::Read, "events after a sequence (long poll)"}, events_list},
      {{"documents.list", P::Read, "documents with their revisions"}, documents_list},
      {{"documents.get", P::Read, "a revision or the draft of a document"}, documents_get},
      {{"documents.put", P::Publish, "saves a draft"}, documents_put},
      {{"documents.validate", P::Read, "static validation of a draft"}, documents_validate},
      {{"documents.report", P::Read, "compile report of a revision or the draft (boundaries)"},
       documents_report},
      {{"documents.publish", P::Publish, "publishes the draft as the next revision"},
       documents_publish},
      {{"documents.rollback", P::Publish, "makes an earlier revision current"}, documents_rollback},
      {{"documents.diff", P::Read, "semantic diff of two revisions"}, documents_diff},
      {{"deployments.create", P::Publish, "instantiates a published graph"}, deployments_create},
      {{"deployments.delete", P::Publish, "stops and removes a deployment"}, deployments_delete},
      {{"deployments.list", P::Read, "every deployment"}, deployments_list},
      {{"deployments.get", P::Read, "one deployment"}, deployments_get},
      {{"deployments.metrics", P::Read, "node and edge metrics"}, deployments_metrics},
      {{"deployments.start", P::Operate, "starts a run"}, deployments_start},
      {{"deployments.pause", P::Operate, "pauses the run"}, deployments_pause},
      {{"deployments.resume", P::Operate, "resumes the run"}, deployments_resume},
      {{"deployments.drain", P::Operate, "drains the run"}, deployments_drain},
      {{"deployments.stop", P::Operate, "stops the run"}, deployments_stop},
      {{"deployments.config", P::Configure, "commits a runtime config transaction"},
       deployments_config},
      {{"deployments.provenance", P::Read, "parameter values and their layers"},
       deployments_provenance},
      {{"deployments.operation", P::Operate, "invokes an Operation"}, deployments_operation},
      {{"deployments.watchOperation", P::Read, "waits for an Operation's result"},
       deployments_watch},
      {{"deployments.cutover", P::Publish,
        "switches the run to another revision of its graph (state carried over)"},
       deployments_cutover},
      {{"deployments.membership", P::Publish,
        "adds and removes items of a device template and cuts the run over (next Membership "
        "Epoch)"},
       deployments_membership},
      {{"domains.update", P::Configure, "changes a domain's workers, CPU placement and QoS"},
       domains_update},
      {{"runs.start", P::Operate, "starts a Run of a published Run Plan"}, runs_start},
      {{"runs.cancel", P::Operate, "cancels a Run"}, runs_cancel},
      {{"runs.stopPhase", P::Operate, "ends the current phase gracefully"}, runs_stop_phase},
      {{"runs.rerun", P::Operate,
        "starts a Run that reruns only Finalize or Cleanup of a finished Run"},
       runs_rerun},
      {{"runs.list", P::Read, "every kept Run"}, runs_list},
      {{"runs.get", P::Read, "one Run"}, runs_get},
      {{"runs.metrics", P::Read, "node and edge metrics of a Run's current phase"}, runs_metrics},
      {{"runs.wait", P::Read, "waits for a Run's result"}, runs_wait},
      {{"artifacts.list", P::Read, "artifacts of the catalog, filtered, page by page"},
       artifacts_list},
      {{"artifacts.get", P::Read, "one artifact"}, artifacts_get},
      {{"artifacts.pin", P::Operate, "adds a user reference (kept across restarts)"},
       artifacts_pin},
      {{"artifacts.unpin", P::Operate, "removes a user reference"}, artifacts_unpin},
      {{"artifacts.delete", P::Operate, "removes an unreferenced artifact and its file"},
       artifacts_delete},
      {{"artifacts.download", P::Debug,
        "a single-use token to fetch the content from GET /v1/artifacts/download/<token>"},
       artifacts_download},
      {{"artifacts.export", P::Debug,
        "as artifacts.download, for another engine: remoteReadable and shareable artifacts "
        "only, leased until the token expires"},
       artifacts_export},
      {{"recording.start", P::Record, "starts recording new instances and Runs"}, recording_start},
      {{"recording.stop", P::Record, "stops the recording"}, recording_stop},
      {{"recording.status", P::Read, "the active or last recording"}, recording_status},
      {{"recording.validate", P::Read, "checks a recording policy, returns its canonical form"},
       recording_validate},
      {{"recordings.list", P::Read, "the recordings under the recording root"}, recordings_list},
      {{"recording.timeline", P::Read, "a page of a recording's timeline, with an overview"},
       recording_timeline},
      {{"replay.compare", P::Record,
        "replays a recording into graph revisions and compares their outputs"},
       replay_compare},
      {{"shadow.start", P::Debug,
        "runs a published graph revision beside a deployment, outputs compared online"},
       shadow_start},
      {{"shadow.stop", P::Debug, "stops the shadow run and returns its final report"}, shadow_stop},
      {{"shadow.status", P::Read, "the shadow run's drops, pairs and differences"}, shadow_status},
      {{"diagnostics.export", P::Debug, "the redacted diagnostic bundle"}, diagnostics_export},
      {{"debug.open", P::Debug, "opens the debug session of a deployment or Run"}, debug_open},
      {{"debug.close", P::Debug, "closes it: breakpoints removed, stops resumed"}, debug_close},
      {{"debug.status", P::Read, "the debug session's breakpoints, stops and taint"}, debug_status},
      {{"debug.break", P::Debug, "adds a breakpoint"}, debug_break},
      {{"debug.unbreak", P::Debug, "removes a breakpoint"}, debug_unbreak},
      {{"debug.resume", P::Debug, "resumes a stop (or every stop)"}, debug_resume},
      {{"debug.step", P::Debug, "steps from a stop (Packet, Bundle, Activation, Phase)"},
       debug_step},
      {{"debug.inspect", P::Debug, "header, metadata, matcher candidates and payload previews"},
       debug_inspect},
      {{"debug.wait", P::Debug, "waits for a debug stop (long poll)"}, debug_wait},
      {{"debug.inject", P::Debug, "injects a packet into an input edge of a held node"},
       debug_inject},
      {{"debug.replace", P::Debug, "replaces the metadata and payloads of a held packet"},
       debug_replace},
      {{"debug.drop", P::Debug, "drops a held packet from its edge"}, debug_drop},
      {{"debug.duplicate", P::Debug, "queues a copy of a held packet behind it"}, debug_duplicate},
      {{"debug.repro", P::Record, "writes a minimal repro bundle of a recorded packet"},
       debug_repro},
      {{"tokens.list", P::Admin, "token names and roles"}, tokens_list},
      {{"tokens.create", P::Admin, "creates a token"}, tokens_create},
      {{"tokens.revoke", P::Admin, "revokes a token"}, tokens_revoke},
      {{"audit.list", P::Admin, "audit records after a sequence"}, audit_list},
  };
  return kCommands;
}

const Command* find(std::string_view name) {
  const std::vector<Command>& table = command_table();
  const auto it = std::find_if(table.begin(), table.end(), [name](const Command& command) {
    return command.info.name == name;
  });
  return it != table.end() ? &*it : nullptr;
}

}  // namespace

const std::vector<CommandInfo>& commands() {
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): built once, read-only.
  static const std::vector<CommandInfo> kInfos = [] {
    std::vector<CommandInfo> infos;
    for (const Command& command : command_table()) {
      infos.push_back(command.info);
    }
    return infos;
  }();
  return kInfos;
}

const CommandInfo* find_command(std::string_view name) {
  const Command* command = find(name);
  return command != nullptr ? &command->info : nullptr;
}

Result<JsonValue> dispatch(ControlPlane& plane, const Principal& caller, std::string_view command,
                           const JsonValue& args) {
  const Command* found = find(command);
  if (found == nullptr) {
    return not_found_error("unknown command '" + std::string(command) + "'");
  }
  FE_RETURN_IF_ERROR(plane.authorize(caller, found->info.permission, found->info.name));
  Args reader(args, found->info.name);
  return found->handler(plane, caller, reader);
}

JsonValue status_to_json(const Status& status) {
  JsonValue out = JsonValue::object();
  out.set("code", detail::string_json(status_code_name(status.code())));
  out.set("message", JsonValue::string(status.message()));
  return out;
}

namespace {

JsonValue run_event_json(const RunEvent& event) {
  JsonValue out = JsonValue::object();
  out.set("kind", detail::string_json(run_event_kind_name(event.kind)));
  out.set("phase", event.phase.has_value() ? detail::string_json(phase_kind_name(*event.phase))
                                           : JsonValue::null());
  out.set("state", detail::string_json(phase_state_name(event.state)));
  out.set("attempt", JsonValue::unsigned_integer(event.attempt));
  out.set("trigger", JsonValue::string(event.trigger));
  out.set("error", status_to_json(event.error));
  out.set("detail", JsonValue::string(event.detail));
  return out;
}

}  // namespace

namespace {

// The event as published; event_to_json() redacts it.
JsonValue event_json(const Event& event) {
  JsonValue out = JsonValue::object();
  out.set("sequence", JsonValue::unsigned_integer(event.sequence));
  out.set("kind", detail::string_json(event_kind_name(event.kind)));
  out.set("severity", detail::string_json(log_level_name(event.severity)));
  out.set("timeNs", JsonValue::integer(event.time_ns));
  out.set("wallTimeNs", JsonValue::integer(event.wall_time_ns));
  out.set("runId", JsonValue::unsigned_integer(event.run_id));
  out.set("planRunId", JsonValue::unsigned_integer(event.plan_run_id));
  out.set("phase", event.phase.has_value() ? detail::string_json(phase_kind_name(*event.phase))
                                           : JsonValue::null());
  out.set("graph", JsonValue::string(event.graph));
  out.set("node", JsonValue::string(event.node));
  out.set("domain", JsonValue::string(event.domain));
  out.set("configEpoch", JsonValue::unsigned_integer(event.config_epoch));
  out.set("component", JsonValue::string(event.component));
  out.set("message", JsonValue::string(event.message));
  out.set("error", status_to_json(event.error));
  if (event.kind == EventKind::RunStateChanged) {
    out.set("runState", detail::string_json(run_state_name(event.run_state)));
    out.set("runMode", detail::string_json(run_mode_name(event.run_mode)));
  }
  if (event.run_event.has_value()) {
    out.set("runEvent", run_event_json(*event.run_event));
  }
  if (event.config.has_value()) {
    out.set("config", detail::config_commit_json(*event.config));
  }
  if (event.operation.has_value()) {
    out.set("operation", detail::operation_record_json(*event.operation));
  }
  if (event.checkpoint.has_value()) {
    JsonValue checkpoint = JsonValue::object();
    checkpoint.set("id", JsonValue::unsigned_integer(event.checkpoint->id));
    checkpoint.set("name", JsonValue::string(event.checkpoint->name));
    checkpoint.set("location", JsonValue::string(event.checkpoint->location));
    out.set("checkpoint", std::move(checkpoint));
  }
  if (event.debug.has_value()) {
    out.set("debug", detail::debug_event_json(*event.debug));
  }
  if (event.warmup.has_value()) {
    out.set("warmup", detail::warmup_json(*event.warmup));
  }
  if (event.kind == EventKind::Gap) {
    out.set("dropped", JsonValue::unsigned_integer(event.dropped));
  }
  return out;
}

}  // namespace

JsonValue event_to_json(const ControlPlane& plane, const Event& event) {
  return detail::redact_json(plane, event_json(event));
}

}  // namespace fe::control
