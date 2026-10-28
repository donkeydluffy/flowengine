// Membership changes of deployments (FR-GRAPH-009): items join and leave a device template of
// the deployment's graph, which is expanded again and cut over to with the next Membership
// Epoch (flowengine/control/control.h MembershipRequest; docs/membership.md).
#include <algorithm>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/control/control.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#include "control/control_core.h"

namespace fe::control {

namespace {

using detail::Deployment;
using text::JsonValue;

std::string keys_text(const std::vector<std::string>& keys) {
  std::string text;
  for (const std::string& key : keys) {
    text += text.empty() ? "" : ",";
    text += key;
  }
  return text.empty() ? "-" : text;
}

std::vector<std::string> added_keys(const MembershipRequest& request) {
  std::vector<std::string> keys;
  keys.reserve(request.add.size());
  for (const MembershipItem& item : request.add) {
    keys.push_back(item.key);
  }
  return keys;
}

Status check_request(const MembershipRequest& request) {
  if (!detail::valid_cutover_timeout(request.timeout_ns)) {
    return invalid_argument_error("membership: the timeout must be in 1.." +
                                  std::to_string(kMaxCutoverTimeoutNs) + " ns");
  }
  if (request.instance.empty()) {
    return invalid_argument_error("membership: name the device template (\"instance\")");
  }
  if (request.add.empty() && request.remove.empty()) {
    return invalid_argument_error("membership: no item to add or remove");
  }
  std::set<std::string> seen;
  std::vector<std::string> keys = added_keys(request);
  keys.insert(keys.end(), request.remove.begin(), request.remove.end());
  for (const std::string& key : keys) {
    if (key.empty()) {
      return invalid_argument_error("membership: an item key is empty");
    }
    if (!seen.insert(key).second) {
      return invalid_argument_error("membership: item '" + key +
                                    "' is named twice (added and removed, or twice in a list)");
    }
  }
  return {};
}

// The template `instance` with the items of `request` removed and added; NotFound for a
// removed key it does not have, AlreadyExists for an added key it has.
Result<JsonValue> edit_items(const JsonValue& instance, const MembershipRequest& request) {
  const JsonValue* items = instance.find("items");
  if (items == nullptr || !items->is_array()) {
    return invalid_argument_error("instance '" + request.instance +
                                  "' is not a device template (it has no \"items\")");
  }
  const std::vector<std::string> adding = added_keys(request);
  std::set<std::string> removed;
  JsonValue::Array kept;
  for (const JsonValue& item : items->items()) {
    const JsonValue* key = item.find("key");
    const std::string name = key != nullptr && key->is_string() ? key->as_string() : std::string();
    if (std::find(request.remove.begin(), request.remove.end(), name) != request.remove.end()) {
      removed.insert(name);
      continue;
    }
    if (std::find(adding.begin(), adding.end(), name) != adding.end()) {
      return Status(StatusCode::AlreadyExists,
                    "template '" + request.instance + "' already has item '" + name + "'");
    }
    kept.push_back(item);
  }
  for (const std::string& key : request.remove) {
    if (removed.count(key) == 0) {
      return not_found_error("template '" + request.instance + "' has no item '" + key + "'");
    }
  }
  for (const MembershipItem& add : request.add) {
    JsonValue item = JsonValue::object();
    item.set("key", JsonValue::string(add.key));
    if (!add.params.empty()) {
      JsonValue params = JsonValue::object();
      for (const auto& [name, value] : add.params) {
        params.set(name, text::param_value_to_json(value));
      }
      item.set("params", std::move(params));
    }
    kept.push_back(std::move(item));
  }
  JsonValue out = instance;
  out.set("items", JsonValue::array(std::move(kept)));
  return out;
}

// The graph document `json` with the template's items edited.
Result<std::string> edit_document(const std::string& json, const MembershipRequest& request) {
  FE_ASSIGN_OR_RETURN(JsonValue document, text::parse_json(json));
  const JsonValue* instances = document.find("instances");
  JsonValue::Array edited;
  bool found = false;
  if (instances != nullptr && instances->is_array()) {
    for (const JsonValue& instance : instances->items()) {
      const JsonValue* id = instance.find("id");
      if (id == nullptr || !id->is_string() || id->as_string() != request.instance) {
        edited.push_back(instance);
        continue;
      }
      found = true;
      FE_ASSIGN_OR_RETURN(JsonValue changed, edit_items(instance, request));
      edited.push_back(std::move(changed));
    }
  }
  if (!found) {
    return not_found_error("the graph has no instance '" + request.instance + "'");
  }
  document.set("instances", JsonValue::array(std::move(edited)));
  return text::write_json(document);
}

// The flat node IDs of items `keys` of template `instance`.
std::vector<std::string> item_nodes(const text::GraphExpansion& expansion,
                                    const std::string& instance,
                                    const std::vector<std::string>& keys) {
  std::vector<std::string> nodes;
  for (const text::InstanceExpansion& item : expansion.instances) {
    if (item.instance == instance && std::find(keys.begin(), keys.end(), item.item) != keys.end()) {
      nodes.insert(nodes.end(), item.nodes.begin(), item.nodes.end());
    }
  }
  return nodes;
}

// What a membership change cuts over to (besides the graph).
struct MembershipPlan {
  std::string canonical;
  MembershipChange change;
  detail::CutoverDocuments documents;
};

}  // namespace

namespace detail {

namespace {

// The edited revision of the deployment's graph (running `revision`, which must be current).
Result<GraphRevision> plan_membership(ControlCore& core, const Deployment& deployment,
                                      std::uint64_t revision, const MembershipRequest& request,
                                      MembershipPlan& plan) {
  std::uint64_t current = 0;
  FE_RETURN_IF_ERROR(
      core.repository_.get(text::DocumentKind::Graph, deployment.graph, 0, &current).status());
  if (current != revision) {
    return failed_precondition_error(
        "deployment " + std::to_string(deployment.id) + " runs revision " +
        std::to_string(revision) + " of graph '" + deployment.graph +
        "', not its current revision " + std::to_string(current) +
        " (a membership change edits the revision the deployment runs and publishes the "
        "next one: cut the deployment over to the current revision first)");
  }
  FE_ASSIGN_OR_RETURN(const std::string json,
                      core.repository_.get(text::DocumentKind::Graph, deployment.graph, revision));
  FE_ASSIGN_OR_RETURN(const std::string edited, edit_document(json, request));
  FE_ASSIGN_OR_RETURN(plan.canonical, core.canonical(text::DocumentKind::Graph, edited));
  const text::LoadOptions options = core.load_options();
  FE_ASSIGN_OR_RETURN(const text::GraphExpansion before, text::expand_graph(json, options));
  FE_ASSIGN_OR_RETURN(const text::GraphExpansion after,
                      text::expand_graph(plan.canonical, options));
  plan.change.left = item_nodes(before, request.instance, request.remove);
  plan.change.joined = item_nodes(after, request.instance, added_keys(request));
  return text::load_graph(plan.canonical, options);
}

}  // namespace

Result<MembershipReport> ControlCore::change_membership(const ControlPlane& plane,
                                                        const Principal& caller,
                                                        std::string_view action,
                                                        const MembershipRequest& request) {
  const std::string target = "deployment " + std::to_string(request.deployment);
  std::string detail = "instance " + request.instance + "; add " + keys_text(added_keys(request)) +
                       "; remove " + keys_text(request.remove);
  detail += request.allow_stop_start ? "; stop/start allowed" : "";
  const auto fail = [&](const Status& status) {
    return audit(caller, AuditClass::Publish, action, target, status, detail);
  };
  const Status checked = check_request(request);
  if (!checked.ok()) {
    return fail(checked);
  }
  Result<std::shared_ptr<Deployment>> found =
      deployment_for(caller, Permission::Publish, action, request.deployment);
  if (!found.ok()) {
    return fail(found.status());
  }
  Deployment& deployment = **found;
  // It reads and publishes a revision of the deployment's graph as well.
  Status publishable =
      check_document(caller, Permission::Read, action, text::DocumentKind::Graph, deployment.graph);
  if (publishable.ok()) {
    publishable = check_document(caller, Permission::Publish, action, text::DocumentKind::Graph,
                                 deployment.graph);
  }
  if (!publishable.ok()) {
    return fail(publishable);
  }
  // Claimed first: a concurrent change of the same deployment cannot edit the same revision.
  std::uint64_t revision = 0;
  Result<std::shared_ptr<GraphInstance>> from = claim_cutover(deployment, revision);
  if (!from.ok()) {
    return fail(from.status());
  }
  MembershipPlan plan;
  Result<GraphRevision> graph = plan_membership(*this, deployment, revision, request, plan);
  Status planned = graph.status();
  if (planned.ok()) {
    planned = check_subgraphs(caller, action, *graph);
  }
  if (planned.ok()) {
    planned = load_cutover_documents(caller, action, deployment, plan.documents, detail);
  }
  if (!planned.ok()) {
    release_cutover(deployment);
    return fail(planned);
  }
  MembershipReport report;
  report.instance = request.instance;
  report.added = added_keys(request);
  report.removed = request.remove;
  report.from_revision = revision;
  report.previous_membership_epoch = (*from)->membership_epoch();
  CutoverRequest cutover;
  cutover.deployment = request.deployment;
  cutover.allow_stop_start = request.allow_stop_start;
  cutover.timeout_ns = request.timeout_ns;
  CutoverOptions options = cutover_options(deployment, **from, plan.documents, cutover);
  options.instance.membership_epoch = report.previous_membership_epoch + 1;
  options.instance.membership_change = std::move(plan.change);
  // Repository revisions (the new one is published once the deployment runs it).
  options.from_revision = revision;
  options.to_revision = 0;
  CutoverResult result = engine_->cutover(**from, *graph, std::move(options));
  // Published only once the deployment runs it; current unless another revision was made
  // current meanwhile (that one stays current).
  Status status = result.status;
  std::string unchanged_current;
  if (status.ok()) {
    std::uint64_t current = 0;
    Result<std::uint64_t> published =
        repository_.add_revision(text::DocumentKind::Graph, deployment.graph, plan.canonical,
                                 caller.name, revision, current);
    if (published.ok()) {
      report.revision = *published;
      if (current != *published) {
        unchanged_current = "; revision " + std::to_string(*published) +
                            " not made current: revision " + std::to_string(current) +
                            " was made current during the change";
      }
    } else {
      status = Status(published.status().code(),
                      "the deployment was cut over, but its new revision could not be "
                      "published (the deployment's revision is unknown: cut it over to a "
                      "published revision): " +
                          published.status().message());
    }
  }
  result.report.to_revision = report.revision;
  detail += "; Membership Epoch " + std::to_string(report.previous_membership_epoch) +
            (result.status.ok() ? " -> " + std::to_string(result.report.membership_epoch)
                                : std::string(" (unchanged)")) +
            "; " + finish_cutover(plane, deployment, result, report.revision) + unchanged_current;
  from->reset();
  (void)audit(caller, AuditClass::Publish, action, target, status, detail);
  if (!status.ok()) {
    return status;
  }
  report.membership_epoch = result.report.membership_epoch;
  report.cutover = std::move(result.report);
  return report;
}

}  // namespace detail

Result<MembershipReport> ControlPlane::change_membership(const Principal& caller,
                                                         const MembershipRequest& request) {
  constexpr std::string_view kAction = "deployments.membership";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Publish, kAction));
  return core_->change_membership(*this, caller, kAction, request);
}

}  // namespace fe::control
