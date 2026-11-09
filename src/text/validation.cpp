#include "flowengine/text/validation.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/device_backend.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#include "internal/endpoint.h"
#include "text/codec.h"
#include "text/model.h"
#include "text/tables.h"
#include "text/validate_internal.h"

namespace fe::text {
namespace {

using detail::Decoder;
using detail::GraphSpec;
using detail::member_path;
using detail::NodeSpec;
using detail::PlanSpec;

constexpr std::string_view kDeploymentDocument = "deployment";
constexpr std::string_view kRunConfigDocument = "run-config";

std::string check_code(GraphCheck check) {
  switch (check) {
    case GraphCheck::GraphName:
      return "graph.name";
    case GraphCheck::NodeId:
      return "graph.node-id";
    case GraphCheck::NodeType:
      return "graph.node-type";
    case GraphCheck::Params:
      return "graph.params";
    case GraphCheck::NodeOptions:
      return "graph.node-options";
    case GraphCheck::InputGroup:
      return "graph.input-group";
    case GraphCheck::MatcherBudget:
      return "graph.matcher-budget";
    case GraphCheck::PortRef:
      return "graph.port-ref";
    case GraphCheck::PortType:
      return "graph.port-type";
    case GraphCheck::Duplicate:
      return "graph.duplicate";
    case GraphCheck::EdgeOptions:
      return "graph.edge-options";
    case GraphCheck::FanIn:
      return "graph.fan-in";
    case GraphCheck::RequiredInput:
      return "graph.required-input";
    case GraphCheck::Cycle:
      return "graph.cycle";
  }
  return "graph.invalid";
}

// One contributor to a budgeted resource; `amount` 0 = no limit.
struct Request {
  std::string who;
  std::uint64_t amount = 0;
};

// A budgeted resource and what is requested of it.
struct BudgetedResource {
  std::uint64_t budget = 0;
  const char* key = "";
  const char* name = "";
  const char* unit = "";
  // Where a contributor sets its limit.
  const char* limit = "";
  std::vector<Request> requests;
};

// The plugin hosts of `registry`, each once however many node types it serves.
std::map<std::string, NodeOrigin> plugin_hosts(const NodeRegistry& registry) {
  std::map<std::string, NodeOrigin> hosts;
  for (const std::string& type : registry.type_ids()) {
    const Result<NodeOrigin> origin = registry.origin(type);
    if (origin.ok() && origin->hosting == NodeHosting::ProcessHost) {
      hosts.emplace(origin->location, *origin);
    }
  }
  return hosts;
}

std::vector<Request> host_requests(const std::map<std::string, NodeOrigin>& hosts,
                                   std::uint64_t NodeOrigin::* limit) {
  std::vector<Request> requests;
  requests.reserve(hosts.size());
  for (const auto& [library, origin] : hosts) {
    requests.push_back({"plugin host for '" + library + "'", origin.*limit});
  }
  return requests;
}

// budget.resource-unbounded when a contributor has no limit, else budget.resource-exceeded
// when the sum is above the budget.
void check_resource(const BudgetedResource& resource, std::string_view document,
                    std::vector<Diagnostic>& out) {
  if (resource.budget == 0 || resource.requests.empty()) {
    return;
  }
  const std::string path = member_path("$.resourceBudget", resource.key);
  std::string head = resource.name;
  head.append(" budget of ").append(std::to_string(resource.budget)).append(resource.unit);
  head += ": ";
  std::string unbounded;
  std::string listed;
  std::uint64_t total = 0;
  for (const Request& request : resource.requests) {
    if (request.amount == 0) {
      unbounded.append(unbounded.empty() ? "" : ", ").append(request.who);
    }
    listed.append(listed.empty() ? "" : ", ").append(request.who).append(" ");
    listed.append(std::to_string(request.amount)).append(resource.unit);
    total = request.amount > UINT64_MAX - total ? UINT64_MAX : total + request.amount;
  }
  if (!unbounded.empty()) {
    out.push_back({Severity::Error, "budget.resource-unbounded", std::string(document), path,
                   head + unbounded + " set(s) no " + resource.name + " limit (" + resource.limit +
                       "), so the request cannot be counted"});
  } else if (total > resource.budget) {
    out.push_back({Severity::Error, "budget.resource-exceeded", std::string(document), path,
                   head + "the plugin hosts and remote peers request " + std::to_string(total) +
                       resource.unit + " together: " + listed});
  }
}

std::vector<Diagnostic> budget_issues(const DeploymentDocument& deployment,
                                      const NodeRegistry& registry, std::string_view document) {
  std::vector<Diagnostic> out;
  const ResourceBudget& budget = deployment.budget;
  if (budget.memory_bytes == 0 && budget.cpu_millicores == 0 && budget.processes == 0 &&
      budget.bandwidth_bytes_per_s == 0) {
    return out;
  }
  const std::map<std::string, NodeOrigin> hosts = plugin_hosts(registry);
  std::vector<Request> peers;
  peers.reserve(deployment.remote_peers.size());
  for (const RemotePeerSpec& peer : deployment.remote_peers) {
    peers.push_back({"remote peer '" + peer.endpoint + "'", peer.max_bandwidth_bytes_per_s});
  }
  const std::array<BudgetedResource, 4> resources{{
      {budget.memory_bytes, "memoryBytes", "memory", " bytes",
       "ProcessPluginOptions::max_memory_bytes",
       host_requests(hosts, &NodeOrigin::max_memory_bytes)},
      {budget.cpu_millicores, "cpuMillicores", "cpu", " millicores",
       "ProcessPluginOptions::max_cpu_millicores",
       host_requests(hosts, &NodeOrigin::max_cpu_millicores)},
      {budget.processes, "processes", "processes", "", "ProcessPluginOptions::max_processes",
       host_requests(hosts, &NodeOrigin::max_processes)},
      {budget.bandwidth_bytes_per_s, "bandwidthBytesPerS", "bandwidth", " bytes/s",
       "the peer's maxBandwidthBytesPerS", std::move(peers)},
  }};
  for (const BudgetedResource& resource : resources) {
    check_resource(resource, document, out);
  }
  return out;
}

bool ends_with(std::string_view text, std::string_view suffix) {
  return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}

class Checker {
 public:
  Checker(const ValidationOptions& options, ValidationReport& report)
      : options_(&options),
        registry_(options.registry != nullptr ? options.registry : &NodeRegistry::global()),
        report_(&report) {}

  const NodeRegistry& registry() const noexcept { return *registry_; }
  const ValidationOptions& options() const noexcept { return *options_; }
  // The Run Plan phases that run the graph check_graph() checks next (nullopt: a graph
  // document, which runs outside a Run unless a plan uses it).
  void set_graph_phases(std::optional<std::vector<PhaseKind>> phases) {
    in_plan_ = phases.has_value();
    graph_phases_ = in_plan_ ? std::move(*phases) : std::vector<PhaseKind>{};
  }

  void add(Severity severity, std::string code, std::string path, std::string message,
           std::string_view document = {}) {
    report_->diagnostics.push_back(Diagnostic{severity, std::move(code), std::string(document),
                                              std::move(path), std::move(message)});
  }
  void error(std::string code, std::string path, std::string message,
             std::string_view document = {}) {
    add(Severity::Error, std::move(code), std::move(path), std::move(message), document);
  }

  // A document that does not decode: one diagnostic for its first problem.
  void decode_failure(const Decoder& decoder, std::string_view document = {}) {
    const std::string& path = decoder.error_path();
    std::string code = "document.schema";
    if (decoder.header_failure()) {
      code = ends_with(path, ".schemaVersion") ? "document.version" : "document.kind";
    } else if (decoder.status().code() == StatusCode::NotFound) {
      code = "document.file";
    }
    error(std::move(code), path, decoder.error_message(), document);
  }

  // Structure, ports, types, groups, budgets and cycles (GraphBuilder::check()), then, for a
  // graph that is instantiated, the checks of every accepted node. Returns the built graph
  // when it has no problem.
  std::optional<GraphRevision> check_graph(const detail::GraphBody& graph,
                                           bool instantiated = true) {
    const GraphBuilder builder = detail::make_builder(graph, *registry_);
    const std::vector<GraphIssue> issues = builder.check();
    std::set<std::size_t> rejected;
    for (const GraphIssue& issue : issues) {
      error(check_code(issue.check), detail::issue_path(graph, issue), issue.status.message());
      if (issue.element == GraphElement::Node &&
          (issue.check == GraphCheck::NodeType || issue.check == GraphCheck::NodeId)) {
        rejected.insert(issue.index);
      }
    }
    for (std::size_t i = 0; i < graph.nodes.size() && instantiated; ++i) {
      if (rejected.count(i) == 0) {
        check_node(graph.nodes[i]);
      }
    }
    if (!issues.empty()) {
      return std::nullopt;
    }
    Result<GraphRevision> built = builder.build();
    if (!built.ok()) {
      error("graph.invalid", graph.path, built.status().message());
      return std::nullopt;
    }
    check_queue_budget(graph, *built);
    for (const GraphTransfer& transfer : built->transfers()) {
      std::string path = member_path(graph.path, "edges");
      for (const detail::EdgeSpec& edge : graph.edges) {
        if (edge.from.node == transfer.from.node && edge.from.port == transfer.from.port &&
            edge.to.node == transfer.to.node && edge.to.port == transfer.to.port) {
          path = edge.path;
        }
      }
      add(Severity::Info, "graph.memory-transfer", path,
          "edge '" + transfer.edge + "': memory domains differ (" +
              std::string(memory_domain_name(transfer.from_domain)) + " -> " +
              std::string(memory_domain_name(transfer.to_domain)) + "); transfer node '" +
              transfer.node + "' is inserted and copies the payloads");
    }
    return std::move(built).value();
  }

  // Expands the instances of `source` into `out` (the graph itself when it has none),
  // reporting expansion problems, problems of the subgraphs it uses and inline definitions it
  // does not use. False when the flat graph is incomplete.
  bool expand(GraphSpec& source, detail::Expansion& out) {
    std::set<std::pair<std::string, std::uint64_t>> used;
    for (const detail::InstanceSpec& instance : source.instances) {
      used.emplace(instance.subgraph, instance.version);
    }
    for (const detail::SubgraphSpec& subgraph : source.subgraphs) {
      if (used.count({subgraph.name, subgraph.version}) == 0) {
        add(Severity::Warning, "subgraph.unused", subgraph.path,
            "subgraph " + subgraph.name + "@" + std::to_string(subgraph.version) +
                " is used by no instance");
      }
    }
    if (source.instances.empty()) {
      out.flat = source;
      return true;
    }
    const std::vector<detail::TextIssue> issues =
        detail::expand_graph(source, registry_, options_->resolve_subgraph, options_->json, out);
    for (const detail::TextIssue& issue : issues) {
      error(issue.code, issue.path, issue.status.message());
    }
    for (const detail::SubgraphSpec& subgraph : source.subgraphs) {
      if (used.count({subgraph.name, subgraph.version}) != 0) {
        for (const GraphIssue& issue : detail::subgraph_port_issues(subgraph, *registry_)) {
          error(check_code(issue.check), detail::issue_path(subgraph.graph, issue),
                issue.status.message());
        }
        for (const detail::TextIssue& issue : detail::subgraph_issues(subgraph, registry_)) {
          error(issue.code, issue.path, issue.status.message());
        }
        for (const detail::TextIssue& issue :
             detail::subgraph_budget_issues(subgraph, *registry_)) {
          error(issue.code, issue.path, issue.status.message());
        }
      }
    }
    for (const detail::ExpandedInstance& instance : out.instances) {
      check_min_workers(instance.info);
    }
    return issues.empty();
  }

  // A subgraph's minWorkers against the domains of the deployment it will run with.
  void check_min_workers(const InstanceExpansion& instance) {
    if (options_->deployment == nullptr) {
      return;
    }
    for (const auto& required : instance.domains) {
      const std::string& name = required.first;
      const std::uint32_t min_workers = required.second;
      const auto& domains = options_->deployment->domains;
      const auto domain =
          std::find_if(domains.begin(), domains.end(),
                       [&name](const ExecutionDomainOptions& d) { return d.name == name; });
      if (domain != domains.end() && domain->workers < min_workers) {
        error("subgraph.resources", instance.path,
              "instance " + instance.id + ": subgraph " + instance.subgraph + "@" +
                  std::to_string(instance.version) + " needs " + std::to_string(min_workers) +
                  " workers in execution domain '" + name + "', the deployment has " +
                  std::to_string(domain->workers));
      }
    }
  }

  // A subgraph document: its graph (external ports as graph inputs and outputs) as
  // GraphBuilder::check() finds it, then its parameters, Operations and domains.
  void check_subgraph(const detail::SubgraphSpec& subgraph) {
    (void)check_graph(subgraph.graph, false);
    for (const detail::TextIssue& issue : detail::subgraph_issues(subgraph, registry_)) {
      error(issue.code, issue.path, issue.status.message());
    }
    if (options_->deployment == nullptr) {
      return;
    }
    InstanceExpansion requirements;
    requirements.id = subgraph.name;
    requirements.subgraph = subgraph.name;
    requirements.path = "$.resources.domains";
    for (const detail::SubgraphDomainSpec& domain : subgraph.domains) {
      requirements.domains[domain.name] = domain.min_workers;
    }
    check_min_workers(requirements);
  }

  // Deployment and Run Config layers against the nodes of `graphs`.
  void check_overlays(const std::vector<const GraphSpec*>& graphs) {
    if (options_->deployment != nullptr) {
      check_overlay(options_->deployment->profile.params, graphs, kDeploymentDocument);
    }
    if (options_->run_config != nullptr) {
      check_overlay(options_->run_config->params, graphs, kRunConfigDocument);
    }
  }

  // A domain's memory hint against the target's NUMA placement support, as check_domains()
  // checks its placement mode.
  void check_memory(const ExecutionDomainOptions& domain, const std::string& path,
                    std::string_view document) {
    if (domain.memory.policy == NumaPolicy::Any || options_->capabilities.numa_placement) {
      return;
    }
    const std::string message = "execution domain '" + domain.name +
                                "' requests NUMA memory placement (" +
                                std::string(numa_policy_name(domain.memory.policy)) +
                                "), which the target platform does not support";
    if (domain.memory.on_failure == NumaFailurePolicy::Fail) {
      error("platform.numa-unsupported", member_path(path, "memory"),
            message + "; Engine::create() rejects it (memory.onFailure is Fail)", document);
    } else {
      add(Severity::Warning, "platform.numa-degraded", member_path(path, "memory"),
          message + "; the hint will be dropped (" +
              std::string(numa_failure_policy_name(domain.memory.on_failure)) + ")",
          document);
    }
  }

  // Each domain as validate_execution_domain() checks it; the placement mode is checked
  // against the target's capabilities (PRD §21.1: reported, never silently ignored): an
  // error under the Fail policy, as Engine::create() refuses it, a warning when it will
  // degrade. Whether the target machine can satisfy a selector is only known on it.
  void check_domains(const DeploymentDocument& deployment, std::string_view document) {
    std::set<std::string, std::less<>> names;
    for (std::size_t i = 0; i < deployment.domains.size(); ++i) {
      const ExecutionDomainOptions& domain = deployment.domains[i];
      const std::string path = detail::index_path("$.executionDomains", i);
      const Status valid = validate_execution_domain(domain);
      if (!valid.ok()) {
        error("domain.invalid", path, valid.message(), document);
      } else if (!names.insert(domain.name).second) {
        error("domain.invalid", member_path(path, "name"),
              "duplicate execution domain '" + domain.name + "'", document);
      }
      const EngineCapabilities& caps = options_->capabilities;
      const bool supported =
          domain.placement == PlacementMode::Automatic ||
          (domain.placement == PlacementMode::Prefer && caps.placement_prefer) ||
          (domain.placement == PlacementMode::Restrict && caps.placement_restrict);
      if (!supported) {
        const std::string mode(detail::enum_name(detail::kPlacementModes, domain.placement));
        std::string message = "execution domain '" + domain.name + "' requests " + mode +
                              " CPU placement, which the target platform does not support";
        if (domain.on_placement_failure == CpuFailurePolicy::Fail) {
          error("platform.placement-unsupported", member_path(path, "placement"),
                message + "; Engine::create() rejects it (onPlacementFailure is Fail)", document);
        } else {
          add(Severity::Warning, "platform.placement-degraded", member_path(path, "placement"),
              message + "; the domain will run degraded (" +
                  std::string(cpu_failure_policy_name(domain.on_placement_failure)) + ")",
              document);
        }
      }
      check_memory(domain, path, document);
      if (domain.qos != ThreadQos::Default && !caps.thread_qos) {
        add(Severity::Warning, "platform.qos-unsupported", member_path(path, "qos"),
            "execution domain '" + domain.name + "' requests QoS " +
                std::string(thread_qos_name(domain.qos)) +
                ", which the target platform does not apply; workers keep the default",
            document);
      }
    }
    // The built-in default domain Engine::create() adds when none is named "default".
    if (std::none_of(deployment.domains.begin(), deployment.domains.end(),
                     [](const ExecutionDomainOptions& d) { return d.name == kDefaultDomain; })) {
      ExecutionDomainOptions fallback;
      fallback.name = std::string(kDefaultDomain);
      fallback.workers = default_domain_workers(deployment.default_domain_workers);
      const Status valid = validate_execution_domain(fallback);
      if (!valid.ok()) {
        error("domain.invalid", "$.defaultDomainWorkers", valid.message(), document);
      }
    }
  }

  // The remote peers of a deployment: endpoints that RemoteNodeLoader::connect() accepts,
  // once each, and the loopback rule (FR-REMOTE-005): a non-loopback endpoint needs
  // trustedNetwork.
  void check_peers(const DeploymentDocument& deployment, std::string_view document) {
    std::set<std::string, std::less<>> seen;
    for (std::size_t i = 0; i < deployment.remote_peers.size(); ++i) {
      const RemotePeerSpec& peer = deployment.remote_peers[i];
      const std::string path = member_path(detail::index_path("$.remotePeers", i), "endpoint");
      std::string host;
      std::uint16_t port = 0;
      const Status valid = fe::detail::split_endpoint(peer.endpoint, false, host, port);
      if (!valid.ok()) {
        error("remote.endpoint", path, valid.message(), document);
        continue;
      }
      if (!seen.insert(peer.endpoint).second) {
        error("remote.endpoint", path, "remote peer '" + peer.endpoint + "' is listed twice",
              document);
      }
      if (!peer.trusted_network && !fe::detail::is_loopback_host(host)) {
        error("remote.untrusted-endpoint", path,
              "remote peer '" + peer.endpoint +
                  "' is not a loopback address and trustedNetwork is false: the connection is "
                  "not encrypted, so connecting refuses it; set trustedNetwork for a trusted "
                  "network or a gateway (WireGuard), or connect through a loopback tunnel "
                  "(stunnel, SSH)",
              document);
      }
    }
  }

  // The deployment's resource budget (check_resource_budget()).
  void check_budget(const DeploymentDocument& deployment, std::string_view document) {
    for (Diagnostic& issue : budget_issues(deployment, *registry_, document)) {
      report_->diagnostics.push_back(std::move(issue));
    }
  }

  void check_plan(const PlanSpec& plan,
                  const std::map<std::string, GraphRevision, std::less<>>& graphs) {
    LoadOptions load;
    load.registry = registry_;
    load.json = options_->json;
    for (const auto& [path, status] :
         detail::plan_issues(plan, graphs, device_template_expander(load))) {
      std::string code = "plan.binding";
      if (ends_with(path, ".graph")) {
        code = "plan.graph-ref";
      } else if (path == "$.phases") {
        code = "plan.phase";
      }
      error(std::move(code), path, status.message());
    }
    check_phase_inputs(plan, graphs);
  }

 private:
  // The values `overlay` sets for `node` (none when absent).
  static const ParamSet& layer(const ConfigOverlay* overlay, const std::string& node) {
    static const ParamSet kNone;
    if (overlay == nullptr) {
      return kNone;
    }
    const auto it = overlay->find(node);
    return it != overlay->end() ? it->second : kNone;
  }
  const ConfigOverlay* deployment_params() const {
    return options_->deployment != nullptr ? &options_->deployment->profile.params : nullptr;
  }
  const ConfigOverlay* run_params() const {
    return options_->run_config != nullptr ? &options_->run_config->params : nullptr;
  }

  void check_node(const NodeSpec& node) {
    Result<NodeDescriptor> found = registry_->descriptor(node.type);
    if (!found.ok()) {
      return;
    }
    const NodeDescriptor& descriptor = *found;
    check_params(node, descriptor);
    check_node_domain(node, descriptor);
    check_node_peer(node);
    if (descriptor.concurrency.model == ConcurrencyModel::GpuQueueBound) {
      const std::shared_ptr<DeviceBackend> backend = registered_device_backend();
      add(Severity::Info, "platform.gpu-queue", member_path(node.path, "type"),
          "node '" + node.id + "' is GpuQueueBound; " +
              (backend == nullptr
                   ? std::string("this release has no GPU queues and runs it as InstanceSerial")
                   : "it runs as InstanceSerial on a device queue of its own (" +
                         backend->info().name + ")"));
    }
  }

  // A node served by a remote peer needs that peer in the deployment it runs with: the
  // deployment says where a type runs (FR-REMOTE-006), and the programs that deploy it connect
  // its peers.
  void check_node_peer(const NodeSpec& node) {
    const DeploymentDocument* deployment = options_->deployment;
    const Result<NodeOrigin> origin = registry_->origin(node.type);
    if (deployment == nullptr || !origin.ok() || origin->hosting != NodeHosting::RemoteHost) {
      return;
    }
    const bool declared =
        std::any_of(deployment->remote_peers.begin(), deployment->remote_peers.end(),
                    [&](const RemotePeerSpec& peer) { return peer.endpoint == origin->location; });
    if (!declared) {
      error("remote.endpoint-undeclared", member_path(node.path, "type"),
            "node '" + node.id + "' (type '" + node.type + "') is served by remote peer '" +
                origin->location + "', which the deployment does not list in remotePeers");
    }
  }

  // The override chain as the engine resolves it (effective_params()); each value was
  // checked against the schema where its layer is (graph.params, params.invalid).
  void check_params(const NodeSpec& node, const NodeDescriptor& descriptor) {
    const ParamSet& deployment = layer(deployment_params(), node.id);
    const ParamSet& run = layer(run_params(), node.id);
    Result<ParamSet> effective =
        effective_params(descriptor.params, node.options.config, deployment, run);
    if (!effective.ok()) {
      error("params.missing-required", member_path(node.path, "config"),
            "node '" + node.id + "': " + effective.status().message() +
                " (graph config, deployment or run config)");
      return;
    }
    bool valid = true;
    bool has_secret = false;
    for (const ParamSpec& spec : descriptor.params) {
      const ParamValue* value = effective->find(spec.id);
      if (value == nullptr || !check_param(spec, *value).ok()) {
        valid = false;
        continue;
      }
      if (const auto* secret = std::get_if<SecretRef>(value)) {
        has_secret = true;
        std::string where = member_path(member_path(node.path, "config"), spec.id);
        std::string_view document;
        if (run.contains(spec.id)) {
          where = member_path(member_path("$.params", node.id), spec.id);
          document = kRunConfigDocument;
        } else if (deployment.contains(spec.id)) {
          where = member_path(member_path("$.params", node.id), spec.id);
          document = kDeploymentDocument;
        }
        check_secret(*secret, node, spec, where, document);
      }
    }
    // Secrets are resolved only by the target, so the semantic validator cannot run then.
    if (valid && !has_secret && descriptor.validate_params) {
      const Status status = descriptor.validate_params(*effective);
      if (!status.ok()) {
        error("params.validator", member_path(node.path, "config"),
              "node '" + node.id + "': " + status.message());
      }
    }
  }

  void check_secret(const SecretRef& secret, const NodeSpec& node, const ParamSpec& spec,
                    const std::string& where, std::string_view document) {
    if (!options_->known_secrets.has_value()) {
      return;
    }
    const std::vector<std::string>& known = *options_->known_secrets;
    if (std::find(known.begin(), known.end(), secret.name) == known.end()) {
      error("params.secret-unknown", where,
            "node '" + node.id + "': parameter '" + spec.id + "' refers to secret '" + secret.name +
                "', which the target's secret resolver does not provide",
            document);
    }
  }

  // The domains of an engine created from the deployment (EngineOptions::domains plus the
  // built-in default).
  std::vector<ExecutionDomainOptions> engine_domains() const {
    std::vector<ExecutionDomainOptions> domains;
    std::uint32_t default_workers = 0;
    if (options_->deployment != nullptr) {
      domains = options_->deployment->domains;
      default_workers = options_->deployment->default_domain_workers;
    }
    if (std::none_of(domains.begin(), domains.end(),
                     [](const ExecutionDomainOptions& d) { return d.name == kDefaultDomain; })) {
      ExecutionDomainOptions fallback;
      fallback.name = std::string(kDefaultDomain);
      fallback.workers = default_domain_workers(default_workers);
      domains.push_back(std::move(fallback));
    }
    return domains;
  }

  // Placement as Engine::instantiate() checks it (check_node_placement()).
  void check_node_domain(const NodeSpec& node, const NodeDescriptor& descriptor) {
    const std::string path = member_path(node.path, "domain");
    if (descriptor.concurrency.model == ConcurrencyModel::DedicatedThread &&
        !node.options.domain.empty()) {
      add(Severity::Info, "domain.dedicated-thread", path,
          "node '" + node.id + "' runs on its own DedicatedThread; domain '" + node.options.domain +
              "' is not used for its placement");
    }
    const std::vector<ExecutionDomainOptions> domains = engine_domains();
    const Status placement = check_node_placement(descriptor, node.options, domains);
    if (placement.ok()) {
      if (descriptor.concurrency.model != ConcurrencyModel::DedicatedThread) {
        check_node_phases(node, domains);
      }
      return;
    }
    const std::string message = "node '" + node.id + "': " + placement.message();
    if (placement.code() != StatusCode::NotFound) {
      error("domain.blocking-on-low-latency", path, message);
    } else if (options_->deployment != nullptr) {
      error("domain.unknown", path, message + " (the deployment does not define it)");
    } else {
      add(Severity::Warning, "domain.unknown", path,
          message +
              " (no deployment was given; Engine::instantiate() fails unless the engine "
              "defines it)");
    }
  }

  // Phase activation (FR-EXEC-004) as Engine::instantiate() checks it (check_domain_phase()):
  // every phase running the graph must be one its node's domain is active in.
  void check_node_phases(const NodeSpec& node, const std::vector<ExecutionDomainOptions>& domains) {
    const std::string name =
        node.options.domain.empty() ? std::string(kDefaultDomain) : node.options.domain;
    const auto domain =
        std::find_if(domains.begin(), domains.end(),
                     [&name](const ExecutionDomainOptions& d) { return d.name == name; });
    if (domain == domains.end() || domain->active_phases.empty()) {
      return;
    }
    const std::string path = member_path(node.path, "domain");
    if (!in_plan_) {
      add(Severity::Warning, "domain.inactive-phase", path,
          "node '" + node.id + "': " + check_domain_phase(*domain, std::nullopt).message() +
              "; the graph runs only as a phase of a Run Plan that the domain is active in");
      return;
    }
    for (const PhaseKind phase : graph_phases_) {
      const Status active = check_domain_phase(*domain, phase);
      if (!active.ok()) {
        error("domain.inactive-phase", path,
              "node '" + node.id + "' must run in phase " + std::string(phase_kind_name(phase)) +
                  ": " + active.message());
      }
    }
  }

  void check_queue_budget(const detail::GraphBody& spec, const GraphRevision& graph) {
    if (options_->queue_memory_budget == 0) {
      return;
    }
    std::size_t bytes = 0;
    const auto add_bytes = [&bytes](std::size_t more) {
      bytes = more > SIZE_MAX - bytes ? SIZE_MAX : bytes + more;
    };
    for (const GraphEdge& edge : graph.edges()) {
      add_bytes(edge.options.max_bytes);
    }
    for (const GraphPortBinding& binding : graph.inputs()) {
      add_bytes(binding.options.max_bytes);
    }
    for (const GraphPortBinding& binding : graph.outputs()) {
      add_bytes(binding.options.max_bytes);
    }
    if (bytes > options_->queue_memory_budget) {
      error("budget.queue-memory", member_path(spec.path, "edges"),
            "graph '" + graph.name() + "': edge queues may hold " + std::to_string(bytes) +
                " bytes, more than the budget of " + std::to_string(options_->queue_memory_budget));
    }
  }

  void check_overlay(const ConfigOverlay& overlay, const std::vector<const GraphSpec*>& graphs,
                     std::string_view document) {
    for (const auto& [node_id, params] : overlay) {
      const std::string node_path = member_path("$.params", node_id);
      bool found = false;
      for (const GraphSpec* graph : graphs) {
        for (const NodeSpec& node : graph->nodes) {
          if (node.id == node_id) {
            found = true;
            check_layer_values(node, params, node_path, document);
          }
        }
      }
      if (!found) {
        error("params.unknown-node", node_path, "no graph has a node '" + node_id + "'", document);
      }
    }
  }

  void check_layer_values(const NodeSpec& node, const ParamSet& params,
                          const std::string& node_path, std::string_view document) {
    Result<NodeDescriptor> descriptor = registry_->descriptor(node.type);
    if (!descriptor.ok()) {
      return;  // reported as graph.node-type
    }
    for (const auto& entry : params.entries()) {
      const std::string& id = entry.first;
      const ParamValue& value = entry.second;
      const std::string path = member_path(node_path, id);
      const auto spec = std::find_if(descriptor->params.begin(), descriptor->params.end(),
                                     [&id](const ParamSpec& s) { return s.id == id; });
      if (spec == descriptor->params.end()) {
        error("params.unknown-param", path,
              "node '" + node.id + "' (type " + node.type + ") declares no parameter '" + id + "'",
              document);
        continue;
      }
      const Status valid = check_param(*spec, value);
      if (!valid.ok()) {
        error("params.invalid", path, "node '" + node.id + "': " + valid.message(), document);
      }
    }
  }

  static bool bound(const PlanSpec& plan, PhaseKind phase, const std::string& input) {
    return std::any_of(plan.bindings.begin(), plan.bindings.end(),
                       [&](const detail::BindingSpec& b) {
                         return b.binding.kind == BindingKind::Packets && b.binding.to == phase &&
                                b.binding.target == input;
                       });
  }

  static const GraphRevision* graph_of(
      const PlanSpec& plan, const std::map<std::string, GraphRevision, std::less<>>& graphs,
      PhaseKind kind) {
    for (const detail::PhaseSpec& phase : plan.phases) {
      const auto it = graphs.find(phase.graph);
      if (phase.kind == kind && it != graphs.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }

  // Run config inputs must name a planned phase, an input of its graph, and no input a
  // Packets binding feeds (Engine::start_run() rejects them).
  void check_run_inputs(const PlanSpec& plan,
                        const std::map<std::string, GraphRevision, std::less<>>& graphs) {
    for (const auto& [kind, inputs] : options_->run_config->inputs) {
      const std::string phase_path =
          member_path("$.inputs", detail::enum_name(detail::kPhaseKinds, kind));
      const GraphRevision* graph = graph_of(plan, graphs, kind);
      if (graph == nullptr) {
        error("runconfig.unknown-phase", phase_path, "the plan has no such phase",
              kRunConfigDocument);
        continue;
      }
      for (const auto& input : inputs) {
        const std::string& name = input.first;
        const std::string path = member_path(phase_path, name);
        const auto& declared = graph->inputs();
        if (std::none_of(declared.begin(), declared.end(),
                         [&name](const GraphPortBinding& b) { return b.name == name; })) {
          error("runconfig.unknown-input", path,
                "graph '" + graph->name() + "' has no input '" + name + "'", kRunConfigDocument);
        } else if (bound(plan, kind, name)) {
          error("runconfig.bound-input", path,
                "input '" + name + "' is fed by a Packets binding and cannot be given here",
                kRunConfigDocument);
        }
      }
    }
  }

  void check_phase_inputs(const PlanSpec& plan,
                          const std::map<std::string, GraphRevision, std::less<>>& graphs) {
    const RunConfigDocument* run = options_->run_config;
    if (run != nullptr) {
      check_run_inputs(plan, graphs);
    }
    for (const detail::PhaseSpec& phase : plan.phases) {
      const GraphRevision* graph = graph_of(plan, graphs, phase.kind);
      if (graph == nullptr) {
        continue;
      }
      for (const GraphPortBinding& input : graph->inputs()) {
        const bool given = run != nullptr && run->inputs.count(phase.kind) != 0 &&
                           run->inputs.at(phase.kind).count(input.name) != 0;
        if (!bound(plan, phase.kind, input.name) && !given) {
          add(Severity::Warning, "plan.unfed-input", phase.path,
              "graph input '" + input.name + "' of the " +
                  std::string(detail::enum_name(detail::kPhaseKinds, phase.kind)) +
                  " phase is fed by no Packets binding or run config input; it ends without "
                  "packets unless RunRequest::inputs supplies them");
        }
      }
    }
  }

  const ValidationOptions* options_;
  const NodeRegistry* registry_;
  ValidationReport* report_;
  // A flag and a plain vector rather than an optional vector: GCC 13 reports the optional's
  // vector as maybe-uninitialized (-Wmaybe-uninitialized, a false positive).
  bool in_plan_ = false;
  std::vector<PhaseKind> graph_phases_;
};

std::vector<InstanceExpansion> infos(const detail::Expansion& expansion) {
  std::vector<InstanceExpansion> out;
  out.reserve(expansion.instances.size());
  for (const detail::ExpandedInstance& instance : expansion.instances) {
    out.push_back(instance.info);
  }
  return out;
}

void validate_graph_document(Checker& checker, const JsonValue& document, detail::Validated& out) {
  Decoder decoder;
  GraphSpec spec;
  detail::decode_graph(decoder, document, "$", &checker.registry(), spec);
  if (!decoder.ok()) {
    checker.decode_failure(decoder);
    return;
  }
  detail::Expansion expansion;
  if (!checker.expand(spec, expansion)) {
    return;
  }
  std::optional<GraphRevision> graph = checker.check_graph(expansion.flat);
  checker.check_overlays({&expansion.flat});
  if (graph.has_value()) {
    out.graphs.push_back({std::move(*graph), {}, infos(expansion)});
  }
}

// The phases of `plan` that run graph `name`, in plan order.
std::vector<PhaseKind> phases_running(const PlanSpec& plan, std::string_view name) {
  std::vector<PhaseKind> phases;
  for (const detail::PhaseSpec& phase : plan.phases) {
    if (phase.graph == name) {
      phases.push_back(phase.kind);
    }
  }
  return phases;
}

void validate_plan_document(Checker& checker, const JsonValue& document, detail::Validated& out) {
  Decoder decoder;
  PlanSpec plan;
  detail::decode_plan(decoder, document, &checker.registry(), checker.options().read_file,
                      checker.options().json, plan);
  if (!decoder.ok()) {
    checker.decode_failure(decoder);
    return;
  }
  // Only graphs that phases name are instantiated by a Run (and their nodes configured);
  // the others must still build, since the plan loads every graph.
  std::set<std::string, std::less<>> used;
  for (const detail::PhaseSpec& phase : plan.phases) {
    used.insert(phase.graph);
  }
  std::map<std::string, GraphRevision, std::less<>> graphs;
  std::map<std::string, std::vector<InstanceExpansion>, std::less<>> instances;
  // Sized once: `specs` points into it.
  std::vector<detail::Expansion> expansions(plan.graphs.size());
  std::vector<const GraphSpec*> specs;
  bool all_built = true;
  for (std::size_t i = 0; i < plan.graphs.size(); ++i) {
    detail::GraphEntry& entry = plan.graphs[i];
    const bool instantiated = used.count(entry.spec.name) != 0;
    if (!instantiated) {
      checker.add(Severity::Warning, "plan.unused-graph", entry.spec.path,
                  "graph '" + entry.spec.name + "' is run by no phase");
    }
    if (!checker.expand(entry.spec, expansions[i])) {
      all_built = false;
      continue;
    }
    if (instantiated) {
      specs.push_back(&expansions[i].flat);
    }
    checker.set_graph_phases(phases_running(plan, entry.spec.name));
    std::optional<GraphRevision> graph = checker.check_graph(expansions[i].flat, instantiated);
    checker.set_graph_phases(std::nullopt);
    if (!graph.has_value()) {
      all_built = false;
      continue;
    }
    if (!entry.spec.instances.empty()) {
      // As build_source_graph(): the revision carries the source document and its device
      // templates, which the plan's phase options name.
      GraphSpec source = entry.spec;
      Result<GraphRevision> documented = detail::with_source_document(source, *graph);
      if (!documented.ok()) {
        all_built = false;
        checker.error("graph.invalid", entry.spec.path, documented.status().message());
        continue;
      }
      graph = std::move(documented).value();
    }
    if (!graphs.emplace(entry.spec.name, *graph).second) {
      all_built = false;
      checker.error("plan.graph-ref", member_path(entry.spec.path, "name"),
                    "duplicate graph name '" + entry.spec.name + "'");
    }
    instances[entry.spec.name] = infos(expansions[i]);
  }
  checker.check_overlays(specs);
  if (!all_built) {
    return;
  }
  checker.check_plan(plan, graphs);
  for (auto& [name, graph] : graphs) {
    std::vector<PhaseKind> phases = phases_running(plan, name);
    if (!phases.empty()) {
      out.graphs.push_back({graph, std::move(phases), instances[name]});
    }
  }
}

}  // namespace

namespace detail {

Validated validate(const JsonValue& document, const ValidationOptions& options) {
  Validated out;
  Checker checker(options, out.report);
  Decoder decoder;
  ObjectReader header(decoder, &document, "$");
  DocumentKind kind = DocumentKind::Graph;
  if (!decode_header(decoder, header, kind)) {
    checker.decode_failure(decoder);
    return out;
  }
  out.report.kind = kind;
  if (options.deployment != nullptr) {
    checker.check_domains(*options.deployment, kDeploymentDocument);
    checker.check_peers(*options.deployment, kDeploymentDocument);
    checker.check_budget(*options.deployment, kDeploymentDocument);
  }
  switch (kind) {
    case DocumentKind::Graph:
      validate_graph_document(checker, document, out);
      break;
    case DocumentKind::RunPlan:
      validate_plan_document(checker, document, out);
      break;
    case DocumentKind::Deployment: {
      DeploymentDocument deployment;
      decode_deployment(decoder, document, deployment);
      if (!decoder.ok()) {
        checker.decode_failure(decoder);
      } else {
        checker.check_domains(deployment, {});
        checker.check_peers(deployment, {});
        checker.check_budget(deployment, {});
      }
      break;
    }
    case DocumentKind::RunConfig: {
      RunConfigDocument run_config;
      decode_run_config(decoder, document, run_config);
      if (!decoder.ok()) {
        checker.decode_failure(decoder);
      }
      break;
    }
    case DocumentKind::Subgraph: {
      SubgraphSpec subgraph;
      decode_subgraph(decoder, document, "$", &checker.registry(), subgraph);
      if (!decoder.ok()) {
        checker.decode_failure(decoder);
      } else {
        checker.check_subgraph(subgraph);
      }
      break;
    }
  }
  if (!out.report.ok()) {
    out.graphs.clear();
  }
  return out;
}

}  // namespace detail

std::string_view severity_name(Severity severity) noexcept {
  switch (severity) {
    case Severity::Error:
      return "error";
    case Severity::Warning:
      return "warning";
    case Severity::Info:
      return "info";
  }
  return "unknown";
}

std::size_t ValidationReport::count(Severity severity) const noexcept {
  return static_cast<std::size_t>(
      std::count_if(diagnostics.begin(), diagnostics.end(),
                    [severity](const Diagnostic& d) { return d.severity == severity; }));
}

std::vector<Diagnostic> check_resource_budget(const DeploymentDocument& deployment,
                                              const NodeRegistry& registry) {
  return budget_issues(deployment, registry, {});
}

ValidationReport validate_document(std::string_view json, const ValidationOptions& options) {
  JsonError error;
  Result<JsonValue> document = parse_json(json, options.json, &error);
  if (!document.ok()) {
    ValidationReport report;
    report.diagnostics.push_back(Diagnostic{
        Severity::Error,
        "json.syntax",
        {},
        "line " + std::to_string(error.line) + ", column " + std::to_string(error.column),
        error.message});
    return report;
  }
  return validate_document(*document, options);
}

ValidationReport validate_document(const JsonValue& document, const ValidationOptions& options) {
  return detail::validate(document, options).report;
}

ValidationReport validate_graph(const GraphRevision& graph, const ValidationOptions& options) {
  Result<JsonValue> document = graph_to_json(graph);
  if (!document.ok()) {
    ValidationReport report;
    report.kind = DocumentKind::Graph;
    report.diagnostics.push_back(
        Diagnostic{Severity::Error, "document.schema", {}, "$", document.status().message()});
    return report;
  }
  return validate_document(*document, options);
}

ValidationReport validate_run_plan(const RunPlan& plan, const ValidationOptions& options) {
  Result<JsonValue> document = run_plan_to_json(plan);
  if (!document.ok()) {
    ValidationReport report;
    report.kind = DocumentKind::RunPlan;
    report.diagnostics.push_back(
        Diagnostic{Severity::Error, "document.schema", {}, "$", document.status().message()});
    return report;
  }
  return validate_document(*document, options);
}

std::string format_diagnostics(const ValidationReport& report) {
  std::string out;
  for (const Diagnostic& d : report.diagnostics) {
    out += std::string(severity_name(d.severity)) + " " + d.code + " " +
           (d.document.empty() ? "" : d.document + ":") + printable(d.path) + ": " +
           printable(d.message) + "\n";
  }
  return out;
}

JsonValue diagnostics_to_json(const ValidationReport& report) {
  JsonValue out = JsonValue::object();
  out.set("ok", JsonValue::boolean(report.ok()));
  if (report.kind.has_value()) {
    out.set("kind", JsonValue::string(std::string(document_kind_name(*report.kind))));
  }
  out.set("errors", JsonValue::unsigned_integer(report.count(Severity::Error)));
  out.set("warnings", JsonValue::unsigned_integer(report.count(Severity::Warning)));
  JsonValue list = JsonValue::array();
  for (const Diagnostic& d : report.diagnostics) {
    JsonValue item = JsonValue::object();
    item.set("severity", JsonValue::string(std::string(severity_name(d.severity))));
    item.set("code", JsonValue::string(d.code));
    if (!d.document.empty()) {
      item.set("document", JsonValue::string(d.document));
    }
    item.set("path", JsonValue::string(d.path));
    item.set("message", JsonValue::string(d.message));
    list.push_back(std::move(item));
  }
  out.set("diagnostics", std::move(list));
  return out;
}

}  // namespace fe::text
